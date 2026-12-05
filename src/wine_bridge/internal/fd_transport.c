#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

#include "protocol_internal.h"

typedef struct WineThreadTransport {
    struct WineThreadTransport *next;
    RuntimeContext *runtime;
    GuestProcess *process;
    WineBridgeConnection *connection;
    uint32_t thread_id;
    int request_fd;
    int reply_fd;
    int wait_fd;
    bool attaching;
} WineThreadTransport;

static pthread_mutex_t descriptor_lock = PTHREAD_MUTEX_INITIALIZER;
static WineBridgeConnection *connections;
static WineThreadTransport *thread_transports;

static void lock_descriptors(void)
{
    if (pthread_mutex_lock(&descriptor_lock) != 0)
        abort();
}

static void unlock_descriptors(void)
{
    if (pthread_mutex_unlock(&descriptor_lock) != 0)
        abort();
}

void wine_bridge_fd_connect(WineBridgeConnection *connection)
{
    lock_descriptors();
    connection->next = connections;
    connections = connection;
    unlock_descriptors();
}

static PendingDescriptor **descriptor_slot(DescriptorQueue *queue, bool match_cookie, uint64_t cookie)
{
    PendingDescriptor **slot = &queue->head;
    while (*slot && (!match_cookie || (*slot)->cookie != cookie))
        slot = &(*slot)->next;
    return slot;
}

static int pop_descriptor(DescriptorQueue *queue, PendingDescriptor **slot, uint32_t *out_cookie)
{
    PendingDescriptor *pending = *slot;
    int descriptor = pending->descriptor;
    *slot = pending->next;
    if (out_cookie)
        *out_cookie = (uint32_t)pending->cookie;
    if (pending == &queue->first)
        queue->first_queued = false;
    else
        free(pending);
    return descriptor;
}

static RuntimeStatus drain_descriptors(DescriptorQueue *queue)
{
    RuntimeStatus status = RUNTIME_STATUS_OK;
    while (queue->head)
        if (close(pop_descriptor(queue, &queue->head, NULL)) != 0)
            status = RUNTIME_STATUS_IO_ERROR;
    return status;
}

static RuntimeStatus close_queues(WineBridgeConnection *connection)
{
    atomic_store_explicit(&connection->exited, true, memory_order_release);
    RuntimeStatus incoming = drain_descriptors(&connection->incoming);
    RuntimeStatus outgoing = drain_descriptors(&connection->outgoing);
    return incoming == RUNTIME_STATUS_OK ? outgoing : incoming;
}

static RuntimeStatus close_thread_descriptors(WineThreadTransport *transport)
{
    RuntimeStatus status = RUNTIME_STATUS_OK;
    int *descriptors[] = {&transport->request_fd, &transport->reply_fd, &transport->wait_fd};
    for (size_t index = 0; index < sizeof(descriptors) / sizeof(*descriptors); ++index) {
        int *descriptor = descriptors[index];
        if (*descriptor >= 0 && close(*descriptor) != 0)
            status = RUNTIME_STATUS_IO_ERROR;
        *descriptor = -1;
    }
    return status;
}

static void unlink_thread_transport(WineThreadTransport **slot)
{
    WineThreadTransport *transport = *slot;
    *slot = transport->next;
    free(transport);
}

static RuntimeStatus close_matching_connections(RuntimeContext *runtime, GuestProcess *process)
{
    RuntimeStatus status = RUNTIME_STATUS_OK;
    lock_descriptors();
    for (WineBridgeConnection *connection = connections; connection; connection = connection->next)
        if ((process ? connection->process == process : connection->runtime == runtime) &&
            close_queues(connection) != RUNTIME_STATUS_OK)
            status = RUNTIME_STATUS_IO_ERROR;
    WineThreadTransport **slot = &thread_transports;
    while (*slot) {
        WineThreadTransport *transport = *slot;
        if (process ? transport->process == process : transport->runtime == runtime) {
            if (close_thread_descriptors(transport) != RUNTIME_STATUS_OK)
                status = RUNTIME_STATUS_IO_ERROR;
            unlink_thread_transport(slot);
        } else {
            slot = &transport->next;
        }
    }
    unlock_descriptors();
    return status;
}

RuntimeStatus wine_bridge_fd_process_exit(GuestProcess *process)
{
    return close_matching_connections(NULL, process);
}

RuntimeStatus wine_bridge_fd_shutdown(RuntimeContext *runtime)
{
    return close_matching_connections(runtime, NULL);
}

