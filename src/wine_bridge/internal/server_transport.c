#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "synchronization.h"
#include "wine_bridge_internal.h"

typedef struct PendingDescriptor {
    struct PendingDescriptor *next;
    uint64_t cookie;
    int descriptor;
} PendingDescriptor;

struct WineBridgeConnection {
    RuntimeContext *runtime;
    GuestProcess *process;
    ServerObject *process_reference;
    uint32_t thread_id;
    PendingDescriptor *descriptors;
    PendingDescriptor first_descriptor;
    bool first_descriptor_queued;
    WineBridgeResolveHandleFd resolve_fd;
    void *resolver_context;
};

_Static_assert(sizeof(WineBridgeRequestHeader) == 12, "Wine protocol-963 request header size");
_Static_assert(sizeof(WineBridgeReplyHeader) == 8, "Wine protocol-963 reply header size");

uint32_t wine_bridge_server_protocol_version(void)
{
    return WINE_BRIDGE_PROTOCOL_VERSION;
}

WineBridgeNtStatus wine_bridge_runtime_to_ntstatus(RuntimeStatus status)
{
    switch (status) {
    case RUNTIME_STATUS_OK: return WINE_BRIDGE_STATUS_SUCCESS;
    case RUNTIME_STATUS_INVALID_ARGUMENT: return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    case RUNTIME_STATUS_OUT_OF_MEMORY: return WINE_BRIDGE_STATUS_NO_MEMORY;
    case RUNTIME_STATUS_NOT_FOUND: return WINE_BRIDGE_STATUS_INVALID_HANDLE;
    case RUNTIME_STATUS_ALREADY_EXISTS: return WINE_BRIDGE_STATUS_NAME_COLLISION;
    case RUNTIME_STATUS_NOT_SUPPORTED: return WINE_BRIDGE_STATUS_NOT_SUPPORTED;
    case RUNTIME_STATUS_BUSY: return WINE_BRIDGE_STATUS_DEVICE_BUSY;
    case RUNTIME_STATUS_IO_ERROR: return WINE_BRIDGE_STATUS_IO_DEVICE_ERROR;
    case RUNTIME_STATUS_PERMISSION_DENIED: return WINE_BRIDGE_STATUS_ACCESS_DENIED;
    case RUNTIME_STATUS_LIMIT_REACHED: return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    default: return WINE_BRIDGE_STATUS_UNSUCCESSFUL;
    }
}

RuntimeStatus wine_bridge_connect(RuntimeContext *runtime, uint32_t caller_id, ServerHandle handle,
                                   uint32_t thread_id, WineBridgeConnection **out_connection)
{
    if (!runtime || !caller_id || !out_connection)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_connection = NULL;
    WineBridgeConnection *connection = calloc(1, sizeof(*connection));
    if (!connection)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    RuntimeStatus status = processes_guest_process_reference(runtime, caller_id, handle, &connection->process,
                                                             &connection->process_reference);
    if (status != RUNTIME_STATUS_OK) {
        free(connection);
        return status;
    }
    connection->runtime = runtime;
    connection->thread_id = thread_id;
    *out_connection = connection;
    return RUNTIME_STATUS_OK;
}

static void release_descriptor_slot(WineBridgeConnection *connection, PendingDescriptor *descriptor)
{
    if (descriptor == &connection->first_descriptor)
        connection->first_descriptor_queued = false;
    else
        free(descriptor);
}

RuntimeStatus wine_bridge_disconnect(WineBridgeConnection *connection)
{
    if (!connection)
        return RUNTIME_STATUS_OK;
    RuntimeStatus status = RUNTIME_STATUS_OK;
    while (connection->descriptors) {
        PendingDescriptor *descriptor = connection->descriptors;
        connection->descriptors = descriptor->next;
        if (close(descriptor->descriptor) != 0)
            status = RUNTIME_STATUS_IO_ERROR;
        release_descriptor_slot(connection, descriptor);
    }
    server_object_release(connection->process_reference);
    free(connection);
    return status;
}

GuestProcess *wine_bridge_connection_process(const WineBridgeConnection *connection)
{
    return connection ? connection->process : NULL;
}

RuntimeContext *wine_bridge_connection_runtime(const WineBridgeConnection *connection)
{
    return connection ? connection->runtime : NULL;
}

