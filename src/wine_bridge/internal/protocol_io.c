#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hid_devices.h"
#include "named_pipes.h"

#include "protocol_io_internal.h"

WineBridgeNtStatus wire_io_publish_io_handle(WireFrame *frame, WireHandle handle, uint32_t *out_handle)
{
    RuntimeStatus status = wire_publish(frame, handle, false, out_handle);
    if (status == RUNTIME_STATUS_OK)
        return WINE_BRIDGE_STATUS_SUCCESS;
    RuntimeContext *runtime = frame->connection->runtime;
    GuestProcess *process = frame->connection->process;
    if (handle.kind == WIRE_HANDLE_PIPE) {
        RuntimeStatus cleanup = named_pipes_close(runtime, process, handle.native);
        if (cleanup != RUNTIME_STATUS_OK)
            return wire_status(cleanup);
    } else if (handle.kind == WIRE_HANDLE_PORT) {
        RuntimeStatus cleanup = async_io_close_port(runtime, process, handle.native);
        if (cleanup != RUNTIME_STATUS_OK)
            return wire_status(cleanup);
    } else {
        const FileSystemRequest closing = {.handle = handle.native};
        FileSystemReply reply;
        FileSystemStatus cleanup = file_system_execute(runtime, process, FILE_SYSTEM_OP_CLOSE, &closing, &reply);
        if (cleanup != FILE_SYSTEM_SUCCESS)
            return cleanup;
    }
    return wire_status(status);
}

WineBridgeNtStatus wire_io_lookup_io_root(WireFrame *frame, uint32_t cookie, WireHandle *out_root)
{
    RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_ANY, out_root);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    return out_root->kind == WIRE_HANDLE_FILE || out_root->kind == WIRE_HANDLE_OBJECT_DIRECTORY ?
        WINE_BRIDGE_STATUS_SUCCESS : WIRE_STATUS_OBJECT_TYPE_MISMATCH;
}

static WineBridgeNtStatus open_file_object(WireFrame *frame)
{
    const WireOpenFileObjectRequest *input = &frame->input.open_file_object;
    WineBridgeBytes name = frame->data;
    WireHandle root = {0};
    uint16_t *qualified = NULL;
    if (input->rootdir) {
        WineBridgeNtStatus status = wire_io_lookup_io_root(frame, input->rootdir, &root);
        if (status != WINE_BRIDGE_STATUS_SUCCESS)
            return status;
        if (root.kind == WIRE_HANDLE_OBJECT_DIRECTORY) {
            size_t units;
            status = wire_qualify_object_name(frame, input->rootdir, name, &qualified, &units);
            if (status != WINE_BRIDGE_STATUS_SUCCESS)
                return status;
            name = (WineBridgeBytes){qualified, units * sizeof(*qualified)};
        }
    }
    char *path;
    RuntimeStatus status = wire_utf8(name, &path);
    uint32_t *handle = &frame->output.open_file_object.handle;
    WineBridgeNtStatus answer = wire_status(status);
    char resolved[FILE_SYSTEM_PATH_CAPACITY];
    if (answer == WINE_BRIDGE_STATUS_SUCCESS && root.kind == WIRE_HANDLE_FILE)
        answer = wire_io_relative_disk_path(frame, &root, path ? path : "", resolved, sizeof(resolved));
    else if (answer == WINE_BRIDGE_STATUS_SUCCESS && !path)
        answer = WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    if (answer == WINE_BRIDGE_STATUS_SUCCESS) {
        const char *open_path = root.kind == WIRE_HANDLE_FILE ? resolved : path;
        answer = wire_io_path_prefix(open_path, "\\Device\\NamedPipe") || wire_io_path_prefix(open_path, "\\??\\PIPE") ?
            wire_io_open_pipe_client(frame, name, input->access, input->options, input->attributes, handle) :
            wire_io_open_wire_path(frame, open_path, input->access, input->sharing, input->options,
                           FILE_SYSTEM_OPEN_EXISTING, input->attributes, handle);
    }
    free(path);
    free(qualified);
    return answer;
}

