#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "hid_devices.h"
#include "named_pipes.h"

#include "protocol_io_internal.h"
#include "protocol_codec_internal.h"

#define WIRE_STATUS_BUFFER_OVERFLOW UINT32_C(0x80000005)

uint32_t wire_io_file_access(uint32_t access)
{
    if (access & (WIRE_GENERIC_READ | WIRE_GENERIC_ALL))
        access |= FILE_SYSTEM_READ_DATA;
    if (access & (WIRE_GENERIC_WRITE | WIRE_GENERIC_ALL))
        access |= FILE_SYSTEM_WRITE_DATA | FILE_SYSTEM_APPEND_DATA;
    if (access & WIRE_GENERIC_ALL)
        access |= FILE_SYSTEM_EXECUTE | FILE_SYSTEM_DELETE_ACCESS;
    return access;
}

bool wire_io_path_prefix(const char *path, const char *prefix)
{
    size_t length = strlen(prefix);
    return !strncasecmp(path, prefix, length) && (!path[length] || path[length] == '\\' || path[length] == '/');
}

WineBridgeNtStatus wire_io_relative_disk_path(WireFrame *frame, const WireHandle *root, const char *name,
                                             char *out_path, size_t capacity)
{
    if (name[0] == '\\' || name[0] == '/' || strchr(name, ':'))
        return WIRE_STATUS_OBJECT_PATH_SYNTAX_BAD;
    RuntimeContext *runtime = frame->connection->runtime;
    GuestProcess *process = frame->connection->process;
    const FileSystemRequest query = {.handle = root->native};
    FileSystemReply reply;
    FileSystemStatus status = file_system_execute(runtime, process, FILE_SYSTEM_OP_QUERY, &query, &reply);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    if (!reply.value.info.directory)
        return FILE_SYSTEM_NOT_A_DIRECTORY;
    char host_path[FILE_SYSTEM_PATH_CAPACITY];
    size_t length;
    status = file_system_copy_host_path(runtime, process, root->native, host_path, sizeof(host_path) - 1, &length);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    host_path[length] = '\0';
    status = file_system_host_to_nt(runtime, host_path, out_path, capacity);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    size_t root_length = strlen(out_path), name_length = strlen(name);
    bool separator = name_length && out_path[root_length - 1] != '\\';
    if (name_length >= capacity - root_length - separator)
        return FILE_SYSTEM_NAME_INVALID;
    if (separator)
        out_path[root_length++] = '\\';
    memcpy(out_path + root_length, name, name_length + 1);
    return WINE_BRIDGE_STATUS_SUCCESS;
}

WineBridgeNtStatus wire_io_open_wire_path(WireFrame *frame, const char *path, uint32_t access, uint32_t sharing,
                                        uint32_t options, FileSystemDisposition disposition, uint32_t attributes,
                                        uint32_t *out_handle)
{
    const char *native_path = path;
    WireHandleKind kind = WIRE_HANDLE_FILE;
    if (wire_io_path_prefix(path, "\\Device\\Afd")) {
        kind = WIRE_HANDLE_AFD;
    } else if (!strcasecmp(path, "\\Device\\Nsi") || !strcasecmp(path, "\\??\\Nsi")) {
        kind = WIRE_HANDLE_NSI;
        native_path = "\\Device\\Nsi";
    }
    FileSystemRequest request = {.arguments.open = {
        .path = native_path, .access = wire_io_file_access(access), .share = sharing, .options = options, .disposition = disposition
    }};
    FileSystemReply reply;
    FileSystemStatus status = file_system_execute(frame->connection->runtime, frame->connection->process,
                                                  FILE_SYSTEM_OP_OPEN, &request, &reply);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    WireHandle handle = {.native = reply.value.handle, .kind = kind, .access = request.arguments.open.access,
                         .options = options, .flags = wire_flags_from_attributes(attributes), .hid = wine_hid_is_path(path)};
    return wire_io_publish_io_handle(frame, handle, out_handle);
}

