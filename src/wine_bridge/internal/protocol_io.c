#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "hid_devices.h"
#include "named_pipes.h"
#include "protocol_internal.h"

enum {
    WIRE_PIPE_MESSAGE_WRITE = 1,
    WIRE_PIPE_MESSAGE_READ = 2,
    WIRE_PIPE_UNLIMITED_INSTANCES = 255,
    WIRE_ASYNC_READ = 1,
    WIRE_ASYNC_WRITE = 2,
    WIRE_ASYNC_WAIT = 3,
    WIRE_AFD_BIND = 0x00012003,
    WIRE_AFD_LISTEN = 0x0001200b,
    WIRE_AFD_GETSOCKNAME = 0x0001202f,
    WIRE_AFD_GET_EVENTS = 0x0001208b,
    WIRE_AFD_WINE_CREATE = 0x00120320,
    WIRE_AFD_WINE_GETPEERNAME = 0x00120360,
    WIRE_SOCKET_FLAG_OVERLAPPED = 1,
    WIRE_NSI_ENUMERATE = 0x00121000,
    WIRE_NSI_GET_ALL = 0x00121004,
    WIRE_NSI_GET_PARAMETER = 0x00121008,
    WIRE_NSI_MODULE_GUID = 1,
    WIRE_NSI_INDEX_LUID_TABLE = 2,
    WIRE_NSI_STATIC_PARAMETER = 2
};

#define WIRE_STATUS_OBJECT_NAME_NOT_FOUND UINT32_C(0xc0000034)
#define WIRE_STATUS_BUFFER_OVERFLOW UINT32_C(0x80000005)
#define WIRE_STATUS_NOT_FOUND UINT32_C(0xc0000225)

typedef struct WirePipePeek {
    uint32_t state;
    uint32_t read_data_available;
    uint32_t number_of_messages;
    uint32_t message_length;
} WirePipePeek;

typedef struct WireAfdCreate {
    int32_t family, type, protocol;
    uint32_t flags;
} WireAfdCreate;

typedef struct WireAfdListen {
    int32_t reserved_start, backlog, reserved_end;
} WireAfdListen;

typedef struct WireAfdEvents {
    uint32_t flags;
    uint32_t statuses[NETWORK_AFD_STATUS_COUNT];
} WireAfdEvents;

typedef struct WireNsiModule {
    uint16_t length;
    uint16_t padding;
    uint32_t type;
    uint32_t guid_word;
    uint16_t guid_short[2];
    uint8_t guid_tail[8];
} WireNsiModule;

typedef struct WireNsiEnumerate {
    WireNsiModule module;
    uint32_t first_arg, second_arg, table;
    uint32_t key_size, rw_size, dynamic_size, static_size, count;
} WireNsiEnumerate;

typedef struct WireNsiGetAll {
    WireNsiModule module;
    uint32_t first_arg, table, key_size, rw_size, dynamic_size, static_size, index;
} WireNsiGetAll;

typedef struct WireNsiGetParameter {
    WireNsiModule module;
    uint32_t first_arg, table, key_size, parameter, offset, index;
} WireNsiGetParameter;

_Static_assert(sizeof(WirePipePeek) == 16, "pipe peek wire size");
_Static_assert(sizeof(WireAfdCreate) == 16, "AFD create wire size");
_Static_assert(sizeof(WireAfdEvents) == 56, "AFD events wire size");
_Static_assert(sizeof(WireNsiModule) == 24, "NSI module wire size");
_Static_assert(sizeof(WireNsiEnumerate) == 56, "NSI enumerate wire size");
_Static_assert(sizeof(WireNsiGetAll) == 52, "NSI get-all wire size");
_Static_assert(sizeof(WireNsiGetParameter) == 48, "NSI get-parameter wire size");

static uint32_t file_access(uint32_t access)
{
    if (access & (WIRE_GENERIC_READ | WIRE_GENERIC_ALL))
        access |= FILE_SYSTEM_READ_DATA;
    if (access & (WIRE_GENERIC_WRITE | WIRE_GENERIC_ALL))
        access |= FILE_SYSTEM_WRITE_DATA | FILE_SYSTEM_APPEND_DATA;
    if (access & WIRE_GENERIC_ALL)
        access |= FILE_SYSTEM_EXECUTE | FILE_SYSTEM_DELETE_ACCESS;
    return access;
}

static uint32_t pipe_access(uint32_t access)
{
    access = file_access(access);
    uint32_t result = access & FILE_SYSTEM_READ_DATA ? NAMED_PIPE_READ_ACCESS : 0;
    if (access & (FILE_SYSTEM_WRITE_DATA | FILE_SYSTEM_APPEND_DATA))
        result |= NAMED_PIPE_WRITE_ACCESS;
    return result;
}

static WineBridgeNtStatus publish_io_handle(WireFrame *frame, WireHandle handle, uint32_t *out_handle)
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

static bool path_prefix(const char *path, const char *prefix)
{
    size_t length = strlen(prefix);
    return !strncasecmp(path, prefix, length) && (!path[length] || path[length] == '\\' || path[length] == '/');
}

