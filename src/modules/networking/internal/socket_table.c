#include "networking_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { NETWORK_ACCEPT_QUEUE_LIMIT = 64, NETWORK_ACCEPT_RECEIVE_LIMIT = 1 << 20 };

static AsyncResult socket_ready(void *context, const AsyncOperation *operation)
{
    NetworkSocket *socket = context;
    if (operation->registration.count == NETWORK_SOCKET_ASYNC_ACCEPT ||
        operation->registration.count == NETWORK_SOCKET_ASYNC_CONNECT) {
        uint64_t ready = atomic_load_explicit(&socket->ready_job, memory_order_acquire);
        if (ready != operation->id)
            return (AsyncResult){.status = ASYNC_STATUS_PENDING};
        uint64_t bytes = atomic_load_explicit(&socket->ready_job_bytes, memory_order_relaxed);
        return (AsyncResult){.status = ASYNC_STATUS_ALERTED, .information = bytes};
    }
    return (AsyncResult){.status = ASYNC_STATUS_ALERTED};
}

void network_arm_socket_operation(NetworkSocket *socket, uint32_t direction, AsyncOperationId id)
{
    atomic_uint_fast64_t *last = direction == ASYNC_WRITE ? &socket->last_write_operation :
                                                            &socket->last_read_operation;
    uint_fast64_t previous = atomic_load_explicit(last, memory_order_relaxed);
    while (previous < id && !atomic_compare_exchange_weak_explicit(last, &previous, id, memory_order_relaxed,
                                                                  memory_order_relaxed)) {
    }
}

static AsyncResult start_socket_operation(void *context, const AsyncOperation *operation)
{
    network_arm_socket_operation(context, operation->registration.direction, operation->id);
    return operation->registration.count >= NETWORK_SOCKET_ASYNC_CONNECT ?
           (AsyncResult){.status = ASYNC_STATUS_PENDING} : socket_ready(context, operation);
}

static NetworkAcceptJob **find_accept(NetworkSocket *socket, uint32_t thread, uint64_t user)
{
    NetworkAcceptJob **link = &socket->accepts;
    while (*link && ((*link)->request.thread_id != thread || (*link)->request.user != user))
        link = &(*link)->next;
    return link;
}

static void release_accept(NetworkAcceptJob *job)
{
    free(job->data);
    free(job);
}

static void finish_socket_operation(void *context, const AsyncOperation *operation, const AsyncResult *result)
{
    (void)result;
    if (operation->registration.count != NETWORK_SOCKET_ASYNC_ACCEPT &&
        operation->registration.count != NETWORK_SOCKET_ASYNC_CONNECT)
        return;
    NetworkSocket *socket = context;
    Networking *networking = socket->owner;
    if (pthread_mutex_lock(&networking->lock))
        abort();
    if (atomic_load_explicit(&socket->ready_job, memory_order_relaxed) == operation->id)
        atomic_store_explicit(&socket->ready_job, 0, memory_order_release);
    if (operation->registration.count == NETWORK_SOCKET_ASYNC_CONNECT) {
        NetworkConnectJob *job = socket->connect;
        if (job && job->thread_id == operation->registration.thread_id && job->user == operation->registration.user) {
            free(job);
            socket->connect = NULL;
        }
    } else {
        NetworkAcceptJob **link = find_accept(socket, operation->registration.thread_id, operation->registration.user);
        NetworkAcceptJob *job = *link;
        if (job) {
            *link = job->next;
            release_accept(job);
        }
    }
    pthread_mutex_unlock(&networking->lock);
}

static void release_socket(void *context)
{
    NetworkSocket *socket = context;
    if (atomic_fetch_sub_explicit(&socket->references, 1, memory_order_acq_rel) == 1) {
        while (socket->accepts) {
            NetworkAcceptJob *job = socket->accepts;
            socket->accepts = job->next;
            release_accept(job);
        }
        free(socket->connect);
        free(socket);
    }
}

static const AsyncEndpointOps socket_readiness = {
    .start = start_socket_operation, .ready = socket_ready, .complete = finish_socket_operation,
    .release = release_socket
};

