#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "synchronization.h"
#include "wine_bridge_internal.h"

_Static_assert(sizeof(WineBridgeRequestHeader) == 12, "Wine protocol-963 request header size");
_Static_assert(sizeof(WineBridgeReplyHeader) == 8, "Wine protocol-963 reply header size");

static _Thread_local WineBridgeConnection *current_connection;

WineBridgeConnection *wine_bridge_current_connection(void)
{
    WineBridgeConnection *connection = current_connection;
    return connection && !atomic_load_explicit(&connection->exited, memory_order_acquire) ? connection : NULL;
}

RuntimeStatus wine_bridge_bind_current_connection(WineBridgeConnection *connection)
{
    if (connection && (connection->runtime != wine_bridge_active_runtime() ||
                       atomic_load_explicit(&connection->exited, memory_order_acquire)))
        return RUNTIME_STATUS_NOT_FOUND;
    current_connection = connection;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wine_bridge_set_bootstrap_descriptor(WineBridgeConnection *connection, int descriptor)
{
    if (!connection || descriptor < 0)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (connection->bootstrap_descriptor >= 0)
        return RUNTIME_STATUS_ALREADY_EXISTS;
    connection->bootstrap_descriptor = descriptor;
    return RUNTIME_STATUS_OK;
}

int wine_bridge_take_bootstrap_descriptor(WineBridgeConnection *connection)
{
    if (!connection)
        return -1;
    int descriptor = connection->bootstrap_descriptor;
    connection->bootstrap_descriptor = -1;
    return descriptor;
}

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

static RuntimeStatus validate_client_thread(RuntimeContext *runtime, GuestProcess *process, uint32_t thread_id)
{
    if (!thread_id)
        return RUNTIME_STATUS_OK;
    uint32_t owner = processes_guest_process_id(process);
    ServerHandle handle;
    RuntimeStatus status = processes_guest_thread_open(runtime, owner, thread_id, GUEST_THREAD_QUERY_LIMITED_ACCESS,
                                                       &handle);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GuestThreadRecord thread;
    status = processes_guest_thread_query(runtime, owner, handle, &thread);
    RuntimeStatus closed = processes_handle_close(runtime, owner, handle);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (closed != RUNTIME_STATUS_OK)
        return closed;
    return thread.client_id.process_id == owner && !thread.exited ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_FOUND;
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
    atomic_init(&connection->exited, false);
    RuntimeStatus status = processes_guest_process_reference(runtime, caller_id, handle, &connection->process,
                                                             &connection->process_reference);
    if (status != RUNTIME_STATUS_OK) {
        free(connection);
        return status;
    }
    status = validate_client_thread(runtime, connection->process, thread_id);
    if (status != RUNTIME_STATUS_OK) {
        server_object_release(connection->process_reference);
        free(connection);
        return status;
    }
    connection->runtime = runtime;
    connection->thread_id = thread_id;
    connection->bootstrap_descriptor = -1;
    if (thread_id) {
        status = processes_guest_thread_synchronization(runtime, thread_id, &connection->synchronization_thread);
        if (status != RUNTIME_STATUS_OK) {
            server_object_release(connection->process_reference);
            free(connection);
            return status;
        }
    }
    wine_bridge_fd_connect(connection);
    GuestProcessRecord process;
    status = processes_guest_process_query(runtime, caller_id, handle, &process);
    if (status != RUNTIME_STATUS_OK || process.phase >= GUEST_PROCESS_EXITING) {
        RuntimeStatus cleanup = wine_bridge_disconnect(connection);
        if (cleanup != RUNTIME_STATUS_OK)
            return cleanup;
        return status == RUNTIME_STATUS_OK ? RUNTIME_STATUS_NOT_FOUND : status;
    }
    connection->root_guest = !process.parent_process_id;
    wine_bridge_bind_session(connection);
    *out_connection = connection;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wine_bridge_disconnect(WineBridgeConnection *connection)
{
    if (!connection)
        return RUNTIME_STATUS_OK;
    if (current_connection == connection)
        current_connection = NULL;
    RuntimeStatus status = wine_bridge_fd_disconnect(connection);
    RuntimeStatus protocol_status = wine_bridge_protocol_disconnect(connection);
    wine_bridge_release_completion(connection);
    int bootstrap = wine_bridge_take_bootstrap_descriptor(connection);
    if (bootstrap >= 0 && close(bootstrap) && status == RUNTIME_STATUS_OK)
        status = RUNTIME_STATUS_IO_ERROR;
    server_object_release(connection->process_reference);
    free(connection);
    return status == RUNTIME_STATUS_OK ? protocol_status : status;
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

RuntimeStatus wine_bridge_set_session_ops(WineBridgeConnection *connection, const WineBridgeSessionOps *operations,
                                          void *context)
{
    if (!connection || (operations && (operations->wait_completion == NULL) != (operations->take_completion == NULL)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (connection->completion_wait_cookie)
        return RUNTIME_STATUS_BUSY;
    wine_bridge_release_completion(connection);
    connection->session = operations ? *operations : (WineBridgeSessionOps){0};
    connection->session_context = context;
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
    if (atomic_load_explicit(&connection->exited, memory_order_acquire))
        return WINE_BRIDGE_STATUS_INVALID_HANDLE;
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

static RuntimeStatus call_direct(WineBridgeConnection *connection, uint32_t opcode,
                                 const DirectRequest *request, DirectReply *reply)
{
    if (opcode == WINE_BRIDGE_REQUEST_GET_HANDLE_FD)
        return wine_bridge_resolve_descriptor(connection, request->handle_fd.handle,
                                              &request->handle_fd, &reply->handle_fd);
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
    if (atomic_load_explicit(&connection->exited, memory_order_acquire))
        return WINE_BRIDGE_STATUS_INVALID_HANDLE;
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
    if (!codec)
        codec = &wine_bridge_protocol_963;
    if (!connection || !codec->dispatch || !header || !reply || (fixed.size && !fixed.data) ||
        (reply->fixed_capacity && !reply->fixed) || header->reply_size > reply->capacity ||
        (header->reply_size && !reply->data) ||
        !valid_segments(segments, segment_count, header->request_size))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (atomic_load_explicit(&connection->exited, memory_order_acquire)) {
        out_header->status = WINE_BRIDGE_STATUS_INVALID_HANDLE;
        return RUNTIME_STATUS_OK;
    }
    WineBridgeProtocolReply output = *reply;
    output.capacity = header->reply_size;
    output.size = 0;
    WineBridgeNtStatus status = codec->dispatch(connection, header, fixed, segments, segment_count,
                                               &output, codec->context);
    if (connection->completion_reservation && !connection->completion_wait_cookie)
        wine_bridge_release_completion(connection);
    if (output.size > header->reply_size)
        return RUNTIME_STATUS_INTERNAL_ERROR;
    *out_header = (WineBridgeReplyHeader){.status = status, .reply_size = (uint32_t)output.size};
    return RUNTIME_STATUS_OK;
}