static WineBridgeNtStatus relative_disk_path(WireFrame *frame, const WireHandle *root, const char *name,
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

static WineBridgeNtStatus lookup_io_root(WireFrame *frame, uint32_t cookie, WireHandle *out_root)
{
    RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_ANY, out_root);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    return out_root->kind == WIRE_HANDLE_FILE || out_root->kind == WIRE_HANDLE_OBJECT_DIRECTORY ?
        WINE_BRIDGE_STATUS_SUCCESS : WIRE_STATUS_OBJECT_TYPE_MISMATCH;
}

static WineBridgeNtStatus open_wire_path(WireFrame *frame, const char *path, uint32_t access, uint32_t sharing,
                                        uint32_t options, FileSystemDisposition disposition, uint32_t attributes,
                                        uint32_t *out_handle)
{
    const char *native_path = path;
    WireHandleKind kind = WIRE_HANDLE_FILE;
    if (path_prefix(path, "\\Device\\Afd")) {
        kind = WIRE_HANDLE_AFD;
    } else if (!strcasecmp(path, "\\Device\\Nsi") || !strcasecmp(path, "\\??\\Nsi")) {
        kind = WIRE_HANDLE_NSI;
        native_path = "\\Device\\Nsi";
    }
    FileSystemRequest request = {.arguments.open = {
        .path = native_path, .access = file_access(access), .share = sharing, .options = options, .disposition = disposition
    }};
    FileSystemReply reply;
    FileSystemStatus status = file_system_execute(frame->connection->runtime, frame->connection->process,
                                                  FILE_SYSTEM_OP_OPEN, &request, &reply);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    WireHandle handle = {.native = reply.value.handle, .kind = kind, .access = request.arguments.open.access,
                         .options = options, .flags = wire_flags_from_attributes(attributes), .hid = wine_hid_is_path(path)};
    return publish_io_handle(frame, handle, out_handle);
}

static WineBridgeNtStatus open_pipe_client(WireFrame *frame, WineBridgeBytes name, uint32_t access, uint32_t options,
                                           uint32_t attributes, uint32_t *out_handle)
{
    uint16_t *characters;
    size_t length;
    RuntimeStatus status = wire_utf16(name, &characters, &length);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    const NamedPipeOpenRequest request = {
        .name = {characters, length}, .access = pipe_access(access), .overlapped = !(options & WIRE_FILE_SYNCHRONOUS_IO)
    };
    NamedPipeOpenReply result = named_pipes_open(frame->connection->runtime, frame->connection->process, &request);
    free(characters);
    if (result.status)
        return result.status;
    WireHandle handle = {.native = result.handle, .kind = WIRE_HANDLE_PIPE, .access = file_access(access),
                         .options = options, .flags = wire_flags_from_attributes(attributes)};
    return publish_io_handle(frame, handle, out_handle);
}

