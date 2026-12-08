#include "named_pipes.h"
#include "registry.h"

#include "protocol_objects_internal.h"

#define WIRE_STATUS_NOT_SAME_OBJECT UINT32_C(0xc00001ac)

WineBridgeNtStatus wire_object_close_wire_handle(WireFrame *frame, uint32_t cookie)
{
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_ANY, &handle);
    if (status != RUNTIME_STATUS_OK)
        return WINE_BRIDGE_STATUS_INVALID_HANDLE;
    status = wire_remove(frame, cookie, handle.kind, &handle);
    if (status != RUNTIME_STATUS_OK)
        return status == RUNTIME_STATUS_PERMISSION_DENIED ? WIRE_STATUS_HANDLE_NOT_CLOSABLE : wire_status(status);
    if (cookie == frame->connection->completion_wait_cookie)
        frame->connection->completion_wait_cookie = 0;
    switch (handle.kind) {
    case WIRE_HANDLE_PROCESS:
    case WIRE_HANDLE_THREAD:
    case WIRE_HANDLE_WAITABLE:
    case WIRE_HANDLE_RESERVE:
        return wire_status(processes_handle_close(frame->connection->runtime, wire_pid(frame), handle.native));
    case WIRE_HANDLE_FILE:
    case WIRE_HANDLE_AFD:
    case WIRE_HANDLE_NSI: {
        const FileSystemRequest input = {.handle = handle.native};
        FileSystemReply reply;
        return file_system_execute(frame->connection->runtime, frame->connection->process,
                                   FILE_SYSTEM_OP_CLOSE, &input, &reply);
    }
    case WIRE_HANDLE_PIPE:
        return wire_status(named_pipes_close(frame->connection->runtime, frame->connection->process, handle.native));
    case WIRE_HANDLE_PORT:
        return wire_status(async_io_close_port(frame->connection->runtime, frame->connection->process, handle.native));
    default:
        return WINE_BRIDGE_STATUS_SUCCESS;
    }
}

WineBridgeNtStatus wire_object_duplicate_wire_handle(WireFrame *frame)
{
    const WireDuplicateHandleRequest *input = &frame->input.duplicate_handle;
    WireHandle source_process, destination_process;
    RuntimeStatus status = wire_lookup(frame, input->source_process, WIRE_HANDLE_PROCESS, &source_process);
    if (status == RUNTIME_STATUS_OK)
        status = wire_lookup(frame, input->destination_process, WIRE_HANDLE_PROCESS, &destination_process);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    const uint32_t process_id = wire_pid(frame);
    if ((input->source_process != WIRE_CURRENT_PROCESS && source_process.identity != process_id) ||
        (input->destination_process != WIRE_CURRENT_PROCESS && destination_process.identity != process_id))
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;

    WireHandleKind kind = WIRE_HANDLE_ANY;
    if (input->source_handle == WIRE_CURRENT_PROCESS)
        kind = WIRE_HANDLE_PROCESS;
    else if (input->source_handle == WIRE_CURRENT_THREAD)
        kind = WIRE_HANDLE_THREAD;
    WireHandle source;
    status = wire_lookup(frame, input->source_handle, kind, &source);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if ((input->options & GUEST_DUPLICATE_CLOSE_SOURCE) && (source.flags & WIRE_HANDLE_PROTECT_FROM_CLOSE))
        return WIRE_STATUS_HANDLE_NOT_CLOSABLE;

    if (source.kind != WIRE_HANDLE_PROCESS && source.kind != WIRE_HANDLE_THREAD &&
        source.kind != WIRE_HANDLE_WAITABLE && source.kind != WIRE_HANDLE_RESERVE) {
        if (input->options & ~(GUEST_DUPLICATE_SAME_ACCESS | GUEST_DUPLICATE_CLOSE_SOURCE))
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        const ServerHandle processes[] = {source_process.native, destination_process.native};
        for (size_t index = 0; index < sizeof(processes) / sizeof(*processes); ++index) {
            if (processes[index] == GUEST_CURRENT_PROCESS_HANDLE)
                continue;
            ServerObject *object;
            status = processes_handle_lookup(frame->connection->runtime, process_id, processes[index],
                                             GUEST_PROCESS_DUPLICATE_ACCESS, &object);
            if (status != RUNTIME_STATUS_OK)
                return wire_status(status);
            server_object_release(object);
        }
        return wire_duplicate_object_slot(frame, input, &frame->output.duplicate_handle.handle);
    }

    RuntimeContext *runtime = frame->connection->runtime;
    const GuestHandleDuplicate request = {
        .source_process = source_process.native, .destination_process = destination_process.native,
        .source_handle = source.native, .calling_thread_id = frame->connection->thread_id, .access = input->access,
        .options = input->options, .inheritable = (input->attributes & WIRE_OBJ_INHERIT) != 0
    };
    ServerHandle native;
    status = processes_handle_duplicate(runtime, process_id, &request, &native);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if ((input->options & GUEST_DUPLICATE_CLOSE_SOURCE) && kind == WIRE_HANDLE_ANY) {
        WireHandle closed;
        status = wire_remove(frame, input->source_handle, source.kind, &closed);
    }
    if (status == RUNTIME_STATUS_OK) {
        uint32_t identity = source.identity;
        if (input->source_handle == WIRE_CURRENT_PROCESS)
            identity = process_id;
        else if (input->source_handle == WIRE_CURRENT_THREAD)
            identity = frame->connection->thread_id;
        return wire_object_publish_process_handle(frame, source.kind, native, identity, input->attributes,
                                      &frame->output.duplicate_handle.handle);
    }
    RuntimeStatus cleanup = processes_handle_close(runtime, process_id, native);
    return wire_status(cleanup == RUNTIME_STATUS_OK ? status : cleanup);
}