WineBridgeNtStatus wire_io_create_file(WireFrame *frame)
{
    const WireCreateFileRequest *input = &frame->input.create_file;
    if (input->create < FILE_SYSTEM_SUPERSEDE || input->create > FILE_SYSTEM_OVERWRITE_OR_CREATE)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    WireAttributes attributes;
    RuntimeStatus status = wire_attributes(frame->data, &attributes);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WireHandle root = {0};
    if (attributes.value.rootdir) {
        WineBridgeNtStatus answer = wire_io_lookup_io_root(frame, attributes.value.rootdir, &root);
        if (answer != WINE_BRIDGE_STATUS_SUCCESS)
            return answer;
    }
    uint32_t *handle = &frame->output.create_file.handle;
    char *path;
    if (attributes.remaining.size) {
        if (attributes.remaining.size >= FILE_SYSTEM_PATH_CAPACITY ||
            memchr(attributes.remaining.data, 0, attributes.remaining.size))
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        path = malloc(attributes.remaining.size + 1);
        if (!path)
            return WINE_BRIDGE_STATUS_NO_MEMORY;
        memcpy(path, attributes.remaining.data, attributes.remaining.size);
        path[attributes.remaining.size] = '\0';
    } else {
        uint16_t *qualified = NULL;
        WineBridgeBytes name = attributes.name;
        if (root.kind == WIRE_HANDLE_OBJECT_DIRECTORY) {
            size_t units;
            WineBridgeNtStatus answer = wire_qualify_object_name(frame, attributes.value.rootdir, name,
                                                                &qualified, &units);
            if (answer != WINE_BRIDGE_STATUS_SUCCESS)
                return answer;
            name = (WineBridgeBytes){qualified, units * sizeof(*qualified)};
        }
        status = wire_utf8(name, &path);
        free(qualified);
        if (status != RUNTIME_STATUS_OK || (!path && root.kind != WIRE_HANDLE_FILE))
            return status == RUNTIME_STATUS_OK ? WINE_BRIDGE_STATUS_INVALID_PARAMETER : wire_status(status);
    }
    char nt_path[FILE_SYSTEM_PATH_CAPACITY];
    if (root.kind == WIRE_HANDLE_FILE) {
        WineBridgeNtStatus answer = wire_io_relative_disk_path(frame, &root, path ? path : "", nt_path, sizeof(nt_path));
        free(path);
        if (answer != WINE_BRIDGE_STATUS_SUCCESS)
            return answer;
        return wire_io_open_wire_path(frame, nt_path, input->access, input->sharing, input->options,
                              (FileSystemDisposition)input->create, attributes.value.attributes, handle);
    }
    if (root.kind == WIRE_HANDLE_OBJECT_DIRECTORY && attributes.remaining.size) {
        free(path);
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    }
    bool host_path = path[0] == '/';
#ifdef __SWITCH__
    const char *device_separator = strchr(path, ':');
    host_path |= device_separator && device_separator > path + 1 && device_separator[1] == '/' &&
                 !memchr(path, '/', device_separator - path);
#endif
    if (host_path && attributes.remaining.size) {
        FileSystemStatus converted = file_system_host_to_nt(frame->connection->runtime, path, nt_path, sizeof(nt_path));
        if (converted != FILE_SYSTEM_SUCCESS) {
            free(path);
            return converted;
        }
    }
    const char *resolved = host_path && attributes.remaining.size ? nt_path : path;
    WineBridgeNtStatus answer = wire_io_open_wire_path(frame, resolved, input->access, input->sharing, input->options,
                                              (FileSystemDisposition)input->create, attributes.value.attributes, handle);
    free(path);
    return answer;
}

WineBridgeNtStatus wire_io_get_handle_unix_name(WireFrame *frame)
{
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, frame->input.get_handle_unix_name.handle, WIRE_HANDLE_ANY, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (handle.kind != WIRE_HANDLE_FILE)
        return WIRE_STATUS_OBJECT_TYPE_MISMATCH;
    size_t length;
    FileSystemStatus answer = file_system_copy_host_path(frame->connection->runtime, frame->connection->process,
                                                        handle.native, frame->reply->data,
                                                        frame->reply->capacity, &length);
    frame->output.get_handle_unix_name.name_length = (uint32_t)length;
    if (answer == FILE_SYSTEM_BUFFER_TOO_SMALL)
        return WIRE_STATUS_BUFFER_OVERFLOW;
    if (answer == FILE_SYSTEM_NOT_SUPPORTED)
        return WIRE_STATUS_OBJECT_TYPE_MISMATCH;
    if (answer == FILE_SYSTEM_SUCCESS)
        frame->reply->size = length;
    return answer;
}