RuntimeStatus wine_bridge_fd_wake_async(RuntimeContext *runtime, const AsyncOperation *operation)
{
    lock_descriptors();
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    for (WineBridgeConnection *connection = connections; connection; connection = connection->next) {
        if (connection->runtime != runtime || connection->thread_id != operation->registration.thread_id ||
            processes_guest_process_id(connection->process) != operation->process_id ||
            atomic_load_explicit(&connection->exited, memory_order_relaxed))
            continue;
        status = synchronization_queue_apc(connection->synchronization_thread, true, WINE_BRIDGE_ASYNC_APC);
        break;
    }
    unlock_descriptors();
    return status;
}

RuntimeStatus wine_bridge_fd_disconnect(WineBridgeConnection *connection)
{
    lock_descriptors();
    WineBridgeConnection **slot = &connections;
    while (*slot != connection)
        slot = &(*slot)->next;
    *slot = connection->next;
    RuntimeStatus status = close_queues(connection);
    WineThreadTransport **thread_slot = &thread_transports;
    while (*thread_slot && (*thread_slot)->connection != connection)
        thread_slot = &(*thread_slot)->next;
    if (*thread_slot) {
        RuntimeStatus cleanup = close_thread_descriptors(*thread_slot);
        unlink_thread_transport(thread_slot);
        if (status == RUNTIME_STATUS_OK)
            status = cleanup;
    }
    unlock_descriptors();
    return status;
}

static RuntimeStatus queue_descriptor(WineBridgeConnection *connection, DescriptorQueue *queue,
                                      uint64_t cookie, int descriptor, bool duplicate, bool match_cookie)
{
    if (descriptor < 0)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    lock_descriptors();
    PendingDescriptor **slot = descriptor_slot(queue, match_cookie, cookie);
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (atomic_load_explicit(&connection->exited, memory_order_relaxed))
        status = RUNTIME_STATUS_NOT_FOUND;
    else if (*slot)
        status = RUNTIME_STATUS_ALREADY_EXISTS;
    else {
        PendingDescriptor *pending = queue->first_queued ? malloc(sizeof(*pending)) : &queue->first;
        if (!pending)
            status = RUNTIME_STATUS_OUT_OF_MEMORY;
        else {
            int queued = descriptor;
            if (duplicate) {
#if defined(__SWITCH__)
                queued = dup(descriptor);
#else
                queued = fcntl(descriptor, F_DUPFD_CLOEXEC, 0);
#endif
            }
            if (queued < 0) {
                status = errno == EBADF ? RUNTIME_STATUS_INVALID_ARGUMENT : RUNTIME_STATUS_IO_ERROR;
                if (pending != &queue->first)
                    free(pending);
            } else {
                *pending = (PendingDescriptor){.cookie = cookie, .descriptor = queued};
                if (pending == &queue->first)
                    queue->first_queued = true;
                *slot = pending;
            }
        }
    }
    unlock_descriptors();
    return status;
}

static RuntimeStatus take_descriptor(DescriptorQueue *queue, bool match_cookie, uint64_t cookie,
                                     uint32_t *out_cookie, int *out_descriptor)
{
    if (!out_descriptor)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    lock_descriptors();
    PendingDescriptor **slot = match_cookie ? descriptor_slot(queue, true, cookie) : &queue->head;
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (*slot && (!out_cookie || (*slot)->cookie <= UINT32_MAX)) {
        *out_descriptor = pop_descriptor(queue, slot, out_cookie);
        status = RUNTIME_STATUS_OK;
    }
    unlock_descriptors();
    return status;
}

RuntimeStatus wine_bridge_queue_fd(WineBridgeConnection *connection, uint64_t cookie, int descriptor)
{
    return connection ? queue_descriptor(connection, &connection->outgoing, cookie, descriptor, false, true) :
                        RUNTIME_STATUS_INVALID_ARGUMENT;
}

RuntimeStatus wine_bridge_take_fd(WineBridgeConnection *connection, uint64_t cookie, int *out_descriptor)
{
    return connection ? take_descriptor(&connection->outgoing, true, cookie, NULL, out_descriptor) :
                        RUNTIME_STATUS_INVALID_ARGUMENT;
}

RuntimeStatus wine_bridge_server_send_fd(WineBridgeConnection *connection, int descriptor)
{
    return connection ? queue_descriptor(connection, &connection->incoming, (uint32_t)descriptor,
                                         descriptor, true, false) :
                        RUNTIME_STATUS_INVALID_ARGUMENT;
}

RuntimeStatus wine_bridge_server_receive_fd(WineBridgeConnection *connection, uint32_t *out_handle, int *out_descriptor)
{
    return connection && out_handle ? take_descriptor(&connection->outgoing, false, 0, out_handle, out_descriptor) :
                                      RUNTIME_STATUS_INVALID_ARGUMENT;
}

