#include "networking_internal.h"

#include <errno.h>
#include <stdlib.h>

static AsyncResult socket_ready(void *context, const AsyncOperation *operation)
{
    (void)context;
    (void)operation;
    return (AsyncResult){.status = ASYNC_STATUS_ALERTED};
}

static const AsyncEndpointOps socket_readiness = {.start = socket_ready, .ready = socket_ready};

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
    AsyncEndpointId readiness_id;
    RuntimeStatus status = async_poller_register(async_queue_poller(networking->queue),
                                                  socket->key.process_id, socket->key.handle,
                                                  ASYNC_READ | ASYNC_WRITE, socket->parameters.overlapped,
                                                  &socket_readiness, NULL, &readiness_id);
    if (pthread_mutex_lock(&networking->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    if (status == RUNTIME_STATUS_OK) {
        socket->readiness_id = readiness_id;
        socket->transitioning = false;
        *out_key = socket->key;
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

RuntimeStatus network_socket_accept(Networking *networking, NetworkSocketKey listener, ServerHandle handle,
                                    NetworkSocketKey *out_key, NetworkAddress *out_peer, NetworkError *out_error)
{
    if (!networking || !out_key || !handle) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    network_transport_status(0, out_error);
    if (!networking->backend.accept) {
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
    NetworkSocket *socket = calloc(1, sizeof(*socket));
    if (!socket) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    if (pthread_mutex_lock(&networking->lock)) {
        free(socket);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    NetworkSocket *listening_socket = network_find_socket(networking, listener);
    RuntimeStatus status = listening_socket ? socket_slot_status(networking, listener.process_id, handle) :
                           RUNTIME_STATUS_NOT_FOUND;
    NetworkAddress peer = {0};
    if (status == RUNTIME_STATUS_OK) {
        socket->parameters = listening_socket->parameters;
        int error = networking->backend.accept(networking->backend_context, listening_socket->transport,
                                                &socket->parameters, &socket->transport, out_peer ? &peer : NULL);
        listening_socket->previous_events &= ~NETWORK_AFD_ACCEPT;
        status = network_transport_status(error, out_error);
        if (status == RUNTIME_STATUS_OK) {
            socket->connection_events = NETWORK_AFD_CONNECT;
            reserve_socket(networking, socket, listener.process_id, handle);
        }
    }
    pthread_mutex_unlock(&networking->lock);
    if (status != RUNTIME_STATUS_OK) {
        free(socket);
        return status;
    }
    status = publish_socket(networking, socket, out_key);
    if (status == RUNTIME_STATUS_OK && out_peer) {
        *out_peer = peer;
    }
    return status;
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
    free(socket);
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
    RuntimeStatus status = close_matching_sockets(networking, 0);
    if (networking->sockets) {
        return status;
    }
    if (pthread_mutex_destroy(&networking->lock)) {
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