AsyncResult wire_io_file_io(WireFrame *frame, const WireHandle *handle, uint64_t position, bool writing)
{
    const void *input = frame->data.data;
    size_t size = writing ? frame->data.size : frame->reply->capacity;
    void *output = frame->reply->data;
    if (handle->kind == WIRE_HANDLE_PIPE) {
        if (writing)
            return named_pipes_write(frame->connection->runtime, frame->connection->process, handle->native, input, size);
        return named_pipes_read(frame->connection->runtime, frame->connection->process, handle->native, output, size);
    }
    FileSystemRequest request = {.handle = handle->native};
    if (writing) {
        request.arguments.write.buffer = input;
        request.arguments.write.size = size;
        request.arguments.write.offset = position;
    } else {
        request.arguments.read.buffer = output;
        request.arguments.read.size = size;
        request.arguments.read.offset = position;
    }
    FileSystemReply result = {0};
    FileSystemStatus status = file_system_execute(frame->connection->runtime, frame->connection->process,
        writing ? FILE_SYSTEM_OP_WRITE : FILE_SYSTEM_OP_READ, &request, &result);
    return (AsyncResult){status, result.io.information};
}

WineBridgeNtStatus wire_io_compare_file_identity(WireFrame *frame, const WireHandle *file)
{
    uint32_t cookie;
    if (frame->data.size != sizeof(cookie))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    memcpy(&cookie, frame->data.data, sizeof(cookie));
    WireHandle other;
    RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_FILE, &other);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    const FileSystemRequest request = {.handle = file->native, .arguments.control = {
        .code = FILE_SYSTEM_COMPARE_FILE_IDENTITY, .input = &other.native, .input_size = sizeof(other.native),
        .output = frame->reply->data, .output_size = frame->reply->capacity
    }};
    FileSystemReply reply;
    FileSystemStatus result = file_system_execute(frame->connection->runtime, frame->connection->process,
                                                 FILE_SYSTEM_OP_CONTROL, &request, &reply);
    if (result == FILE_SYSTEM_SUCCESS)
        frame->reply->size = sizeof(uint32_t);
    return result;
}

WineBridgeNtStatus wire_io_set_file_disposition(WireFrame *frame)
{
    enum { WIRE_DISPOSITION_DELETE = 1, WIRE_DISPOSITION_ON_CLOSE = 8 };
    const WireSetFdDispositionRequest *input = &frame->input.set_fd_disposition;
    wire_lock_handles();
    const WireHandle *file = wire_lookup_handle_locked(frame, input->handle);
    if (!file || file->kind != WIRE_HANDLE_FILE) {
        WineBridgeNtStatus status = file ? WIRE_STATUS_OBJECT_TYPE_MISMATCH : WINE_BRIDGE_STATUS_INVALID_HANDLE;
        wire_unlock_handles();
        return status;
    }
    if (!(file->access & FILE_SYSTEM_DELETE_ACCESS)) {
        wire_unlock_handles();
        return FILE_SYSTEM_ACCESS_DENIED;
    }
    bool on_close = (input->flags & WIRE_DISPOSITION_ON_CLOSE) != 0;
    const FileSystemRequest request = {.handle = file->native, .arguments.delete_pending =
        (input->flags & WIRE_DISPOSITION_DELETE) || (!on_close && (file->options & FILE_SYSTEM_OPEN_DELETE_ON_CLOSE))};
    FileSystemReply reply;
    FileSystemStatus status = file_system_execute(frame->connection->runtime, frame->connection->process,
                                                 FILE_SYSTEM_OP_SET_DELETE, &request, &reply);
    if (on_close && status == FILE_SYSTEM_SUCCESS)
        wire_clear_delete_on_close_locked(frame, file->native);
    wire_unlock_handles();
    return status;
}

static WineBridgeNtStatus wire_disk_operation(WireFrame *frame, uint32_t cookie, FileSystemOperation operation,
                                               FileSystemRequest *request)
{
    WireHandle file;
    RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_ANY, &file);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (file.kind != WIRE_HANDLE_FILE)
        return WIRE_STATUS_OBJECT_TYPE_MISMATCH;
    if (operation == FILE_SYSTEM_OP_TRUNCATE && !(file.access & FILE_SYSTEM_WRITE_DATA))
        return FILE_SYSTEM_ACCESS_DENIED;
    request->handle = file.native;
    FileSystemReply reply;
    return file_system_execute(frame->connection->runtime, frame->connection->process, operation, request, &reply);
}