uint32_t wine_bridge_connection_thread(const WineBridgeConnection *connection)
{
    return connection ? connection->thread_id : 0;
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

static PendingDescriptor **descriptor_slot(WineBridgeConnection *connection, uint64_t cookie)
{
    PendingDescriptor **slot = &connection->descriptors;
    while (*slot && (*slot)->cookie != cookie)
        slot = &(*slot)->next;
    return slot;
}

RuntimeStatus wine_bridge_queue_fd(WineBridgeConnection *connection, uint64_t cookie, int descriptor)
{
    if (!connection || descriptor < 0)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    PendingDescriptor **slot = descriptor_slot(connection, cookie);
    if (*slot)
        return RUNTIME_STATUS_ALREADY_EXISTS;
    PendingDescriptor *pending = connection->first_descriptor_queued ? malloc(sizeof(*pending)) :
                                                                      &connection->first_descriptor;
    if (!pending)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    *pending = (PendingDescriptor){.cookie = cookie, .descriptor = descriptor};
    if (pending == &connection->first_descriptor)
        connection->first_descriptor_queued = true;
    *slot = pending;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wine_bridge_take_fd(WineBridgeConnection *connection, uint64_t cookie, int *out_descriptor)
{
    if (!connection || !out_descriptor)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    PendingDescriptor **slot = descriptor_slot(connection, cookie);
    PendingDescriptor *pending = *slot;
    if (!pending)
        return RUNTIME_STATUS_NOT_FOUND;
    *slot = pending->next;
    *out_descriptor = pending->descriptor;
    release_descriptor_slot(connection, pending);
    return RUNTIME_STATUS_OK;
}

static bool valid_call(WineBridgeConnection *connection, const ServerRequest *request, ServerReply *reply)
{
    if (reply)
        reply->size = 0;
    return connection && request && reply && (!request->size || request->data) &&
           (!reply->capacity || reply->data);
}

WineBridgeNtStatus wine_bridge_server_call(WineBridgeConnection *connection,
                                            const ServerRequest *request, ServerReply *reply)
{
    if (!valid_call(connection, request, reply))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    ServerBus *bus = runtime_server_bus(connection->runtime);
    ServerHandler handler;
    RuntimeStatus status = server_bus_lookup_handler(bus, request->opcode, &handler);
    if (status != RUNTIME_STATUS_OK)
        return WINE_BRIDGE_STATUS_INVALID_SYSTEM_SERVICE;
    status = server_bus_dispatch(bus, connection->runtime, connection->process, request, reply);
    return wine_bridge_runtime_to_ntstatus(status);
}

typedef union DirectRequest {
    SynchronizationSelectRequest select;
    SynchronizationEventRequest event;
    SynchronizationObjectRequest object;
    SynchronizationMutexRequest mutex;
    SynchronizationSemaphoreRequest semaphore;
    WineBridgeHandleFdRequest handle_fd;
} DirectRequest;

typedef union DirectReply {
    SynchronizationWaitResult wait;
    SynchronizationEventState event;
    SynchronizationMutexState mutex;
    SynchronizationSemaphoreState semaphore;
    WineBridgeHandleFdReply handle_fd;
    bool previous_state;
    uint32_t previous_count;
} DirectReply;

typedef struct DirectSizes {
    size_t request;
    size_t reply;
} DirectSizes;

static const DirectSizes direct_sizes[] = {
    [SYNCHRONIZATION_SELECT] = {sizeof(SynchronizationSelectRequest), sizeof(SynchronizationWaitResult)},
    [SYNCHRONIZATION_EVENT_OP] = {sizeof(SynchronizationEventRequest), sizeof(bool)},
    [SYNCHRONIZATION_QUERY_EVENT] = {sizeof(SynchronizationObjectRequest), sizeof(SynchronizationEventState)},
    [SYNCHRONIZATION_RELEASE_MUTEX] = {sizeof(SynchronizationMutexRequest), sizeof(uint32_t)},
    [SYNCHRONIZATION_QUERY_MUTEX] = {sizeof(SynchronizationMutexRequest), sizeof(SynchronizationMutexState)},
    [SYNCHRONIZATION_RELEASE_SEMAPHORE] = {sizeof(SynchronizationSemaphoreRequest), sizeof(uint32_t)},
    [SYNCHRONIZATION_QUERY_SEMAPHORE] = {sizeof(SynchronizationObjectRequest), sizeof(SynchronizationSemaphoreState)},
    [WINE_BRIDGE_REQUEST_GET_HANDLE_FD] = {sizeof(WineBridgeHandleFdRequest), sizeof(WineBridgeHandleFdReply)}
};

static RuntimeStatus direct_handle_fd(WineBridgeConnection *connection, const WineBridgeHandleFdRequest *request,
                                       WineBridgeHandleFdReply *reply)
{
    if (!connection->resolve_fd)
        return RUNTIME_STATUS_BUSY;
    if (!request->handle)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (*descriptor_slot(connection, request->handle))
        return RUNTIME_STATUS_ALREADY_EXISTS;
    int descriptor = -1;
    RuntimeStatus status = connection->resolve_fd(connection->resolver_context, connection->process,
                                                 request, reply, &descriptor);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (descriptor < 0)
        return RUNTIME_STATUS_INTERNAL_ERROR;
    status = wine_bridge_queue_fd(connection, request->handle, descriptor);
    if (status != RUNTIME_STATUS_OK && close(descriptor) != 0)
        return RUNTIME_STATUS_IO_ERROR;
    return status;
}

static RuntimeStatus call_direct(WineBridgeConnection *connection, uint32_t opcode,
                                 const DirectRequest *request, DirectReply *reply)
{
    if (opcode == WINE_BRIDGE_REQUEST_GET_HANDLE_FD)
        return direct_handle_fd(connection, &request->handle_fd, &reply->handle_fd);
    const SynchronizationDirectOps *operations = synchronization_get_direct_ops(connection->runtime);
    if (!operations)
        return RUNTIME_STATUS_BUSY;
    switch (opcode) {
    case SYNCHRONIZATION_SELECT:
        return operations->select(&request->select, &reply->wait);
    case SYNCHRONIZATION_EVENT_OP:
        return operations->event_op(&request->event, &reply->previous_state);
    case SYNCHRONIZATION_QUERY_EVENT:
        return operations->query_event(request->object.object, &reply->event);
    case SYNCHRONIZATION_RELEASE_MUTEX:
        return operations->release_mutex(&request->mutex, &reply->previous_count);
    case SYNCHRONIZATION_QUERY_MUTEX:
        return operations->query_mutex(&request->mutex, &reply->mutex);
    case SYNCHRONIZATION_RELEASE_SEMAPHORE:
        return operations->release_semaphore(&request->semaphore, &reply->previous_count);
    case SYNCHRONIZATION_QUERY_SEMAPHORE:
        return operations->query_semaphore(request->object.object, &reply->semaphore);
    default:
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
}

WineBridgeNtStatus wine_bridge_sync_call(WineBridgeConnection *connection,
                                          const ServerRequest *request, ServerReply *reply)
{
    if (!valid_call(connection, request, reply))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    uint32_t opcode = request->opcode;
    if (opcode >= sizeof(direct_sizes) / sizeof(direct_sizes[0]) || !direct_sizes[opcode].request)
        return wine_bridge_server_call(connection, request, reply);
    const DirectSizes *sizes = &direct_sizes[opcode];
    if (request->size != sizes->request || reply->capacity < sizes->reply)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    DirectRequest input;
    DirectReply output;
    memset(&output, 0, sizeof(output));
    memcpy(&input, request->data, sizes->request);
    RuntimeStatus status = call_direct(connection, opcode, &input, &output);
    if (status == RUNTIME_STATUS_BUSY)
        return wine_bridge_server_call(connection, request, reply);
    if (status == RUNTIME_STATUS_OK) {
        memcpy(reply->data, &output, sizes->reply);
        reply->size = sizes->reply;
    }
    return wine_bridge_runtime_to_ntstatus(status);
}

static bool valid_segments(const WineBridgeBytes *segments, size_t count, size_t total)
{
    if (count > WINE_BRIDGE_MAX_REQUEST_SEGMENTS || (count && !segments))
        return false;
    for (size_t index = 0; index < count; ++index) {
        if (segments[index].size > total || (segments[index].size && !segments[index].data))
            return false;
        total -= segments[index].size;
    }
    return !total;
}

RuntimeStatus wine_bridge_protocol_call(WineBridgeConnection *connection, const WineBridgeProtocolCodec *codec,
                                         const WineBridgeRequestHeader *header, WineBridgeBytes fixed,
                                         const WineBridgeBytes *segments, size_t segment_count,
                                         const WineBridgeProtocolReply *reply, WineBridgeReplyHeader *out_header)
{
    if (!out_header)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_header = (WineBridgeReplyHeader){.status = WINE_BRIDGE_STATUS_INVALID_PARAMETER};
    if (!connection || !codec || !codec->dispatch || !header || !reply || (fixed.size && !fixed.data) ||
        (reply->fixed_capacity && !reply->fixed) || header->reply_size > reply->capacity ||
        (header->reply_size && !reply->data) ||
        !valid_segments(segments, segment_count, header->request_size))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WineBridgeProtocolReply output = *reply;
    output.capacity = header->reply_size;
    output.size = 0;
    WineBridgeNtStatus status = codec->dispatch(connection, header, fixed, segments, segment_count,
                                               &output, codec->context);
    if (output.size > header->reply_size)
        return RUNTIME_STATUS_INTERNAL_ERROR;
    *out_header = (WineBridgeReplyHeader){.status = status, .reply_size = (uint32_t)output.size};
    return RUNTIME_STATUS_OK;
}
