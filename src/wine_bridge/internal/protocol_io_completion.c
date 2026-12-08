#include <stdlib.h>

#include "protocol_io_internal.h"

static WineBridgeNtStatus named_completion(WireFrame *frame, uint32_t root, uint32_t flags, uint32_t access,
                                           WineBridgeBytes name, bool create)
{
    uint16_t *qualified;
    size_t units;
    WineBridgeNtStatus answer = wire_scoped_name(frame, root, flags, name, &qualified, &units);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    char *utf8;
    RuntimeStatus status = wire_utf8((WineBridgeBytes){qualified, units * sizeof(*qualified)}, &utf8);
    free(qualified);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WireHandle port = {.kind = WIRE_HANDLE_PORT, .access = access, .flags = wire_flags_from_attributes(flags)};
    bool created;
    status = async_io_named_completion(frame->connection->runtime, frame->connection->process, utf8,
        (flags & WIRE_OBJ_CASE_INSENSITIVE) != 0, create, (flags & WIRE_OBJ_OPENIF) != 0, &port.native, &created);
    free(utf8);
    if (status != RUNTIME_STATUS_OK)
        return status == RUNTIME_STATUS_NOT_FOUND ? WIRE_STATUS_OBJECT_NAME_NOT_FOUND : wire_status(status);
    answer = wire_io_publish_io_handle(frame, port, &frame->directory_output.handle);
    return answer == WINE_BRIDGE_STATUS_SUCCESS && create && !created ? WIRE_STATUS_OBJECT_NAME_EXISTS : answer;
}

WineBridgeNtStatus wire_io_open_completion(WireFrame *frame)
{
    const WireOpenDirectoryRequest *input = &frame->open_directory;
    return named_completion(frame, input->rootdir, input->attributes, input->access, frame->data, false);
}