RuntimeStatus wine_bridge_server_queue_fd(WineBridgeConnection *connection, int descriptor, uint32_t handle)
{
    return connection ? queue_descriptor(connection, &connection->outgoing, handle, descriptor, true, false) :
                        RUNTIME_STATUS_INVALID_ARGUMENT;
}

RuntimeStatus wine_bridge_server_take_client_fd(WineBridgeConnection *connection, int *out_descriptor)
{
    return connection ? take_descriptor(&connection->incoming, false, 0, NULL, out_descriptor) :
                        RUNTIME_STATUS_INVALID_ARGUMENT;
}

RuntimeStatus wine_bridge_take_client_descriptor(WineBridgeConnection *connection, int source, int *out_descriptor)
{
    return connection && source >= 0 ? take_descriptor(&connection->incoming, true, (uint32_t)source,
                                                        NULL, out_descriptor) : RUNTIME_STATUS_INVALID_ARGUMENT;
}

static WineThreadTransport **thread_transport_slot(RuntimeContext *runtime, uint32_t thread_id)
{
    WineThreadTransport **slot = &thread_transports;
    while (*slot && ((*slot)->runtime != runtime || (*slot)->thread_id != thread_id))
        slot = &(*slot)->next;
    return slot;
}

RuntimeStatus wine_bridge_stage_thread(WineBridgeConnection *connection, uint32_t thread_id, int request_fd)
{
    WineThreadTransport *transport = calloc(1, sizeof(*transport));
    if (!transport)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    *transport = (WineThreadTransport){.runtime = connection->runtime, .process = connection->process,
                                      .thread_id = thread_id, .request_fd = request_fd,
                                      .reply_fd = -1, .wait_fd = -1};
    lock_descriptors();
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (atomic_load_explicit(&connection->exited, memory_order_relaxed))
        status = RUNTIME_STATUS_NOT_FOUND;
    else if (*thread_transport_slot(transport->runtime, thread_id))
        status = RUNTIME_STATUS_ALREADY_EXISTS;
    else {
        transport->next = thread_transports;
        thread_transports = transport;
    }
    unlock_descriptors();
    if (status != RUNTIME_STATUS_OK)
        free(transport);
    return status;
}

static RuntimeStatus claim_thread(RuntimeContext *runtime, uint32_t thread_id, uint32_t *out_pid)
{
    lock_descriptors();
    WineThreadTransport *transport = *thread_transport_slot(runtime, thread_id);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (transport && !transport->connection && !transport->attaching) {
        transport->attaching = true;
        *out_pid = processes_guest_process_id(transport->process);
        status = RUNTIME_STATUS_OK;
    }
    unlock_descriptors();
    return status;
}

static RuntimeStatus discard_thread_transport(WineThreadTransport **slot)
{
    RuntimeStatus status = close_thread_descriptors(*slot);
    unlink_thread_transport(slot);
    return status;
}

RuntimeStatus wine_bridge_attach_thread(uint32_t thread_id, WineBridgeConnection **out_connection)
{
    if (!out_connection || !thread_id)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_connection = NULL;
    if (wine_bridge_current_connection())
        return RUNTIME_STATUS_BUSY;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    uint32_t process_id;
    RuntimeStatus status = claim_thread(runtime, thread_id, &process_id);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WineBridgeConnection *connection = NULL;
    status = wine_bridge_connect(runtime, process_id, GUEST_CURRENT_PROCESS_HANDLE, thread_id, &connection);
    if (status == RUNTIME_STATUS_OK)
        status = wine_bridge_bind_current_connection(connection);
    lock_descriptors();
    WineThreadTransport **slot = thread_transport_slot(runtime, thread_id);
    bool discard = *slot && status != RUNTIME_STATUS_OK;
    if (!*slot) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (discard) {
        RuntimeStatus cleanup = discard_thread_transport(slot);
        if (cleanup != RUNTIME_STATUS_OK)
            status = cleanup;
    } else {
        (*slot)->attaching = false;
        (*slot)->connection = connection;
    }
    unlock_descriptors();
    if (status != RUNTIME_STATUS_OK && connection) {
        RuntimeStatus cleanup = wine_bridge_disconnect(connection);
        if (cleanup != RUNTIME_STATUS_OK)
            status = cleanup;
    }
    if (discard) {
        RuntimeStatus cleanup = processes_guest_thread_exit(runtime, thread_id, wine_bridge_runtime_to_ntstatus(status));
        if (cleanup != RUNTIME_STATUS_OK && cleanup != RUNTIME_STATUS_NOT_FOUND)
            status = cleanup;
    }
    if (status == RUNTIME_STATUS_OK)
        *out_connection = connection;
    return status;
}