static RuntimeStatus lookup_comparable_handle(WireFrame *frame, uint32_t cookie, WireHandle *out)
{
    WireHandleKind kind = WIRE_HANDLE_ANY;
    if (cookie == WIRE_CURRENT_PROCESS)
        kind = WIRE_HANDLE_PROCESS;
    else if (cookie == WIRE_CURRENT_THREAD)
        kind = WIRE_HANDLE_THREAD;
    RuntimeStatus status = wire_lookup(frame, cookie, kind, out);
    if (status == RUNTIME_STATUS_OK && kind != WIRE_HANDLE_ANY)
        out->identity = kind == WIRE_HANDLE_PROCESS ? wire_pid(frame) : frame->connection->thread_id;
    return status;
}

WineBridgeNtStatus wire_object_compare_wire_objects(WireFrame *frame)
{
    const WireCompareObjectsRequest *input = &frame->input.compare_objects;
    WireHandle first, second;
    RuntimeStatus status = lookup_comparable_handle(frame, input->first, &first);
    if (status == RUNTIME_STATUS_OK)
        status = lookup_comparable_handle(frame, input->second, &second);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (first.kind != second.kind)
        return WIRE_STATUS_NOT_SAME_OBJECT;
    if (input->first == input->second)
        return WINE_BRIDGE_STATUS_SUCCESS;
    if (first.kind == WIRE_HANDLE_PROCESS || first.kind == WIRE_HANDLE_THREAD)
        return first.identity == second.identity ? WINE_BRIDGE_STATUS_SUCCESS : WIRE_STATUS_NOT_SAME_OBJECT;
    if (first.kind == WIRE_HANDLE_PORT) {
        bool same;
        status = async_io_same_completion(frame->connection->runtime, frame->connection->process,
                                          first.native, second.native, &same);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
        return same ? WINE_BRIDGE_STATUS_SUCCESS : WIRE_STATUS_NOT_SAME_OBJECT;
    }
    if (first.kind != WIRE_HANDLE_WAITABLE && first.kind != WIRE_HANDLE_RESERVE) {
        bool same = first.kind == WIRE_HANDLE_MAPPING ? first.mapping == second.mapping :
            first.kind == WIRE_HANDLE_OBJECT_DIRECTORY ? first.object_directory == second.object_directory :
            first.native == second.native;
        return same ? WINE_BRIDGE_STATUS_SUCCESS : WIRE_STATUS_NOT_SAME_OBJECT;
    }

    RuntimeContext *runtime = frame->connection->runtime;
    uint32_t pid = wire_pid(frame);
    ServerObject *first_object = NULL, *second_object = NULL;
    status = processes_handle_lookup(runtime, pid, first.native, 0, &first_object);
    if (status == RUNTIME_STATUS_OK)
        status = processes_handle_lookup(runtime, pid, second.native, 0, &second_object);
    bool same = first_object == second_object;
    server_object_release(second_object);
    server_object_release(first_object);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    return same ? WINE_BRIDGE_STATUS_SUCCESS : WIRE_STATUS_NOT_SAME_OBJECT;
}

WineBridgeNtStatus wire_object_set_permanence(WireFrame *frame)
{
    (void)frame;
    return WINE_BRIDGE_STATUS_SUCCESS;
}

WineBridgeNtStatus wire_object_object_directory(WireFrame *frame)
{
    uint32_t *handle = &frame->directory_output.handle;
    if (frame->header->opcode == WIRE_OPEN_DIRECTORY) {
        const WireOpenDirectoryRequest *request = &frame->open_directory;
        return wire_object_directory(frame, false, request->rootdir, request->access, request->attributes,
                                     frame->data, handle);
    }
    WireAttributes attributes;
    RuntimeStatus status = wire_attributes(frame->data, &attributes);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (attributes.remaining.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    return wire_object_directory(frame, true, attributes.value.rootdir, frame->create_directory.access,
                                 attributes.value.attributes, attributes.name, handle);
}