WineBridgeNtStatus wire_io_file_range(WireFrame *frame)
{
    bool lock = frame->header->opcode == WIRE_LOCK_FILE;
    const WireFileRangeRequest *range = lock ? &frame->lock_file.range : &frame->unlock_file;
    FileSystemRequest request = {.arguments.range = {
        .offset = range->offset, .length = range->count, .exclusive = lock && !frame->lock_file.shared
    }};
    WineBridgeNtStatus status = wire_disk_operation(frame, range->handle,
        lock ? FILE_SYSTEM_OP_LOCK : FILE_SYSTEM_OP_UNLOCK, &request);
    if (status == FILE_SYSTEM_FILE_IS_A_DIRECTORY)
        return FILE_SYSTEM_INVALID_DEVICE_REQUEST;
    if (lock && status == FILE_SYSTEM_LOCK_NOT_GRANTED)
        return frame->lock_file.wait ? WIRE_STATUS_PENDING : FILE_SYSTEM_FILE_LOCK_CONFLICT;
    return status;
}

WineBridgeNtStatus wire_io_set_file_eof(WireFrame *frame)
{
    if (frame->file_eof.eof > INT64_MAX)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    FileSystemRequest request = {.arguments.truncate_size = frame->file_eof.eof};
    return wire_disk_operation(frame, frame->file_eof.handle, FILE_SYSTEM_OP_TRUNCATE, &request);
}

WineBridgeNtStatus wire_io_directory_query(WireFrame *frame)
{
    uint16_t *mask;
    size_t length;
    RuntimeStatus status = wire_utf16(frame->data, &mask, &length);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WineBridgeNtStatus answer = wire_directory_entry(frame, frame->input.query_directory_file.handle, mask, length);
    free(mask);
    return answer;
}

WineBridgeNtStatus wire_io_set_file_name(WireFrame *frame)
{
    enum { WIRE_RENAME_REPLACE = 1 };
    const WireSetFdNameRequest *input = &frame->input.set_fd_name;
    if (input->link || (input->flags & ~WIRE_RENAME_REPLACE))
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    if (!input->name_length || input->name_length > frame->data.size || input->name_length % sizeof(uint16_t))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, input->handle, WIRE_HANDLE_FILE, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (!(handle.access & FILE_SYSTEM_DELETE_ACCESS))
        return FILE_SYSTEM_ACCESS_DENIED;
    char *name;
    size_t unix_length = input->root ? frame->data.size - input->name_length : 0;
    if (unix_length) {
        const char *bytes = (const char *)frame->data.data + input->name_length;
        if (unix_length >= FILE_SYSTEM_PATH_CAPACITY || memchr(bytes, 0, unix_length))
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        name = malloc(unix_length + 1);
        if (!name)
            return WINE_BRIDGE_STATUS_NO_MEMORY;
        memcpy(name, bytes, unix_length);
        name[unix_length] = 0;
    } else {
        status = wire_utf8((WineBridgeBytes){frame->data.data, input->name_length}, &name);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
    }
    char resolved[FILE_SYSTEM_PATH_CAPACITY];
    const char *target = name;
    WineBridgeNtStatus answer = WINE_BRIDGE_STATUS_SUCCESS;
    const char *device = strchr(name, ':');
    if (unix_length && (name[0] == '/' || (device && device > name + 1 && device[1] == '/'))) {
        answer = file_system_host_to_nt(frame->connection->runtime, name, resolved, sizeof(resolved));
        target = resolved;
    } else if (input->root) {
        WireHandle root;
        status = wire_lookup(frame, input->root, WIRE_HANDLE_FILE, &root);
        answer = status == RUNTIME_STATUS_OK ?
            wire_io_relative_disk_path(frame, &root, name, resolved, sizeof(resolved)) : wire_status(status);
        target = resolved;
    }
    if (answer == WINE_BRIDGE_STATUS_SUCCESS) {
        const FileSystemRequest request = {.handle = handle.native,
            .arguments.rename = {.path = target, .replace = (input->flags & WIRE_RENAME_REPLACE) != 0}};
        FileSystemReply reply;
        answer = file_system_execute(frame->connection->runtime, frame->connection->process,
                                     FILE_SYSTEM_OP_RENAME, &request, &reply);
    }
    free(name);
    return answer;
}