RuntimeStatus networking_create(AsyncQueue *queue, const NetworkBackendOps *operations,
                                void *backend_context, const SynchronizationDirectOps *event_operations,
                                Networking **out_networking)
{
    if (!queue || !operations || !operations->open || !operations->close || !operations->poll || !out_networking ||
        (event_operations && (!event_operations->query_event || !event_operations->event_op))) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    Networking *networking = calloc(1, sizeof(*networking));
    if (!networking) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    if (pthread_mutex_init(&networking->lock, NULL)) {
        free(networking);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    if (pthread_cond_init(&networking->readiness_changed, NULL)) {
        pthread_mutex_destroy(&networking->lock);
        free(networking);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    networking->queue = queue;
    networking->backend = *operations;
    networking->backend_context = backend_context;
    networking->event_operations = event_operations;
    *out_networking = networking;
    return RUNTIME_STATUS_OK;
}

static NetworkSocket **socket_link(Networking *networking, uint32_t process_id, ServerHandle handle)
{
    NetworkSocket **link = &networking->sockets;
    while (*link && ((*link)->key.process_id != process_id || (*link)->key.handle != handle)) {
        link = &(*link)->next;
    }
    return link;
}

NetworkSocket *network_find_socket(Networking *networking, NetworkSocketKey key)
{
    NetworkSocket *socket = *socket_link(networking, key.process_id, key.handle);
    return socket && !socket->transitioning && socket->key.generation == key.generation ? socket : NULL;
}

RuntimeStatus network_socket_lookup(Networking *networking, uint32_t process_id, ServerHandle handle,
                                    NetworkSocketKey *out_key)
{
    if (!networking || !process_id || !handle || !out_key) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&networking->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    NetworkSocket *socket = *socket_link(networking, process_id, handle);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (socket && !socket->transitioning) {
        *out_key = socket->key;
        status = RUNTIME_STATUS_OK;
    }
    pthread_mutex_unlock(&networking->lock);
    return status;
}

static RuntimeStatus socket_slot_status(Networking *networking, uint32_t process_id, ServerHandle handle)
{
    if (*socket_link(networking, process_id, handle)) {
        return RUNTIME_STATUS_ALREADY_EXISTS;
    }
    return networking->last_socket_generation == UINT64_MAX ? RUNTIME_STATUS_LIMIT_REACHED : RUNTIME_STATUS_OK;
}

static void reserve_socket(Networking *networking, NetworkSocket *socket, uint32_t process_id, ServerHandle handle)
{
    socket->key = (NetworkSocketKey){
        .process_id = process_id, .handle = handle, .generation = ++networking->last_socket_generation
    };
    socket->transitioning = true;
    socket->next = networking->sockets;
    networking->sockets = socket;
}

static RuntimeStatus publish_socket(Networking *networking, NetworkSocket *socket, NetworkSocketKey *out_key)
{
    atomic_init(&socket->references, 2);
    atomic_init(&socket->last_read_operation, 0);
    atomic_init(&socket->last_write_operation, 0);
    atomic_init(&socket->ready_job, 0);
    atomic_init(&socket->ready_job_bytes, 0);
    socket->owner = networking;
    AsyncEndpointId readiness_id;
    RuntimeStatus status = async_poller_register(async_queue_poller(networking->queue),
                                                  socket->key.process_id, socket->key.handle,
                                                  ASYNC_READ | ASYNC_WRITE, socket->parameters.overlapped,
                                                  &socket_readiness, socket, &readiness_id);
    if (pthread_mutex_lock(&networking->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    if (status == RUNTIME_STATUS_OK) {
        socket->readiness_id = readiness_id;
        socket->transitioning = false;
        *out_key = socket->key;
        if (pthread_cond_signal(&networking->readiness_changed))
            abort();
    } else {
        *socket_link(networking, socket->key.process_id, socket->key.handle) = socket->next;
        int close_error = networking->backend.close(networking->backend_context, socket->transport);
        if (close_error) {
            status = network_transport_status(close_error, NULL);
        }
        free(socket);
    }
    pthread_mutex_unlock(&networking->lock);
    return status;
}

RuntimeStatus network_socket_open(Networking *networking, uint32_t process_id, ServerHandle handle,
                                  const NetworkSocketParameters *parameters, NetworkSocketKey *out_key,
                                  NetworkError *out_error)
{
    if (!networking || !process_id || !handle || !parameters || !out_key ||
        !network_family_valid(parameters->family) ||
        (parameters->type != NETWORK_SOCKET_STREAM && parameters->type != NETWORK_SOCKET_DATAGRAM) ||
        (parameters->ipv6_only && parameters->family != NETWORK_FAMILY_IPV6) || parameters->protocol < 0) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    network_transport_status(0, out_error);
    NetworkSocket *socket = calloc(1, sizeof(*socket));
    if (!socket) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    if (pthread_mutex_lock(&networking->lock)) {
        free(socket);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    RuntimeStatus status = socket_slot_status(networking, process_id, handle);
    if (status == RUNTIME_STATUS_OK) {
        socket->parameters = *parameters;
        int error = networking->backend.open(networking->backend_context, parameters, &socket->transport);
        status = network_transport_status(error, out_error);
        if (status == RUNTIME_STATUS_OK) {
            reserve_socket(networking, socket, process_id, handle);
        }
    }
    pthread_mutex_unlock(&networking->lock);
    if (status != RUNTIME_STATUS_OK) {
        free(socket);
        return status;
    }
    return publish_socket(networking, socket, out_key);
}

static RuntimeStatus take_accepted_locked(Networking *networking, NetworkSocketKey listener,
                                           NetworkSocket **out_socket, NetworkAddress *peer, NetworkError *out_error)
{
    network_transport_status(0, out_error);
    if (!networking->backend.accept)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    NetworkSocket *source = network_find_socket(networking, listener);
    if (!source)
        return RUNTIME_STATUS_NOT_FOUND;
    NetworkTransport transport;
    int error = networking->backend.accept(networking->backend_context, source->transport, &source->parameters,
                                           &transport, peer);
    source->previous_events &= ~NETWORK_AFD_ACCEPT;
    if (error)
        return network_transport_status(error, out_error);
    NetworkSocket *socket = calloc(1, sizeof(*socket));
    if (!socket) {
        error = networking->backend.close(networking->backend_context, transport);
        return error ? network_transport_status(error, out_error) : RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    socket->owner = networking;
    socket->key.process_id = listener.process_id;
    socket->parameters = source->parameters;
    socket->transport = transport;
    socket->nonblocking = source->nonblocking;
    socket->bound = true;
    socket->connection_events = NETWORK_AFD_CONNECT;
    *out_socket = socket;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus network_socket_take_accepted(Networking *networking, NetworkSocketKey listener,
                                           NetworkAcceptedSocket **out_socket, NetworkError *out_error)
{
    if (!networking || !out_socket)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (pthread_mutex_lock(&networking->lock))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    RuntimeStatus status = take_accepted_locked(networking, listener, out_socket, NULL, out_error);
    pthread_mutex_unlock(&networking->lock);
    return status;
}

RuntimeStatus network_socket_discard_accepted(NetworkAcceptedSocket *socket)
{
    if (!socket)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    Networking *networking = socket->owner;
    int error = networking->backend.close(networking->backend_context, socket->transport);
    free(socket);
    return network_transport_status(error, NULL);
}

RuntimeStatus network_socket_install_accepted(NetworkAcceptedSocket *socket, ServerHandle handle, NetworkSocketKey *out_key)
{
    if (!socket)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    Networking *networking = socket->owner;
    RuntimeStatus status = RUNTIME_STATUS_INVALID_ARGUMENT;
    if (handle && out_key) {
        status = RUNTIME_STATUS_INTERNAL_ERROR;
        if (!pthread_mutex_lock(&networking->lock)) {
            status = socket_slot_status(networking, socket->key.process_id, handle);
            if (status == RUNTIME_STATUS_OK)
                reserve_socket(networking, socket, socket->key.process_id, handle);
            pthread_mutex_unlock(&networking->lock);
        }
    }
    if (status == RUNTIME_STATUS_OK)
        return publish_socket(networking, socket, out_key);
    RuntimeStatus closed = network_socket_discard_accepted(socket);
    return closed == RUNTIME_STATUS_OK ? status : closed;
}

RuntimeStatus network_socket_accept(Networking *networking, NetworkSocketKey listener, ServerHandle handle,
                                    NetworkSocketKey *out_key, NetworkAddress *out_peer, NetworkError *out_error)
{
    if (!networking || !out_key || !handle)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    network_transport_status(0, out_error);
    if (pthread_mutex_lock(&networking->lock))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    NetworkSocket *socket = NULL;
    NetworkAddress peer = {0};
    RuntimeStatus status = socket_slot_status(networking, listener.process_id, handle);
    if (status == RUNTIME_STATUS_OK) {
        status = take_accepted_locked(networking, listener, &socket, out_peer ? &peer : NULL, out_error);
        if (status == RUNTIME_STATUS_OK)
            reserve_socket(networking, socket, listener.process_id, handle);
    }
    pthread_mutex_unlock(&networking->lock);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = publish_socket(networking, socket, out_key);
    if (status == RUNTIME_STATUS_OK && out_peer) {
        *out_peer = peer;
    }
    return status;
}

static int accept_into_locked(Networking *networking, NetworkSocket *source, NetworkSocket *destination)
{
    if (!networking->backend.accept)
        return EOPNOTSUPP;
    if (!source || !destination)
        return EBADF;
    if (source == destination || !source->listening || destination->bound || destination->listening ||
        destination->connecting || destination->connection_events ||
        source->parameters.family != destination->parameters.family || source->parameters.type != destination->parameters.type)
        return EINVAL;
    NetworkTransport accepted;
    int error = networking->backend.accept(networking->backend_context, source->transport,
                                            &destination->parameters, &accepted, NULL);
    source->previous_events &= ~NETWORK_AFD_ACCEPT;
    if (!error) {
        error = networking->backend.close(networking->backend_context, destination->transport);
        destination->transport = accepted;
        destination->bound = true;
        destination->parameters.ipv6_only = source->parameters.ipv6_only;
        destination->connection_events = NETWORK_AFD_CONNECT;
    }
    return error;
}

RuntimeStatus network_socket_accept_into(Networking *networking, NetworkSocketKey listener, NetworkSocketKey target,
                                         NetworkError *out_error)
{
    if (!networking || listener.process_id != target.process_id || listener.handle == target.handle)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (pthread_mutex_lock(&networking->lock))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    NetworkSocket *source = network_find_socket(networking, listener);
    NetworkSocket *destination = network_find_socket(networking, target);
    int error = accept_into_locked(networking, source, destination);
    pthread_mutex_unlock(&networking->lock);
    return network_transport_status(error, out_error);
}

RuntimeStatus network_socket_stage_accept(Networking *networking, NetworkSocketKey listener,
                                          const NetworkDeferredAccept *request)
{
    if (!networking || !request || request->receive_size > NETWORK_ACCEPT_RECEIVE_LIMIT ||
        listener.process_id != request->target.process_id || listener.handle == request->target.handle)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    NetworkAcceptJob *job = calloc(1, sizeof(*job));
    if (!job)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    job->request = *request;
    job->output.receive_size = request->receive_size;
    job->output.local_size = request->local_size;
    if (pthread_mutex_lock(&networking->lock)) {
        release_accept(job);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    NetworkSocket *source = network_find_socket(networking, listener);
    NetworkSocket *target = network_find_socket(networking, request->target);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (source && target) {
        size_t count = 0;
        NetworkAcceptJob **link = &source->accepts;
        while (*link && (*link)->request.target.handle != target->key.handle &&
               ((*link)->request.thread_id != request->thread_id || (*link)->request.user != request->user)) {
            ++count;
            link = &(*link)->next;
        }
        if (*link)
            status = RUNTIME_STATUS_ALREADY_EXISTS;
        else if (count == NETWORK_ACCEPT_QUEUE_LIMIT)
            status = RUNTIME_STATUS_LIMIT_REACHED;
        else if (!source->listening || target->bound || target->listening || target->connecting || target->connection_events)
            status = RUNTIME_STATUS_INVALID_ARGUMENT;
        else {
            *link = job;
            status = RUNTIME_STATUS_OK;
        }
    }
    pthread_mutex_unlock(&networking->lock);
    if (status != RUNTIME_STATUS_OK)
        release_accept(job);
    return status;
}

RuntimeStatus network_socket_attach_accept(Networking *networking, NetworkSocketKey listener,
                                            const NetworkDeferredAccept *request, uint64_t operation_id)
{
    if (!networking || !request)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (pthread_mutex_lock(&networking->lock))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    NetworkSocket *source = network_find_socket(networking, listener);
    NetworkAcceptJob **link = source ? find_accept(source, request->thread_id, request->user) : NULL;
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (link && *link) {
        status = RUNTIME_STATUS_OK;
        if (operation_id)
            (*link)->operation_id = operation_id;
        else {
            NetworkAcceptJob *job = *link;
            *link = job->next;
            release_accept(job);
        }
    }
    pthread_mutex_unlock(&networking->lock);
    return status;
}

static int progress_accept_locked(Networking *networking, NetworkSocket *listener, NetworkAcceptJob *job)
{
    NetworkSocket *target = network_find_socket(networking, job->request.target);
    if (!target)
        return EBADF;
    int error = 0;
    if (!job->accepted) {
        if (job->request.receive_size && !job->data) {
            job->data = malloc(job->request.receive_size);
            if (!job->data)
                return ENOMEM;
        }
        error = accept_into_locked(networking, listener, target);
        if (error)
            return error;
        job->accepted = true;
    }
    if (job->request.receive_size) {
        if (!networking->backend.transfer)
            return EOPNOTSUPP;
        error = networking->backend.transfer(networking->backend_context, target->transport, &target->parameters,
                                              false, job->data, job->request.receive_size, NULL, &job->output.received);
        if (error)
            return error;
    }
    if (!networking->backend.command)
        return EOPNOTSUPP;
    error = networking->backend.command(networking->backend_context, target->transport, &target->parameters,
                                        NETWORK_SOCKET_LOCAL_ADDRESS, &job->output.local, 0);
    return error ? error : networking->backend.command(networking->backend_context, target->transport,
        &target->parameters, NETWORK_SOCKET_PEER_ADDRESS, &job->output.peer, 0);
}

static void notify_socket_job(Networking *networking, AsyncEndpointId readiness_id, uint32_t direction)
{
    if (!readiness_id)
        return;
    RuntimeStatus status = async_poller_notify(async_queue_poller(networking->queue), readiness_id, direction);
    if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND)
        fprintf(stderr, "network socket completion failed (%s)\n", runtime_status_to_string(status));
}

void network_progress_accept(Networking *networking, NetworkSocketKey key)
{
    if (pthread_mutex_lock(&networking->lock))
        abort();
    NetworkSocket *listener = network_find_socket(networking, key);
    NetworkAcceptJob *job = listener ? listener->accepts : NULL;
    AsyncEndpointId readiness_id = 0;
    if (job && job->operation_id) {
        if (!atomic_load_explicit(&listener->ready_job, memory_order_relaxed)) {
            int error = progress_accept_locked(networking, listener, job);
            if (error != EAGAIN && error != EWOULDBLOCK && error != EINTR) {
                job->output.status = network_error_from_errno(error).ntstatus;
                atomic_store_explicit(&listener->ready_job_bytes, job->output.received, memory_order_relaxed);
                atomic_store_explicit(&listener->ready_job, job->operation_id, memory_order_release);
            }
        }
        if (atomic_load_explicit(&listener->ready_job, memory_order_relaxed))
            readiness_id = listener->readiness_id;
    }
    pthread_mutex_unlock(&networking->lock);
    notify_socket_job(networking, readiness_id, ASYNC_READ);
}

RuntimeStatus network_socket_accept_result(Networking *networking, NetworkSocketKey listener, uint64_t operation_id,
                                            void *buffer, size_t capacity, NetworkAcceptOutput *output)
{
    if (!networking || !operation_id || !output || (!buffer && capacity))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (pthread_mutex_lock(&networking->lock))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    NetworkSocket *source = network_find_socket(networking, listener);
    NetworkAcceptJob *job = source ? source->accepts : NULL;
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (job && atomic_load_explicit(&source->ready_job, memory_order_relaxed) == operation_id) {
        if (job->output.received > capacity)
            status = RUNTIME_STATUS_LIMIT_REACHED;
        else {
            if (job->output.received)
                memcpy(buffer, job->data, job->output.received);
            *output = job->output;
            status = RUNTIME_STATUS_OK;
        }
    }
    pthread_mutex_unlock(&networking->lock);
    return status;
}

RuntimeStatus network_socket_stage_connect(Networking *networking, NetworkSocketKey key, uint32_t thread_id, uint64_t user,
                                            const void *data, size_t size)
{
    if (!networking || !thread_id || !user || (size && !data) || size > NETWORK_ACCEPT_RECEIVE_LIMIT)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    NetworkConnectJob *job = calloc(1, sizeof(*job) + size);
    if (!job)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    job->thread_id = thread_id;
    job->user = user;
    job->size = size;
    if (size)
        memcpy(job->data, data, size);
    if (pthread_mutex_lock(&networking->lock)) {
        free(job);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    NetworkSocket *socket = network_find_socket(networking, key);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (socket) {
        status = RUNTIME_STATUS_INVALID_ARGUMENT;
        if (!socket->connect && !socket->listening && (socket->connecting || socket->connection_events)) {
            socket->connect = job;
            status = RUNTIME_STATUS_OK;
        }
    }
    pthread_mutex_unlock(&networking->lock);
    if (status != RUNTIME_STATUS_OK)
        free(job);
    return status;
}

RuntimeStatus network_socket_attach_connect(Networking *networking, NetworkSocketKey key, uint64_t user,
                                              uint64_t operation_id)
{
    if (!networking)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (pthread_mutex_lock(&networking->lock))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    NetworkSocket *socket = network_find_socket(networking, key);
    NetworkConnectJob *job = socket ? socket->connect : NULL;
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (job && job->user == user) {
        status = RUNTIME_STATUS_OK;
        if (operation_id)
            job->operation_id = operation_id;
        else {
            free(job);
            socket->connect = NULL;
        }
    }
    pthread_mutex_unlock(&networking->lock);
    return status;
}

static int progress_connect_locked(Networking *networking, NetworkSocket *socket, NetworkConnectJob *job)
{
    if (socket->connecting)
        return EAGAIN;
    if (socket->connection_events & NETWORK_AFD_CONNECT_ERROR) {
        job->status = socket->connection_status;
        return 0;
    }
    if (job->sent == job->size)
        return 0;
    if (!networking->backend.transfer)
        return EOPNOTSUPP;
    size_t transferred = 0;
    int error = networking->backend.transfer(networking->backend_context, socket->transport, &socket->parameters,
        true, job->data + job->sent, job->size - job->sent, NULL, &transferred);
    job->sent += transferred;
    return !error && job->sent < job->size ? EAGAIN : error;
}

void network_progress_connect(Networking *networking, NetworkSocketKey key)
{
    if (pthread_mutex_lock(&networking->lock))
        abort();
    NetworkSocket *socket = network_find_socket(networking, key);
    NetworkConnectJob *job = socket ? socket->connect : NULL;
    AsyncEndpointId readiness_id = 0;
    if (job && job->operation_id) {
        if (!atomic_load_explicit(&socket->ready_job, memory_order_relaxed)) {
            int error = progress_connect_locked(networking, socket, job);
            if (error != EAGAIN && error != EWOULDBLOCK && error != EINTR) {
                if (error)
                    job->status = network_error_from_errno(error).ntstatus;
                atomic_store_explicit(&socket->ready_job_bytes, job->sent, memory_order_relaxed);
                atomic_store_explicit(&socket->ready_job, job->operation_id, memory_order_release);
            }
        }
        if (atomic_load_explicit(&socket->ready_job, memory_order_relaxed))
            readiness_id = socket->readiness_id;
    }
    pthread_mutex_unlock(&networking->lock);
    notify_socket_job(networking, readiness_id, ASYNC_WRITE);
}

RuntimeStatus network_socket_connect_result(Networking *networking, NetworkSocketKey key, uint64_t operation_id,
                                             uint32_t *out_status)
{
    if (!networking || !out_status || !operation_id)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (pthread_mutex_lock(&networking->lock))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    NetworkSocket *socket = network_find_socket(networking, key);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (socket && socket->connect && atomic_load_explicit(&socket->ready_job, memory_order_relaxed) == operation_id) {
        *out_status = socket->connect->status;
        status = RUNTIME_STATUS_OK;
    }
    pthread_mutex_unlock(&networking->lock);
    return status;
}

RuntimeStatus network_socket_settings(Networking *networking, NetworkSocketKey key,
                                       NetworkSocketParameters *out_parameters, bool *out_nonblocking)
{
    if (!networking || (!out_parameters && !out_nonblocking))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (pthread_mutex_lock(&networking->lock))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    NetworkSocket *socket = network_find_socket(networking, key);
    if (socket) {
        if (out_parameters)
            *out_parameters = socket->parameters;
        if (out_nonblocking)
            *out_nonblocking = socket->nonblocking;
    }
    pthread_mutex_unlock(&networking->lock);
    return socket ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_FOUND;
}

RuntimeStatus network_socket_set_nonblocking(Networking *networking, NetworkSocketKey key, bool nonblocking)
{
    if (!networking)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (pthread_mutex_lock(&networking->lock))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    NetworkSocket *socket = network_find_socket(networking, key);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (socket) {
        status = !nonblocking && socket->event_mask ? RUNTIME_STATUS_INVALID_ARGUMENT : RUNTIME_STATUS_OK;
        if (status == RUNTIME_STATUS_OK)
            socket->nonblocking = nonblocking;
    }
    pthread_mutex_unlock(&networking->lock);
    return status;
}

RuntimeStatus network_socket_track_operation(Networking *networking, NetworkSocketKey key, bool writing,
                                              uint64_t operation_id)
{
    if (!networking || !operation_id)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (pthread_mutex_lock(&networking->lock))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    NetworkSocket *socket = network_find_socket(networking, key);
    if (socket)
        network_arm_socket_operation(socket, writing ? ASYNC_WRITE : ASYNC_READ, operation_id);
    pthread_mutex_unlock(&networking->lock);
    return socket ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_FOUND;
}

RuntimeStatus network_socket_close(Networking *networking, NetworkSocketKey key)
{
    if (!networking) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&networking->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    NetworkSocket *socket = network_find_socket(networking, key);
    if (!socket || socket->in_flight_calls) {
        pthread_mutex_unlock(&networking->lock);
        return socket ? RUNTIME_STATUS_BUSY : RUNTIME_STATUS_NOT_FOUND;
    }
    socket->transitioning = true;
    pthread_mutex_unlock(&networking->lock);

    RuntimeStatus status = async_poller_unregister(async_queue_poller(networking->queue), socket->readiness_id);
    if (pthread_mutex_lock(&networking->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    *socket_link(networking, key.process_id, key.handle) = socket->next;
    int error = networking->backend.close(networking->backend_context, socket->transport);
    pthread_mutex_unlock(&networking->lock);
    server_object_release(socket->event);
    release_socket(socket);
    return status == RUNTIME_STATUS_OK || status == RUNTIME_STATUS_NOT_FOUND ?
           network_transport_status(error, NULL) : status;
}

static RuntimeStatus close_matching_sockets(Networking *networking, uint32_t process_id)
{
    RuntimeStatus first_failure = RUNTIME_STATUS_OK;
    for (;;) {
        if (pthread_mutex_lock(&networking->lock)) {
            return RUNTIME_STATUS_INTERNAL_ERROR;
        }
        NetworkSocket *socket = networking->sockets;
        while (socket && process_id && socket->key.process_id != process_id) {
            socket = socket->next;
        }
        NetworkSocketKey key = socket ? socket->key : (NetworkSocketKey){0};
        bool busy = socket && (socket->transitioning || socket->in_flight_calls);
        pthread_mutex_unlock(&networking->lock);
        if (busy) {
            return RUNTIME_STATUS_BUSY;
        }
        if (!key.handle) {
            return first_failure;
        }
        RuntimeStatus status = network_socket_close(networking, key);
        if (first_failure == RUNTIME_STATUS_OK) {
            first_failure = status;
        }
    }
}

RuntimeStatus networking_remove_process(Networking *networking, uint32_t process_id)
{
    return networking && process_id ? close_matching_sockets(networking, process_id) :
           RUNTIME_STATUS_INVALID_ARGUMENT;
}

RuntimeStatus networking_destroy(Networking *networking)
{
    if (!networking) {
        return RUNTIME_STATUS_OK;
    }
    if (networking->readiness_started) {
        if (pthread_mutex_lock(&networking->lock))
            return RUNTIME_STATUS_INTERNAL_ERROR;
        networking->readiness_stopping = true;
        int signal_error = pthread_cond_signal(&networking->readiness_changed);
        pthread_mutex_unlock(&networking->lock);
        if (signal_error || pthread_join(networking->readiness_thread, NULL))
            return RUNTIME_STATUS_INTERNAL_ERROR;
        networking->readiness_started = false;
    }
    RuntimeStatus status = close_matching_sockets(networking, 0);
    if (networking->sockets) {
        return status;
    }
    if (pthread_cond_destroy(&networking->readiness_changed) || pthread_mutex_destroy(&networking->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    free(networking);
    return status;
}

RuntimeStatus network_pin_socket(Networking *networking, NetworkSocketKey key, NetworkSocket **out_socket)
{
    if (pthread_mutex_lock(&networking->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    NetworkSocket *socket = network_find_socket(networking, key);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (socket) {
        if (socket->in_flight_calls == SIZE_MAX) {
            status = RUNTIME_STATUS_LIMIT_REACHED;
        } else {
            ++socket->in_flight_calls;
            *out_socket = socket;
            status = RUNTIME_STATUS_OK;
        }
    }
    pthread_mutex_unlock(&networking->lock);
    return status;
}

RuntimeStatus network_unpin_socket(Networking *networking, NetworkSocket *socket)
{
    if (pthread_mutex_lock(&networking->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    --socket->in_flight_calls;
    pthread_mutex_unlock(&networking->lock);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus network_socket_cancel(Networking *networking, NetworkSocketKey key,
                                    uint64_t iosb, uint32_t thread_id, size_t *out_count)
{
    if (!networking || !out_count) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    NetworkSocket *socket;
    RuntimeStatus status = network_pin_socket(networking, key, &socket);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    status = async_queue_cancel(networking->queue, key.process_id, key.handle, iosb, thread_id, out_count);
    RuntimeStatus release_status = network_unpin_socket(networking, socket);
    return status == RUNTIME_STATUS_OK ? release_status : status;
}

RuntimeStatus network_socket_export_descriptor(Networking *networking, NetworkSocketKey key, int *out_descriptor,
                                               NetworkError *out_error)
{
    if (!networking || !out_descriptor)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_descriptor = -1;
    network_transport_status(0, out_error);
    if (!networking->backend.duplicate_descriptor)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    if (pthread_mutex_lock(&networking->lock))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    NetworkSocket *socket = network_find_socket(networking, key);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (socket) {
        int error = networking->backend.duplicate_descriptor(networking->backend_context, socket->transport,
                                                               out_descriptor);
        status = network_transport_status(error, out_error);
    }
    pthread_mutex_unlock(&networking->lock);
    return status;
}

RuntimeStatus network_socket_integer_option(Networking *networking, NetworkSocketKey key, NetworkSocketOption option,
                                            bool writing, int *value, NetworkError *out_error)
{
    if (!networking || !value)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    network_transport_status(0, out_error);
    if (pthread_mutex_lock(&networking->lock))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    NetworkSocket *socket = network_find_socket(networking, key);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (socket) {
        if (option == NETWORK_SOCKET_IPV6_ONLY && writing && socket->bound) {
            status = RUNTIME_STATUS_INVALID_ARGUMENT;
        } else if (option == NETWORK_SOCKET_IPV6_ONLY && socket->parameters.family != NETWORK_FAMILY_IPV6) {
            status = writing ? RUNTIME_STATUS_OK : RUNTIME_STATUS_INVALID_ARGUMENT;
        } else if (option == NETWORK_SOCKET_IPV6_ONLY && !writing) {
            *value = socket->parameters.ipv6_only;
            status = RUNTIME_STATUS_OK;
        } else if (!networking->backend.integer_option) {
            status = RUNTIME_STATUS_NOT_SUPPORTED;
        } else {
            int error = networking->backend.integer_option(networking->backend_context, socket->transport,
                                                           option, writing, value);
            status = network_transport_status(error, out_error);
            if (!error && option == NETWORK_SOCKET_IPV6_ONLY)
                socket->parameters.ipv6_only = *value != 0;
        }
    }
    pthread_mutex_unlock(&networking->lock);
    return status;
}

RuntimeStatus network_socket_boolean_option(Networking *networking, NetworkSocketKey key, NetworkSocketOption option,
                                            bool writing, bool *enabled, NetworkError *out_error)
{
    if (!networking || !enabled)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    network_transport_status(0, out_error);
    if (!networking->backend.boolean_option)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    if (pthread_mutex_lock(&networking->lock))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    NetworkSocket *socket = network_find_socket(networking, key);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (socket) {
        int error = networking->backend.boolean_option(networking->backend_context, socket->transport, option,
                                                       writing, enabled);
        status = network_transport_status(error, out_error);
    }
    pthread_mutex_unlock(&networking->lock);
    return status;
}

RuntimeStatus network_socket_readable_bytes(Networking *networking, NetworkSocketKey key, uint32_t *out_size,
                                            NetworkError *out_error)
{
    if (!networking || !out_size)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_size = 0;
    network_transport_status(0, out_error);
    if (!networking->backend.readable_bytes)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    if (pthread_mutex_lock(&networking->lock))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    NetworkSocket *socket = network_find_socket(networking, key);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (socket) {
        int error = socket->listening ? 0 :
            networking->backend.readable_bytes(networking->backend_context, socket->transport, out_size);
        status = network_transport_status(error, out_error);
    }
    pthread_mutex_unlock(&networking->lock);
    return status;
}

RuntimeStatus network_socket_command(Networking *networking, NetworkSocketKey key,
                                     NetworkSocketCommand command, NetworkAddress *address, int backlog,
                                     NetworkError *out_error)
{
    if (!networking || command < NETWORK_SOCKET_BIND || command > NETWORK_SOCKET_PEER_ADDRESS ||
        (command == NETWORK_SOCKET_LISTEN ? backlog < 0 : !address)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    network_transport_status(0, out_error);
    if (!networking->backend.command) {
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
    if (pthread_mutex_lock(&networking->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    NetworkSocket *socket = network_find_socket(networking, key);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (socket) {
        int error = networking->backend.command(networking->backend_context, socket->transport,
                                                 &socket->parameters, command, address, backlog);
        status = network_transport_status(error, out_error);
        if (command == NETWORK_SOCKET_CONNECT) {
            if (!error || error == EINPROGRESS || error == EWOULDBLOCK) {
                socket->connecting = error != 0;
                socket->connection_events = error ? 0 : NETWORK_AFD_CONNECT;
                socket->connection_status = 0;
                socket->previous_events &= ~(NETWORK_AFD_CONNECT | NETWORK_AFD_CONNECT_ERROR);
            }
        } else if (command == NETWORK_SOCKET_LISTEN && !error) {
            socket->listening = true;
        } else if (command == NETWORK_SOCKET_BIND && !error) {
            socket->bound = true;
        }
    }
    pthread_mutex_unlock(&networking->lock);
    return status;
}

static RuntimeStatus transfer_data(Networking *networking, NetworkSocketKey key, bool sending,
                                   void *buffer, size_t size, NetworkAddress *address,
                                   size_t *out_size, NetworkError *out_error)
{
    if (!networking || (!buffer && size) || !out_size) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    *out_size = 0;
    network_transport_status(0, out_error);
    if (!networking->backend.transfer) {
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
    if (pthread_mutex_lock(&networking->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    NetworkSocket *socket = network_find_socket(networking, key);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (socket) {
        int error = networking->backend.transfer(networking->backend_context, socket->transport,
                                                  &socket->parameters, sending, buffer, size, address, out_size);
        status = network_transport_status(error, out_error);
        if (!sending) {
            socket->previous_events &= ~NETWORK_AFD_READ;
        } else if (status == RUNTIME_STATUS_BUSY) {
            socket->previous_events &= ~NETWORK_AFD_WRITE;
        }
    }
    pthread_mutex_unlock(&networking->lock);
    return status;
}

RuntimeStatus network_socket_send(Networking *networking, NetworkSocketKey key,
                                  const void *buffer, size_t size, const NetworkAddress *address,
                                  size_t *out_size, NetworkError *out_error)
{
    NetworkAddress destination;
    if (address) {
        destination = *address;
    }
    return transfer_data(networking, key, true, (void *)buffer, size, address ? &destination : NULL,
                         out_size, out_error);
}

RuntimeStatus network_socket_receive(Networking *networking, NetworkSocketKey key,
                                     void *buffer, size_t size, NetworkAddress *address,
                                     size_t *out_size, NetworkError *out_error)
{
    return transfer_data(networking, key, false, buffer, size, address, out_size, out_error);
}
