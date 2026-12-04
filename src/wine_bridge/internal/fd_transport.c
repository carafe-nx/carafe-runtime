#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

#include "wine_bridge_internal.h"

static pthread_mutex_t descriptor_lock = PTHREAD_MUTEX_INITIALIZER;
static WineBridgeConnection *connections;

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

static RuntimeStatus close_matching_connections(RuntimeContext *runtime, GuestProcess *process)
{
    RuntimeStatus status = RUNTIME_STATUS_OK;
    lock_descriptors();
    for (WineBridgeConnection *connection = connections; connection; connection = connection->next)
        if ((process ? connection->process == process : connection->runtime == runtime) &&
            close_queues(connection) != RUNTIME_STATUS_OK)
            status = RUNTIME_STATUS_IO_ERROR;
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
    return connection ? queue_descriptor(connection, &connection->incoming, 0, descriptor, true, false) :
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