WineBridgeNtStatus wire_io_create_completion(WireFrame *frame)
{
    WireAttributes attributes;
    RuntimeStatus status = wire_attributes(frame->data, &attributes);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (attributes.remaining.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    if (attributes.name.size || attributes.value.rootdir)
        return named_completion(frame, attributes.value.rootdir, attributes.value.attributes,
                                frame->input.create_completion.access, attributes.name, true);
    ServerHandle native;
    WineBridgeNtStatus answer = wire_call(frame, false, ASYNC_OPCODE_CREATE_COMPLETION, NULL, 0,
                                          &native, sizeof(native), NULL);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    WireHandle port = {.native = native, .kind = WIRE_HANDLE_PORT, .access = frame->input.create_completion.access,
                       .flags = wire_flags_from_attributes(attributes.value.attributes)};
    return wire_io_publish_io_handle(frame, port, &frame->output.create_completion.handle);
}

static RuntimeStatus close_completion_wait(WireFrame *frame)
{
    uint32_t cookie = frame->connection->completion_wait_cookie;
    if (!cookie)
        return RUNTIME_STATUS_OK;
    frame->connection->completion_wait_cookie = 0;
    WireHandle handle;
    RuntimeStatus status = wire_remove(frame, cookie, WIRE_HANDLE_WAITABLE, &handle);
    if (status == RUNTIME_STATUS_NOT_FOUND)
        return RUNTIME_STATUS_OK;
    return status == RUNTIME_STATUS_OK ?
        processes_handle_close(frame->connection->runtime, wire_pid(frame), handle.native) : status;
}

RuntimeStatus wine_bridge_protocol_disconnect(WineBridgeConnection *connection)
{
    WireFrame frame = {.connection = connection};
    RuntimeStatus status = close_completion_wait(&frame);
    if (!connection->async_apc_operation.id)
        return status;
    AsyncQueue *queue = async_io_runtime_queue(connection->runtime);
    RuntimeStatus cancelled = async_queue_set_result(queue, wire_pid(&frame), connection->async_apc_operation.id,
                                                     (AsyncResult){ASYNC_STATUS_CANCELLED, 0}, true);
    if (cancelled == RUNTIME_STATUS_NOT_FOUND)
        cancelled = RUNTIME_STATUS_OK;
    return status == RUNTIME_STATUS_OK ? cancelled : status;
}

static bool matching_completion_wait(WireFrame *frame, ServerObject *waitable)
{
    WineBridgeConnection *connection = frame->connection;
    WireHandle handle;
    if (wire_lookup(frame, connection->completion_wait_cookie, WIRE_HANDLE_WAITABLE, &handle) != RUNTIME_STATUS_OK)
        return false;
    ServerObject *cached;
    if (processes_handle_lookup(connection->runtime, wire_pid(frame), handle.native, WIRE_SYNCHRONIZE, &cached) !=
        RUNTIME_STATUS_OK)
        return false;
    bool matches = waitable == cached;
    server_object_release(cached);
    return matches;
}

static RuntimeStatus publish_completion_wait(WireFrame *frame, ServerObject *waitable)
{
    if (matching_completion_wait(frame, waitable))
        return RUNTIME_STATUS_OK;
    RuntimeStatus status = close_completion_wait(frame);
    if (status != RUNTIME_STATUS_OK)
        return status;
    RuntimeContext *runtime = frame->connection->runtime;
    ServerHandle native;
    status = processes_handle_allocate(runtime, wire_pid(frame), waitable, WIRE_SYNCHRONIZE, false, &native);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WireHandle handle = {.native = native, .kind = WIRE_HANDLE_WAITABLE, .access = WIRE_SYNCHRONIZE};
    status = wire_publish(frame, handle, false, &frame->connection->completion_wait_cookie);
    if (status != RUNTIME_STATUS_OK) {
        RuntimeStatus cleanup = processes_handle_close(runtime, wire_pid(frame), native);
        if (cleanup != RUNTIME_STATUS_OK)
            return cleanup;
    }
    return status;
}

static WineBridgeNtStatus completion_wait_handle(WireFrame *frame, ServerHandle port)
{
    WineBridgeConnection *connection = frame->connection;
    if (!connection->session.wait_completion)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    ServerObject *waitable;
    RuntimeStatus status = connection->session.wait_completion(connection->session_context, connection->process,
                                                               connection->thread_id, port, &waitable);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    status = publish_completion_wait(frame, waitable);
    server_object_release(waitable);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    frame->output.remove_completion.wait_handle = connection->completion_wait_cookie;
    return WIRE_STATUS_PENDING;
}

WineBridgeNtStatus wire_io_get_thread_completion(WireFrame *frame)
{
    WineBridgeConnection *connection = frame->connection;
    if (!connection->session.take_completion)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    IoCompletionPacket packet;
    RuntimeStatus status = connection->session.take_completion(connection->session_context, connection->process,
                                                               connection->thread_id, &packet);
    if (status == RUNTIME_STATUS_OK) {
        frame->output.get_thread_completion.ckey = packet.key;
        frame->output.get_thread_completion.cvalue = packet.value;
        frame->output.get_thread_completion.information = packet.result.information;
        frame->output.get_thread_completion.status = packet.result.status;
    }
    return wire_status(status);
}

WineBridgeNtStatus wire_io_completion_packet(WireFrame *frame, uint32_t cookie)
{
    WireHandle port;
    RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_PORT, &port);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    switch (frame->header->opcode) {
    case WIRE_ADD_COMPLETION: {
        const WireAddCompletionRequest *input = &frame->input.add_completion;
        if (input->reserve_handle) {
            WireHandle reserve;
            status = wire_lookup(frame, input->reserve_handle, WIRE_HANDLE_RESERVE, &reserve);
            if (status != RUNTIME_STATUS_OK)
                return wire_status(status);
        }
        IoCompletionPostRequest request = {.port = port.native, .packet = {
            .key = input->ckey, .value = input->cvalue, .result = {input->status, input->information}
        }};
        return wire_call(frame, false, ASYNC_OPCODE_ADD_COMPLETION, &request, sizeof(request), NULL, 0, NULL);
    }
    case WIRE_REMOVE_COMPLETION: {
        IoCompletionRemoveRequest request = {.port = port.native};
        IoCompletionRemoveReply reply;
        WineBridgeNtStatus answer = wire_call(frame, false, ASYNC_OPCODE_REMOVE_COMPLETION, &request, sizeof(request),
                                              &reply, sizeof(reply), NULL);
        if (answer != WINE_BRIDGE_STATUS_SUCCESS)
            return answer;
        if (reply.wait == IO_COMPLETION_TIMED_OUT)
            return completion_wait_handle(frame, port.native);
        if (reply.wait != IO_COMPLETION_PACKET)
            return ASYNC_STATUS_HANDLES_CLOSED;
        frame->output.remove_completion.ckey = reply.packet.key;
        frame->output.remove_completion.cvalue = reply.packet.value;
        frame->output.remove_completion.information = reply.packet.result.information;
        frame->output.remove_completion.status = reply.packet.result.status;
        return answer;
    }
    default: {
        size_t depth;
        WineBridgeNtStatus answer = wire_call(frame, false, ASYNC_OPCODE_QUERY_COMPLETION, &port.native,
                                              sizeof(port.native), &depth, sizeof(depth), NULL);
        if (answer == WINE_BRIDGE_STATUS_SUCCESS) {
            if (depth > UINT32_MAX)
                return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
            frame->output.query_completion.depth = (uint32_t)depth;
        }
        return answer;
    }
    }
}

WineBridgeNtStatus wire_io_completion_endpoint(WireFrame *frame, uint32_t opcode, uint32_t cookie)
{
    AsyncRegistration registration;
    RuntimeStatus status = wire_registration(frame, (WireAsyncData){.handle = cookie}, WIRE_HANDLE_ANY, &registration);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (opcode == WIRE_SET_COMPLETION_INFO) {
        WireHandle port;
        status = wire_lookup(frame, frame->input.set_completion_info.chandle, WIRE_HANDLE_PORT, &port);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
        const IoCompletionAssociateRequest request = {
            .port = port.native, .handle = registration.handle, .key = frame->input.set_completion_info.ckey
        };
        return wire_call(frame, false, ASYNC_OPCODE_SET_COMPLETION_INFO, &request, sizeof(request), NULL, 0, NULL);
    }
    if (opcode == WIRE_ADD_FD_COMPLETION) {
        const WireAddFdCompletionRequest *input = &frame->input.add_fd_completion;
        const IoCompletionFilePostRequest request = {
            .handle = registration.handle, .value = input->cvalue, .result = {input->status, input->information},
            .was_pending = input->async != 0
        };
        return wire_call(frame, false, ASYNC_OPCODE_ADD_FD_COMPLETION, &request, sizeof(request), NULL, 0, NULL);
    }
    const IoCompletionModeRequest request = {.handle = registration.handle,
                                              .flags = frame->input.set_fd_completion_mode.flags};
    return wire_call(frame, false, ASYNC_OPCODE_SET_FD_COMPLETION_MODE, &request, sizeof(request), NULL, 0, NULL);
}