static WineBridgeNtStatus get_socket_fd(WireFrame *frame, const WireHandle *handle, uint32_t cookie)
{
    Networking *networking = networking_runtime(frame->connection->runtime);
    NetworkSocketKey key;
    RuntimeStatus status = network_socket_lookup(networking, wire_pid(frame), handle->native, &key);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    int descriptor;
    NetworkError error = {0};
    status = network_socket_export_descriptor(networking, key, &descriptor, &error);
    if (status != RUNTIME_STATUS_OK)
        return error.ntstatus ? error.ntstatus : wire_status(status);
    status = wine_bridge_queue_fd(frame->connection, cookie, descriptor);
    if (status != RUNTIME_STATUS_OK)
        return close(descriptor) ? WINE_BRIDGE_STATUS_IO_DEVICE_ERROR : wire_status(status);
    frame->output.get_handle_fd = (WireGetHandleFdReply){.type = WINE_BRIDGE_FD_SOCKET,
        .access = FILE_SYSTEM_READ_DATA | FILE_SYSTEM_WRITE_DATA | FILE_SYSTEM_APPEND_DATA,
        .options = handle->options};
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static WineBridgeNtStatus get_handle_fd(WireFrame *frame)
{
    uint32_t cookie = frame->input.get_handle_fd.handle;
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_ANY, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (handle.hid)
        return WIRE_STATUS_BAD_DEVICE_TYPE;
    switch (handle.kind) {
    case WIRE_HANDLE_PIPE:
        if (!frame->connection->resolve_fd && !frame->connection->resolve_queued_fd)
            return WIRE_STATUS_BAD_DEVICE_TYPE;
        break;
    case WIRE_HANDLE_AFD:
        return get_socket_fd(frame, &handle, cookie);
    case WIRE_HANDLE_FILE:
    case WIRE_HANDLE_NSI:
        break;
    case WIRE_HANDLE_OBJECT_DIRECTORY:
        return WIRE_STATUS_OBJECT_TYPE_MISMATCH;
    default:
        return WINE_BRIDGE_STATUS_INVALID_HANDLE;
    }
    const WineBridgeHandleFdRequest request = {.handle = handle.native, .access = handle.access};
    WineBridgeHandleFdReply output = {0};
    status = wine_bridge_resolve_descriptor(frame->connection, cookie, &request, &output);
    if (status != RUNTIME_STATUS_OK)
        return status == RUNTIME_STATUS_BUSY ? WINE_BRIDGE_STATUS_NOT_IMPLEMENTED : wire_status(status);
    if (output.type < WINE_BRIDGE_FD_FILE || output.type > WINE_BRIDGE_FD_DEVICE) {
        int descriptor;
        status = wine_bridge_take_fd(frame->connection, cookie, &descriptor);
        if (status == RUNTIME_STATUS_OK && close(descriptor) != 0)
            return WINE_BRIDGE_STATUS_IO_DEVICE_ERROR;
        return status == RUNTIME_STATUS_OK ? WINE_BRIDGE_STATUS_UNSUCCESSFUL : wire_status(status);
    }
    frame->output.get_handle_fd.type = (int32_t)output.type;
    frame->output.get_handle_fd.cacheable = output.cacheable;
    frame->output.get_handle_fd.access = output.access & handle.access;
    frame->output.get_handle_fd.options = output.options;
    return WINE_BRIDGE_STATUS_SUCCESS;
}

WineBridgeNtStatus wire_io_finish_io(WireFrame *frame, const AsyncRegistration *registration, AsyncResult result)
{
    if (result.status == WIRE_STATUS_PENDING)
        return result.status;
    RuntimeStatus status = wire_deliver_iosb(frame, registration, result);
    return status == RUNTIME_STATUS_OK ? result.status : wire_status(status);
}

static WineBridgeNtStatus read_write(WireFrame *frame, bool writing)
{
    const WireAsyncData *input = writing ? &frame->input.write.async : &frame->input.read.async;
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, input->handle, WIRE_HANDLE_ANY, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    AsyncRegistration registration;
    status = wire_registration(frame, *input, handle.kind, &registration);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (writing)
        frame->output.write.options = handle.options;
    else
        frame->output.read.options = handle.options;
    uint64_t position = writing ? frame->input.write.pos : frame->input.read.pos;
    AsyncResult result = wire_io_file_io(frame, &handle, position, writing);
    size_t limit = writing ? frame->data.size : frame->reply->capacity;
    if (result.information > limit)
        return WINE_BRIDGE_STATUS_UNSUCCESSFUL;
    bool synchronous = (handle.options & WIRE_FILE_SYNCHRONOUS_IO) != 0;
    if (writing && handle.kind == WIRE_HANDLE_PIPE && result.information < limit &&
        (result.status == WINE_BRIDGE_STATUS_SUCCESS || result.status == WIRE_STATUS_PENDING)) {
        frame->output.write.size = (uint32_t)result.information;
        return wire_io_continue_pipe_write(frame, registration, (size_t)result.information, synchronous);
    }
    if (result.status == WIRE_STATUS_PENDING && !writing && handle.hid)
        return wire_io_submit_hid_read(frame, &handle, registration, limit, &frame->output.read.wait);
    if (result.status == WIRE_STATUS_PENDING && handle.kind == WIRE_HANDLE_PIPE) {
        registration.direction = writing ? ASYNC_WRITE : ASYNC_READ;
        registration.count = (uint32_t)limit;
        AsyncSubmission submission;
        status = wire_submit_pipe_io(frame, &registration, synchronous, &frame->output.read.wait, &submission);
        return status == RUNTIME_STATUS_OK ? submission.result.status : wire_status(status);
    }
    if (writing)
        frame->output.write.size = (uint32_t)result.information;
    else
        frame->reply->size = (size_t)result.information;
    return wire_io_finish_io(frame, &registration, result);
}

static WineBridgeNtStatus ioctl_request(WireFrame *frame)
{
    const WireIoctlRequest *input = &frame->input.ioctl;
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, input->async.handle, WIRE_HANDLE_ANY, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (handle.kind == WIRE_HANDLE_PIPE)
        return wire_io_pipe_ioctl(frame, handle.options);

    AsyncRegistration registration;
    status = wire_registration(frame, input->async, handle.kind, &registration);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WineBridgeNtStatus answer = WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    if (handle.kind == WIRE_HANDLE_AFD) {
        answer = wire_io_afd_ioctl(frame, &handle);
    } else if (handle.hid && input->code != WINE_HID_IOCTL_ARM_READ) {
        const FileSystemRequest request = {.handle = handle.native, .arguments.control = {
            .code = input->code, .input = frame->data.data, .input_size = frame->data.size,
            .output = frame->reply->data, .output_size = frame->reply->capacity
        }};
        FileSystemReply output = {0};
        answer = file_system_execute(frame->connection->runtime, frame->connection->process, FILE_SYSTEM_OP_CONTROL,
                                     &request, &output);
        if (answer == FILE_SYSTEM_SUCCESS)
            frame->reply->size = (size_t)output.io.information;
    } else if (handle.kind == WIRE_HANDLE_FILE && input->code == FILE_SYSTEM_COMPARE_FILE_IDENTITY) {
        answer = wire_io_compare_file_identity(frame, &handle);
    } else if (handle.kind == WIRE_HANDLE_NSI) {
        switch (input->code) {
        case WIRE_NSI_ENUMERATE: answer = wire_io_nsi_enumerate(frame); break;
        case WIRE_NSI_GET_ALL: answer = wire_io_nsi_get_index(frame, false); break;
        case WIRE_NSI_GET_PARAMETER: answer = wire_io_nsi_get_index(frame, true); break;
        default: break;
        }
    }
    frame->output.ioctl.options = handle.options;
    if (answer == WIRE_STATUS_PENDING && handle.hid && input->code == WINE_HID_IOCTL_READ_REPORT)
        return wire_io_submit_hid_read(frame, &handle, registration, frame->reply->capacity, &frame->output.ioctl.wait);
    return wire_io_finish_io(frame, &registration, (AsyncResult){answer, frame->reply->size});
}

WineBridgeNtStatus wine_wire_io(WireFrame *frame)
{
    uint32_t opcode = frame->header->opcode;
    switch (opcode) {
    case WIRE_CREATE_FILE: return wire_io_create_file(frame);
    case WIRE_OPEN_FILE_OBJECT: return open_file_object(frame);
    case WIRE_CREATE_NAMED_PIPE: return wire_io_create_pipe(frame);
    case WIRE_IOCTL: return ioctl_request(frame);
    case WIRE_WRITE: return read_write(frame, true);
    case WIRE_QUERY_DIRECTORY_FILE: return wire_io_directory_query(frame);
    case WIRE_SET_FD_NAME: return wire_io_set_file_name(frame);
    case WIRE_CREATE_COMPLETION: return wire_io_create_completion(frame);
    default: break;
    }
    if (frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    switch (opcode) {
    case WIRE_GET_HANDLE_UNIX_NAME: return wire_io_get_handle_unix_name(frame);
    case WIRE_GET_HANDLE_FD: return get_handle_fd(frame);
    case WIRE_SET_FD_DISPOSITION: return wire_io_set_file_disposition(frame);
    case WIRE_SET_NAMED_PIPE_INFO: return wire_io_set_pipe_info(frame);
    case WIRE_REGISTER_ASYNC: return wire_io_register_async(frame);
    case WIRE_CANCEL_ASYNC: return wire_io_cancel_async(frame);
    case WIRE_READ: return read_write(frame, false);
    case WIRE_GET_ASYNC_RESULT: return wire_io_get_async_result(frame);
    case WIRE_SEND_SOCKET: return wire_io_socket_io(frame, true);
    case WIRE_RECV_SOCKET: return wire_io_socket_io(frame, false);
    case WIRE_SOCKET_GET_EVENTS: {
        WireHandle handle;
        RuntimeStatus status = wire_lookup(frame, frame->input.socket_get_events.handle, WIRE_HANDLE_AFD, &handle);
        return status == RUNTIME_STATUS_OK ? wire_io_afd_events(frame, &handle, false) : wire_status(status);
    }
    case WIRE_ADD_COMPLETION: return wire_io_completion_packet(frame, frame->input.add_completion.handle);
    case WIRE_REMOVE_COMPLETION: return wire_io_completion_packet(frame, frame->input.remove_completion.handle);
    case WIRE_GET_THREAD_COMPLETION: return wire_io_get_thread_completion(frame);
    case WIRE_QUERY_COMPLETION: return wire_io_completion_packet(frame, frame->input.query_completion.handle);
    case WIRE_SET_COMPLETION_INFO: return wire_io_completion_endpoint(frame, opcode, frame->input.set_completion_info.handle);
    case WIRE_ADD_FD_COMPLETION: return wire_io_completion_endpoint(frame, opcode, frame->input.add_fd_completion.handle);
    case WIRE_SET_FD_COMPLETION_MODE: return wire_io_completion_endpoint(frame, opcode, frame->input.set_fd_completion_mode.handle);
    default: return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    }
}