RuntimeStatus wine_bridge_init_thread_descriptors(WineBridgeConnection *connection, int reply_fd, int wait_fd)
{
    if (reply_fd < 0 || wait_fd < 0 || reply_fd == wait_fd)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    lock_descriptors();
    WineThreadTransport *transport = *thread_transport_slot(connection->runtime, connection->thread_id);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (transport && transport->connection == connection) {
        if (transport->reply_fd >= 0) {
            status = RUNTIME_STATUS_ALREADY_EXISTS;
        } else if (*descriptor_slot(&connection->incoming, true, (uint32_t)reply_fd) &&
                   *descriptor_slot(&connection->incoming, true, (uint32_t)wait_fd)) {
            PendingDescriptor **reply_slot = descriptor_slot(&connection->incoming, true, (uint32_t)reply_fd);
            transport->reply_fd = pop_descriptor(&connection->incoming, reply_slot, NULL);
            PendingDescriptor **wait_slot = descriptor_slot(&connection->incoming, true, (uint32_t)wait_fd);
            transport->wait_fd = pop_descriptor(&connection->incoming, wait_slot, NULL);
            status = RUNTIME_STATUS_OK;
        }
    }
    unlock_descriptors();
    return status;
}

RuntimeStatus wine_bridge_finish_thread(WineBridgeConnection *connection, uint32_t exit_code)
{
    if (!connection || !connection->thread_id)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RuntimeContext *runtime = connection->runtime;
    uint32_t thread_id = connection->thread_id;
    RuntimeStatus cleanup = wine_bridge_disconnect(connection);
    RuntimeStatus status = processes_guest_thread_exit(runtime, thread_id, exit_code);
    return status == RUNTIME_STATUS_OK ? cleanup : status;
}

RuntimeStatus wine_bridge_cancel_thread(uint32_t thread_id, uint32_t exit_code)
{
    WineBridgeConnection *caller = wine_bridge_current_connection();
    if (!caller)
        return RUNTIME_STATUS_NOT_FOUND;
    RuntimeContext *runtime = caller->runtime;
    lock_descriptors();
    WineThreadTransport **slot = thread_transport_slot(runtime, thread_id);
    WineThreadTransport *transport = *slot;
    if (!transport || transport->process != caller->process || transport->connection || transport->attaching) {
        unlock_descriptors();
        return RUNTIME_STATUS_NOT_FOUND;
    }
    RuntimeStatus cleanup = discard_thread_transport(slot);
    unlock_descriptors();
    RuntimeStatus status = processes_guest_thread_exit(runtime, thread_id, exit_code);
    return status == RUNTIME_STATUS_OK ? cleanup : status;
}

RuntimeStatus wine_bridge_set_fd_resolver(WineBridgeConnection *connection, WineBridgeResolveHandleFd resolve,
                                           void *context)
{
    if (!connection)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    connection->resolve_fd = resolve;
    connection->resolver_context = context;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wine_bridge_set_queued_fd_resolver(WineBridgeConnection *connection, WineBridgeResolveHandleFd resolve,
                                                 void *context)
{
    if (!connection)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    connection->resolve_queued_fd = resolve;
    connection->queued_resolver_context = context;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wine_bridge_resolve_descriptor(WineBridgeConnection *connection, uint64_t cookie,
                                              const WineBridgeHandleFdRequest *request,
                                              WineBridgeHandleFdReply *reply)
{
    if (!request->handle)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (!connection->resolve_fd && !connection->resolve_queued_fd)
        return RUNTIME_STATUS_BUSY;
    lock_descriptors();
    bool exited = atomic_load_explicit(&connection->exited, memory_order_relaxed);
    bool queued = *descriptor_slot(&connection->outgoing, true, cookie) != NULL;
    unlock_descriptors();
    if (exited)
        return RUNTIME_STATUS_NOT_FOUND;
    if (queued)
        return RUNTIME_STATUS_ALREADY_EXISTS;
    int descriptor = -1;
    RuntimeStatus status = connection->resolve_fd ?
        connection->resolve_fd(connection->resolver_context, connection->process, request, reply, &descriptor) :
        RUNTIME_STATUS_BUSY;
    if (status == RUNTIME_STATUS_BUSY && connection->resolve_queued_fd) {
        *reply = (WineBridgeHandleFdReply){0};
        descriptor = -1;
        status = connection->resolve_queued_fd(connection->queued_resolver_context, connection->process,
                                               request, reply, &descriptor);
    }
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (descriptor < 0)
        return RUNTIME_STATUS_INTERNAL_ERROR;
    if (reply->type == WINE_BRIDGE_FD_SOCKET || !connection->root_guest)
        reply->cacheable = false;
    status = wine_bridge_queue_fd(connection, cookie, descriptor);
    if (status != RUNTIME_STATUS_OK && close(descriptor) != 0)
        return RUNTIME_STATUS_IO_ERROR;
    return status;
}