static WineBridgeNtStatus open_file_object(WireFrame *frame)
{
    const WireOpenFileObjectRequest *input = &frame->input.open_file_object;
    WineBridgeBytes name = frame->data;
    WireHandle root = {0};
    uint16_t *qualified = NULL;
    if (input->rootdir) {
        WineBridgeNtStatus status = lookup_io_root(frame, input->rootdir, &root);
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
        answer = relative_disk_path(frame, &root, path ? path : "", resolved, sizeof(resolved));
    else if (answer == WINE_BRIDGE_STATUS_SUCCESS && !path)
        answer = WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    if (answer == WINE_BRIDGE_STATUS_SUCCESS) {
        const char *open_path = root.kind == WIRE_HANDLE_FILE ? resolved : path;
        answer = path_prefix(open_path, "\\Device\\NamedPipe") || path_prefix(open_path, "\\??\\PIPE") ?
            open_pipe_client(frame, name, input->access, input->options, input->attributes, handle) :
            open_wire_path(frame, open_path, input->access, input->sharing, input->options,
                           FILE_SYSTEM_OPEN_EXISTING, input->attributes, handle);
    }
    free(path);
    free(qualified);
    return answer;
}

static WineBridgeNtStatus create_file(WireFrame *frame)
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
        WineBridgeNtStatus answer = lookup_io_root(frame, attributes.value.rootdir, &root);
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
        WineBridgeNtStatus answer = relative_disk_path(frame, &root, path ? path : "", nt_path, sizeof(nt_path));
        free(path);
        if (answer != WINE_BRIDGE_STATUS_SUCCESS)
            return answer;
        return open_wire_path(frame, nt_path, input->access, input->sharing, input->options,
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
    WineBridgeNtStatus answer = open_wire_path(frame, resolved, input->access, input->sharing, input->options,
                                              (FileSystemDisposition)input->create, attributes.value.attributes, handle);
    free(path);
    return answer;
}

static WineBridgeNtStatus create_pipe(WireFrame *frame)
{
    const WireCreateNamedPipeRequest *input = &frame->input.create_named_pipe;
    WireAttributes attributes;
    RuntimeStatus status = wire_attributes(frame->data, &attributes);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (attributes.remaining.size || !attributes.name.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    if (input->flags & ~(WIRE_PIPE_MESSAGE_WRITE | WIRE_PIPE_MESSAGE_READ))
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    uint16_t *name;
    size_t length;
    WineBridgeNtStatus answer = wire_qualify_object_name(frame, attributes.value.rootdir, attributes.name,
                                                        &name, &length);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    const NamedPipeCreateRequest request = {
        .name = {name, length}, .server_access = pipe_access(input->access),
        .maximum_instances = input->maxinstances == UINT32_MAX ? WIRE_PIPE_UNLIMITED_INSTANCES : input->maxinstances,
        .inbound_capacity = input->insize, .outbound_capacity = input->outsize,
        .message_type = (input->flags & WIRE_PIPE_MESSAGE_WRITE) != 0,
        .message_read = (input->flags & WIRE_PIPE_MESSAGE_READ) != 0,
        .overlapped = !(input->options & WIRE_FILE_SYNCHRONOUS_IO)
    };
    NamedPipeOpenReply reply;
    answer = wire_call(frame, false, NAMED_PIPE_OPCODE_CREATE, &request, sizeof(request), &reply, sizeof(reply), NULL);
    free(name);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    if (reply.status)
        return reply.status;
    WireHandle handle = {.native = reply.handle, .kind = WIRE_HANDLE_PIPE, .access = file_access(input->access),
                         .options = input->options, .flags = wire_flags_from_attributes(attributes.value.attributes)};
    answer = publish_io_handle(frame, handle, &frame->output.create_named_pipe.handle);
    frame->output.create_named_pipe.created = answer == WINE_BRIDGE_STATUS_SUCCESS;
    return answer;
}

static WineBridgeNtStatus set_pipe_info(WireFrame *frame)
{
    const WireSetNamedPipeInfoRequest *input = &frame->input.set_named_pipe_info;
    if (input->flags & ~WIRE_PIPE_MESSAGE_READ)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, input->handle, WIRE_HANDLE_PIPE, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    const NamedPipeSetInfoRequest request = {.handle = handle.native,
                                              .message_read = (input->flags & WIRE_PIPE_MESSAGE_READ) != 0};
    AsyncNtStatus reply;
    WineBridgeNtStatus answer = wire_call(frame, false, NAMED_PIPE_OPCODE_SET_INFO, &request, sizeof(request),
                                          &reply, sizeof(reply), NULL);
    return answer == WINE_BRIDGE_STATUS_SUCCESS ? reply : answer;
}

static WineBridgeNtStatus get_handle_unix_name(WireFrame *frame)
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
    case WIRE_HANDLE_FILE:
    case WIRE_HANDLE_AFD:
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
    frame->output.get_handle_fd.cacheable = output.cacheable && handle.kind != WIRE_HANDLE_AFD;
    frame->output.get_handle_fd.access = output.access & handle.access;
    frame->output.get_handle_fd.options = output.options;
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static WineBridgeNtStatus submit_async(WireFrame *frame, const AsyncRegistration *registration)
{
    AsyncSubmission reply;
    RuntimeStatus status = wire_submit_async(frame, registration, &reply);
    return status == RUNTIME_STATUS_OK ? reply.result.status : wire_status(status);
}

static WineBridgeNtStatus register_async(WireFrame *frame)
{
    const WireRegisterAsyncRequest *input = &frame->input.register_async;
    if (input->count < 0)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    AsyncRegistration registration;
    RuntimeStatus status = wire_registration(frame, input->async, WIRE_HANDLE_ANY, &registration);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    switch (input->type) {
    case WIRE_ASYNC_READ: registration.direction = ASYNC_READ; break;
    case WIRE_ASYNC_WRITE: registration.direction = ASYNC_WRITE; break;
    case WIRE_ASYNC_WAIT: return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    default: return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    }
    registration.count = (uint32_t)input->count;
    return submit_async(frame, &registration);
}

static WineBridgeNtStatus cancel_async(WireFrame *frame)
{
    const WireCancelAsyncRequest *input = &frame->input.cancel_async;
    AsyncRegistration registration;
    RuntimeStatus status = wire_registration(frame, (WireAsyncData){.handle = input->handle}, WIRE_HANDLE_ANY,
                                             &registration);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    AsyncCancelRequest request = {.handle = registration.handle, .iosb = input->iosb,
                                  .thread_id = input->only_thread ? registration.thread_id : 0};
    size_t cancelled;
    status = async_queue_cancel(async_io_runtime_queue(frame->connection->runtime), wire_pid(frame),
                                request.handle, request.iosb, request.thread_id, &cancelled);
    return status == RUNTIME_STATUS_NOT_FOUND ? WIRE_STATUS_NOT_FOUND : wire_status(status);
}

static WineBridgeNtStatus finish_io(WireFrame *frame, const AsyncRegistration *registration, AsyncResult result)
{
    if (result.status == WIRE_STATUS_PENDING)
        return result.status;
    RuntimeStatus status = wire_deliver_iosb(frame, registration, result);
    return status == RUNTIME_STATUS_OK ? result.status : wire_status(status);
}

static AsyncResult file_io(WireFrame *frame, const WireHandle *handle, uint64_t position, bool writing)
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

static WineBridgeNtStatus continue_pipe_write(WireFrame *frame, AsyncRegistration registration, size_t transferred,
                                              bool synchronous)
{
    if (!registration.iosb || !registration.user || frame->data.size > SIZE_MAX - sizeof(WirePipeWrite))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    WirePipeWrite *write = malloc(sizeof(*write) + frame->data.size);
    if (!write)
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    write->size = frame->data.size;
    write->transferred = transferred;
    memcpy(write->data, frame->data.data, write->size);
    registration.direction = ASYNC_WRITE;
    registration.count = (uint32_t)write->size;
    AsyncSubmission submission;
    RuntimeStatus status = wire_submit_pipe_io(frame, &registration, synchronous, &frame->output.write.wait,
                                               &submission);
    if (status == RUNTIME_STATUS_OK && submission.result.status == ASYNC_STATUS_PENDING)
        wire_keep_pipe_write(frame, submission.id, write);
    else
        free(write);
    return status == RUNTIME_STATUS_OK ? submission.result.status : wire_status(status);
}

static WineBridgeNtStatus get_async_result(WireFrame *frame)
{
    WineBridgeConnection *connection = frame->connection;
    const AsyncOperation *operation = &connection->async_apc_operation;
    const AsyncRegistration *registration = &operation->registration;
    if (!operation->id || connection->async_read_delivered ||
        registration->user != frame->input.get_async_result.user_arg ||
        registration->direction != ASYNC_READ)
        return WIRE_STATUS_NOT_FOUND;
    if (frame->reply->capacity < registration->count)
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    AsyncResult result;
    if (wine_hid_has_endpoint(connection->runtime, wire_pid(frame), registration->handle)) {
        const FileSystemRequest read = {.handle = registration->handle, .arguments.read = {
            .buffer = frame->reply->data, .size = registration->count, .offset = FILE_SYSTEM_USE_FILE_POSITION
        }};
        FileSystemReply output = {0};
        FileSystemStatus status = file_system_execute(connection->runtime, connection->process, FILE_SYSTEM_OP_READ,
                                                       &read, &output);
        result = (AsyncResult){status, output.io.information};
    } else {
        result = named_pipes_read(connection->runtime, connection->process, registration->handle,
                                 frame->reply->data, registration->count);
    }
    connection->async_read_delivered = true;
    if (result.information > registration->count)
        return WINE_BRIDGE_STATUS_UNSUCCESSFUL;
    frame->reply->size = (size_t)result.information;
    return result.status;
}

static FileSystemStatus arm_hid_reads_on_handle(WireFrame *frame, const WireHandle *handle)
{
    uint32_t synchronous = (handle->options & WIRE_FILE_SYNCHRONOUS_IO) != 0;
    const FileSystemRequest control = {.handle = handle->native, .arguments.control = {
        .code = WINE_HID_IOCTL_ARM_READ, .input = &synchronous, .input_size = sizeof(synchronous)
    }};
    FileSystemReply reply;
    return file_system_execute(frame->connection->runtime, frame->connection->process, FILE_SYSTEM_OP_CONTROL,
                               &control, &reply);
}

static WineBridgeNtStatus submit_hid_read(WireFrame *frame, const WireHandle *handle, AsyncRegistration registration,
                                         size_t capacity, uint32_t *wait)
{
    FileSystemStatus armed = arm_hid_reads_on_handle(frame, handle);
    if (armed != FILE_SYSTEM_SUCCESS)
        return armed;
    registration.direction = ASYNC_READ;
    registration.count = (uint32_t)capacity;
    bool synchronous = (handle->options & WIRE_FILE_SYNCHRONOUS_IO) != 0;
    AsyncSubmission submission;
    RuntimeStatus status = wire_submit_pipe_io(frame, &registration, synchronous, wait, &submission);
    return status == RUNTIME_STATUS_OK ? submission.result.status : wire_status(status);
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
    AsyncResult result = file_io(frame, &handle, position, writing);
    size_t limit = writing ? frame->data.size : frame->reply->capacity;
    if (result.information > limit)
        return WINE_BRIDGE_STATUS_UNSUCCESSFUL;
    bool synchronous = (handle.options & WIRE_FILE_SYNCHRONOUS_IO) != 0;
    if (writing && handle.kind == WIRE_HANDLE_PIPE && result.information < limit &&
        (result.status == WINE_BRIDGE_STATUS_SUCCESS || result.status == WIRE_STATUS_PENDING)) {
        frame->output.write.size = (uint32_t)result.information;
        return continue_pipe_write(frame, registration, (size_t)result.information, synchronous);
    }
    if (result.status == WIRE_STATUS_PENDING && !writing && handle.hid)
        return submit_hid_read(frame, &handle, registration, limit, &frame->output.read.wait);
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
    return finish_io(frame, &registration, result);
}

static WineBridgeNtStatus pipe_ioctl(WireFrame *frame, uint32_t options)
{
    const WireIoctlRequest *input = &frame->input.ioctl;
    if (input->code != NAMED_PIPE_FSCTL_LISTEN && input->code != NAMED_PIPE_FSCTL_PEEK &&
        input->code != NAMED_PIPE_FSCTL_DISCONNECT)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    if (frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    NamedPipeIoctlRequest request = {.code = input->code};
    RuntimeStatus status = wire_registration(frame, input->async, WIRE_HANDLE_PIPE, &request.registration);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (input->code == NAMED_PIPE_FSCTL_PEEK) {
        if (frame->reply->capacity < sizeof(WirePipePeek))
            return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
        request.buffer = (uint8_t *)frame->reply->data + sizeof(WirePipePeek);
        request.capacity = frame->reply->capacity - sizeof(WirePipePeek);
    }
    NamedPipeIoctlReply reply;
    WineBridgeNtStatus answer = wire_call(frame, false, NAMED_PIPE_OPCODE_IOCTL, &request, sizeof(request),
                                          &reply, sizeof(reply), NULL);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    frame->output.ioctl.options = options;
    if (input->code == NAMED_PIPE_FSCTL_LISTEN)
        return reply.submission.result.status;
    if (input->code == NAMED_PIPE_FSCTL_PEEK && (reply.submission.result.status == ASYNC_STATUS_SUCCESS ||
                                               reply.submission.result.status == NAMED_PIPE_STATUS_BUFFER_OVERFLOW)) {
        if (reply.submission.result.information > request.capacity)
            return WINE_BRIDGE_STATUS_UNSUCCESSFUL;
        WirePipePeek peek = {
            .state = reply.peek.state, .read_data_available = reply.peek.bytes_available,
            .number_of_messages = reply.peek.message_count, .message_length = reply.peek.message_length
        };
        memcpy(frame->reply->data, &peek, sizeof(peek));
        frame->reply->size = sizeof(peek) + (size_t)reply.submission.result.information;
        reply.submission.result.information = frame->reply->size;
    }
    return finish_io(frame, &request.registration, reply.submission.result);
}

static WineBridgeNtStatus afd_events(WireFrame *frame, const WireHandle *handle, bool ioctl)
{
    if (ioctl && frame->reply->capacity < sizeof(WireAfdEvents))
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    NetworkAfdEvents events;
    WineBridgeNtStatus status = wire_call(frame, false, NETWORK_OPCODE_GET_EVENTS, &handle->native,
                                          sizeof(handle->native), &events, sizeof(events), NULL);
    if (status != WINE_BRIDGE_STATUS_SUCCESS)
        return status;
    if (ioctl) {
        WireAfdEvents output = {.flags = events.events};
        memcpy(output.statuses, events.statuses, sizeof(output.statuses));
        memcpy(frame->reply->data, &output, sizeof(output));
        frame->reply->size = sizeof(output);
    } else {
        frame->output.socket_get_events.flags = events.events;
        size_t count = frame->reply->capacity / sizeof(*events.statuses);
        if (count > NETWORK_AFD_STATUS_COUNT)
            count = NETWORK_AFD_STATUS_COUNT;
        frame->reply->size = count * sizeof(*events.statuses);
        if (count)
            memcpy(frame->reply->data, events.statuses, frame->reply->size);
    }
    return status;
}

static WineBridgeNtStatus afd_create(WireFrame *frame, const WireHandle *handle)
{
    WireAfdCreate input;
    if (frame->data.size != sizeof(input))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    memcpy(&input, frame->data.data, sizeof(input));
    if (input.family < 0 || input.family > UINT16_MAX || input.type < 0 || input.type > UINT16_MAX)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    const NetworkSocketParameters parameters = {
        .family = (uint16_t)input.family, .type = (uint16_t)input.type, .protocol = input.protocol,
        .overlapped = (input.flags & WIRE_SOCKET_FLAG_OVERLAPPED) != 0
    };
    const FileSystemRequest request = {.handle = handle->native, .arguments.control = {
        .code = WINE_BRIDGE_AFD_ATTACH_SOCKET, .input = &parameters, .input_size = sizeof(parameters)
    }};
    FileSystemReply output;
    return file_system_execute(frame->connection->runtime, frame->connection->process, FILE_SYSTEM_OP_CONTROL,
                               &request, &output);
}

static WineBridgeNtStatus afd_socket_command(WireFrame *frame, const WireHandle *handle, NetworkSocketCommand command)
{
    NetworkAddress address = {0};
    int backlog = 0;
    bool address_query = command == NETWORK_SOCKET_LOCAL_ADDRESS || command == NETWORK_SOCKET_PEER_ADDRESS;
    if (command == NETWORK_SOCKET_BIND) {
        if (frame->data.size <= sizeof(uint32_t))
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        const uint8_t *input = frame->data.data;
        RuntimeStatus status = network_sockaddr_decode_windows(input + sizeof(uint32_t),
                                                               frame->data.size - sizeof(uint32_t), &address);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
    } else if (command == NETWORK_SOCKET_LISTEN) {
        WireAfdListen input;
        if (frame->data.size != sizeof(input))
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        memcpy(&input, frame->data.data, sizeof(input));
        backlog = input.backlog;
    } else if (frame->data.size && frame->data.size != frame->reply->capacity) {
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    }
    Networking *networking = networking_runtime(frame->connection->runtime);
    NetworkSocketKey key;
    RuntimeStatus status = network_socket_lookup(networking, wire_pid(frame), handle->native, &key);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    NetworkError error = {0};
    status = network_socket_command(networking, key, command, &address, backlog, &error);
    if (status == RUNTIME_STATUS_OK && address_query) {
        size_t written;
        status = network_sockaddr_encode_windows(&address, frame->reply->data, frame->reply->capacity, &written);
        if (status == RUNTIME_STATUS_OK)
            frame->reply->size = written;
    }
    return error.ntstatus ? error.ntstatus : wire_status(status);
}

static WineBridgeNtStatus afd_ioctl(WireFrame *frame, const WireHandle *handle)
{
    switch (frame->input.ioctl.code) {
    case WIRE_AFD_WINE_CREATE: return afd_create(frame, handle);
    case WIRE_AFD_BIND: return afd_socket_command(frame, handle, NETWORK_SOCKET_BIND);
    case WIRE_AFD_LISTEN: return afd_socket_command(frame, handle, NETWORK_SOCKET_LISTEN);
    case WIRE_AFD_GETSOCKNAME: return afd_socket_command(frame, handle, NETWORK_SOCKET_LOCAL_ADDRESS);
    case WIRE_AFD_WINE_GETPEERNAME: return afd_socket_command(frame, handle, NETWORK_SOCKET_PEER_ADDRESS);
    case WIRE_AFD_GET_EVENTS:
        if (frame->data.size && frame->data.size != frame->reply->capacity)
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        return afd_events(frame, handle, true);
    default: return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    }
}

static WineBridgeNtStatus socket_io(WireFrame *frame, bool writing)
{
    const WireAsyncData *data = writing ? &frame->input.send_socket.async : &frame->input.recv_socket.async;
    if ((writing && frame->input.send_socket.flags) || (!writing && frame->input.recv_socket.oob))
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    AsyncRegistration registration;
    RuntimeStatus status = wire_registration(frame, *data, WIRE_HANDLE_AFD, &registration);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    NetworkSocketIoReply result;
    WineBridgeNtStatus answer = wire_call(frame, false, writing ? NETWORK_OPCODE_SEND : NETWORK_OPCODE_RECEIVE,
                                         &registration, sizeof(registration), &result, sizeof(result), NULL);
    if (answer == WINE_BRIDGE_STATUS_SUCCESS) {
        if (writing)
            frame->output.send_socket.nonblocking = 1;
        else
            frame->output.recv_socket.nonblocking = 1;
        answer = result.status;
    }
    return answer;
}

static bool is_nsi_index_luid(const WireNsiModule *module, uint32_t table)
{
    static const uint8_t guid_tail[] = {0x91, 0x23, 0, 0x50, 0x04, 0x77, 0x59, 0xbc};
    return table == WIRE_NSI_INDEX_LUID_TABLE && module->length == sizeof(*module) &&
           module->type == WIRE_NSI_MODULE_GUID && module->guid_word == UINT32_C(0xeb004a11) &&
           module->guid_short[0] == 0x9b1a && module->guid_short[1] == 0x11d4 &&
           !memcmp(module->guid_tail, guid_tail, sizeof(guid_tail));
}

static WineBridgeNtStatus nsi_enumerate(WireFrame *frame)
{
    WireNsiEnumerate request;
    if (frame->data.size != sizeof(request))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    memcpy(&request, frame->data.data, sizeof(request));
    if (!is_nsi_index_luid(&request.module, request.table))
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    if ((request.key_size && request.key_size != sizeof(uint32_t)) || request.rw_size || request.dynamic_size ||
        (request.static_size && request.static_size != sizeof(uint64_t)))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;

    uint64_t total = sizeof(uint32_t) + (uint64_t)(request.key_size + request.static_size) * request.count;
    if (total > frame->reply->capacity)
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    size_t count;
    Networking *networking = networking_runtime(frame->connection->runtime);
    RuntimeStatus status = network_nsi_query(networking, NETWORK_NSI_INTERFACES, NETWORK_FAMILY_UNSPECIFIED,
                                             0, NULL, 0, &count);
    if (status != RUNTIME_STATUS_OK || count > UINT32_MAX)
        return status == RUNTIME_STATUS_OK ? WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL : wire_status(status);
    uint32_t written = (uint32_t)count;
    if (request.key_size || request.static_size) {
        size_t capacity = count < request.count ? count : request.count;
        if (capacity > SIZE_MAX / sizeof(NetworkInterface))
            return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
        NetworkInterface *rows = capacity ? malloc(capacity * sizeof(*rows)) : NULL;
        if (capacity && !rows)
            return WINE_BRIDGE_STATUS_NO_MEMORY;
        if (capacity)
            status = network_nsi_query(networking, NETWORK_NSI_INTERFACES, NETWORK_FAMILY_UNSPECIFIED,
                                       0, rows, capacity, &count);
        if (status == RUNTIME_STATUS_OK || status == RUNTIME_STATUS_LIMIT_REACHED) {
            written = (uint32_t)(count < capacity ? count : capacity);
            uint8_t *output = frame->reply->data;
            memset(output, 0, (size_t)total);
            for (size_t index = 0; index < written; ++index) {
                if (request.key_size)
                    memcpy(output + sizeof(written) + index * sizeof(uint32_t), &rows[index].index, sizeof(uint32_t));
                if (request.static_size) {
                    uint64_t luid = network_interface_luid(&rows[index]);
                    memcpy(output + sizeof(written) + (size_t)request.count * request.key_size + index * sizeof(luid),
                           &luid, sizeof(luid));
                }
            }
        }
        free(rows);
        if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_LIMIT_REACHED)
            return wire_status(status);
    }
    memcpy(frame->reply->data, &written, sizeof(written));
    frame->reply->size = (size_t)total;
    return written < count ? WIRE_STATUS_BUFFER_OVERFLOW : WINE_BRIDGE_STATUS_SUCCESS;
}

static WineBridgeNtStatus nsi_get_index(WireFrame *frame, bool parameter)
{
    uint32_t index, size, offset = 0;
    if (parameter) {
        WireNsiGetParameter request;
        if (frame->data.size != sizeof(request))
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        memcpy(&request, frame->data.data, sizeof(request));
        if (!is_nsi_index_luid(&request.module, request.table))
            return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
        if (request.key_size != sizeof(index) || request.parameter != WIRE_NSI_STATIC_PARAMETER ||
            request.offset > sizeof(uint64_t) || frame->reply->capacity > sizeof(uint64_t) - request.offset)
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        index = request.index;
        offset = request.offset;
        size = (uint32_t)frame->reply->capacity;
    } else {
        WireNsiGetAll request;
        if (frame->data.size != sizeof(request))
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        memcpy(&request, frame->data.data, sizeof(request));
        if (!is_nsi_index_luid(&request.module, request.table))
            return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
        if (request.key_size != sizeof(index) || request.rw_size || request.dynamic_size ||
            (request.static_size && request.static_size != sizeof(uint64_t)) ||
            request.static_size > frame->reply->capacity)
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        index = request.index;
        size = request.static_size;
    }
    if (!index)
        return WIRE_STATUS_OBJECT_NAME_NOT_FOUND;
    size_t count;
    NetworkInterface row;
    RuntimeStatus status = network_nsi_query(networking_runtime(frame->connection->runtime), NETWORK_NSI_INTERFACES,
                                             NETWORK_FAMILY_UNSPECIFIED, index, &row, 1, &count);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (count != 1 || row.index != index)
        return WIRE_STATUS_OBJECT_NAME_NOT_FOUND;
    uint64_t luid = network_interface_luid(&row);
    if (size)
        memcpy(frame->reply->data, (const uint8_t *)&luid + offset, size);
    frame->reply->size = size;
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static WineBridgeNtStatus compare_file_identity(WireFrame *frame, const WireHandle *file)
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

static WineBridgeNtStatus ioctl_request(WireFrame *frame)
{
    const WireIoctlRequest *input = &frame->input.ioctl;
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, input->async.handle, WIRE_HANDLE_ANY, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (handle.kind == WIRE_HANDLE_PIPE)
        return pipe_ioctl(frame, handle.options);

    AsyncRegistration registration;
    status = wire_registration(frame, input->async, handle.kind, &registration);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WineBridgeNtStatus answer = WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    if (handle.kind == WIRE_HANDLE_AFD) {
        answer = afd_ioctl(frame, &handle);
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
        answer = compare_file_identity(frame, &handle);
    } else if (handle.kind == WIRE_HANDLE_NSI) {
        switch (input->code) {
        case WIRE_NSI_ENUMERATE: answer = nsi_enumerate(frame); break;
        case WIRE_NSI_GET_ALL: answer = nsi_get_index(frame, false); break;
        case WIRE_NSI_GET_PARAMETER: answer = nsi_get_index(frame, true); break;
        default: break;
        }
    }
    frame->output.ioctl.options = handle.options;
    if (answer == WIRE_STATUS_PENDING && handle.hid && input->code == WINE_HID_IOCTL_READ_REPORT)
        return submit_hid_read(frame, &handle, registration, frame->reply->capacity, &frame->output.ioctl.wait);
    return finish_io(frame, &registration, (AsyncResult){answer, frame->reply->size});
}

static WineBridgeNtStatus create_completion(WireFrame *frame)
{
    WireAttributes attributes;
    RuntimeStatus status = wire_attributes(frame->data, &attributes);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (attributes.name.size || attributes.remaining.size || attributes.value.rootdir)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    ServerHandle native;
    WineBridgeNtStatus answer = wire_call(frame, false, ASYNC_OPCODE_CREATE_COMPLETION, NULL, 0,
                                          &native, sizeof(native), NULL);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    WireHandle port = {.native = native, .kind = WIRE_HANDLE_PORT, .access = frame->input.create_completion.access};
    return publish_io_handle(frame, port, &frame->output.create_completion.handle);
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

static WineBridgeNtStatus get_thread_completion(WireFrame *frame)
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

static WineBridgeNtStatus completion_packet(WireFrame *frame, uint32_t cookie)
{
    WireHandle port;
    RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_PORT, &port);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    switch (frame->header->opcode) {
    case WIRE_ADD_COMPLETION: {
        const WireAddCompletionRequest *input = &frame->input.add_completion;
        if (input->reserve_handle)
            return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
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

static WineBridgeNtStatus completion_endpoint(WireFrame *frame, uint32_t opcode, uint32_t cookie)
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

static WineBridgeNtStatus set_file_disposition(WireFrame *frame)
{
    enum { WIRE_DISPOSITION_DELETE = 1 };
    const WireSetFdDispositionRequest *input = &frame->input.set_fd_disposition;
    if (input->flags & ~WIRE_DISPOSITION_DELETE)
        return FILE_SYSTEM_NOT_SUPPORTED;
    WireHandle file;
    RuntimeStatus status = wire_lookup(frame, input->handle, WIRE_HANDLE_FILE, &file);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    const FileSystemRequest request = {.handle = file.native,
        .arguments.delete_pending = (input->flags & WIRE_DISPOSITION_DELETE) != 0};
    FileSystemReply reply;
    return file_system_execute(frame->connection->runtime, frame->connection->process,
                               FILE_SYSTEM_OP_SET_DELETE, &request, &reply);
}

static WineBridgeNtStatus directory_query(WireFrame *frame)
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

static WineBridgeNtStatus set_file_name(WireFrame *frame)
{
    enum { WIRE_RENAME_REPLACE = 1 };
    const WireSetFdNameRequest *input = &frame->input.set_fd_name;
    if (input->root || input->link || (input->flags & ~WIRE_RENAME_REPLACE))
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    if (!input->name_length || input->name_length > frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, input->handle, WIRE_HANDLE_FILE, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    char *name;
    status = wire_utf8((WineBridgeBytes){frame->data.data, input->name_length}, &name);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    const FileSystemRequest request = {.handle = handle.native,
        .arguments.rename = {.path = name, .replace = (input->flags & WIRE_RENAME_REPLACE) != 0}};
    FileSystemReply reply;
    FileSystemStatus answer = file_system_execute(frame->connection->runtime, frame->connection->process,
                                                 FILE_SYSTEM_OP_RENAME, &request, &reply);
    free(name);
    return answer;
}

WineBridgeNtStatus wine_wire_io(WireFrame *frame)
{
    uint32_t opcode = frame->header->opcode;
    switch (opcode) {
    case WIRE_CREATE_FILE: return create_file(frame);
    case WIRE_OPEN_FILE_OBJECT: return open_file_object(frame);
    case WIRE_CREATE_NAMED_PIPE: return create_pipe(frame);
    case WIRE_IOCTL: return ioctl_request(frame);
    case WIRE_WRITE: return read_write(frame, true);
    case WIRE_QUERY_DIRECTORY_FILE: return directory_query(frame);
    case WIRE_SET_FD_NAME: return set_file_name(frame);
    case WIRE_CREATE_COMPLETION: return create_completion(frame);
    default: break;
    }
    if (frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    switch (opcode) {
    case WIRE_GET_HANDLE_UNIX_NAME: return get_handle_unix_name(frame);
    case WIRE_GET_HANDLE_FD: return get_handle_fd(frame);
    case WIRE_SET_FD_DISPOSITION: return set_file_disposition(frame);
    case WIRE_SET_NAMED_PIPE_INFO: return set_pipe_info(frame);
    case WIRE_REGISTER_ASYNC: return register_async(frame);
    case WIRE_CANCEL_ASYNC: return cancel_async(frame);
    case WIRE_READ: return read_write(frame, false);
    case WIRE_GET_ASYNC_RESULT: return get_async_result(frame);
    case WIRE_SEND_SOCKET: return socket_io(frame, true);
    case WIRE_RECV_SOCKET: return socket_io(frame, false);
    case WIRE_SOCKET_GET_EVENTS: {
        WireHandle handle;
        RuntimeStatus status = wire_lookup(frame, frame->input.socket_get_events.handle, WIRE_HANDLE_AFD, &handle);
        return status == RUNTIME_STATUS_OK ? afd_events(frame, &handle, false) : wire_status(status);
    }
    case WIRE_ADD_COMPLETION: return completion_packet(frame, frame->input.add_completion.handle);
    case WIRE_REMOVE_COMPLETION: return completion_packet(frame, frame->input.remove_completion.handle);
    case WIRE_GET_THREAD_COMPLETION: return get_thread_completion(frame);
    case WIRE_QUERY_COMPLETION: return completion_packet(frame, frame->input.query_completion.handle);
    case WIRE_SET_COMPLETION_INFO: return completion_endpoint(frame, opcode, frame->input.set_completion_info.handle);
    case WIRE_ADD_FD_COMPLETION: return completion_endpoint(frame, opcode, frame->input.add_fd_completion.handle);
    case WIRE_SET_FD_COMPLETION_MODE: return completion_endpoint(frame, opcode, frame->input.set_fd_completion_mode.handle);
    default: return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    }
}
