#include <stdlib.h>
#include <string.h>

#include "logging.h"
#include "named_pipes.h"
#include "windowing.h"
#include "wine_bridge_internal.h"

typedef struct PipeDevice {
    GuestProcess *process;
    ServerHandle endpoint;
} PipeDevice;

typedef struct AfdDevice {
    uint32_t process_id;
    NetworkSocketKey socket;
} AfdDevice;

typedef struct DeviceRegistration {
    const char *path;
    FileSystemDeviceOps operations;
} DeviceRegistration;

static RuntimeStatus decode_utf8(const unsigned char **cursor, uint32_t *out_codepoint)
{
    enum {
        UTF8_CONTINUATION_MASK = 0xc0,
        UTF8_CONTINUATION = 0x80,
        UTF8_PAYLOAD_MASK = 0x3f,
        UNICODE_SURROGATE_START = 0xd800,
        UNICODE_SURROGATE_END = 0xdfff,
        UNICODE_MAX_CODEPOINT = 0x10ffff
    };
    unsigned char first = *(*cursor)++;
    size_t continuation_count = 0;
    uint32_t minimum = 0;
    uint32_t codepoint = first;
    if (first >= 0xc2 && first <= 0xdf) {
        continuation_count = 1;
        codepoint &= 0x1f;
        minimum = 0x80;
    } else if (first >= 0xe0 && first <= 0xef) {
        continuation_count = 2;
        codepoint &= 0x0f;
        minimum = 0x800;
    } else if (first >= 0xf0 && first <= 0xf4) {
        continuation_count = 3;
        codepoint &= 0x07;
        minimum = 0x10000;
    } else if (first >= UTF8_CONTINUATION) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    for (size_t index = 0; index < continuation_count; ++index) {
        unsigned char continuation = **cursor;
        if ((continuation & UTF8_CONTINUATION_MASK) != UTF8_CONTINUATION)
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        ++*cursor;
        codepoint = (codepoint << 6) | (continuation & UTF8_PAYLOAD_MASK);
    }
    if (codepoint < minimum || codepoint > UNICODE_MAX_CODEPOINT ||
        (codepoint >= UNICODE_SURROGATE_START && codepoint <= UNICODE_SURROGATE_END))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_codepoint = codepoint;
    return RUNTIME_STATUS_OK;
}

static FileSystemStatus pipe_name_to_utf16(const char *suffix, uint16_t *characters, size_t capacity,
                                           size_t *out_length)
{
    enum {
        UTF16_SUPPLEMENTARY_BASE = 0x10000,
        UTF16_HIGH_SURROGATE = 0xd800,
        UTF16_LOW_SURROGATE = 0xdc00,
        UTF16_SURROGATE_BITS = 10,
        UTF16_SURROGATE_MASK = 0x3ff
    };
    if (*suffix == '\\' || *suffix == '/')
        ++suffix;
    size_t length = 0;
    const unsigned char *cursor = (const unsigned char *)suffix;
    while (*cursor) {
        uint32_t codepoint;
        if (decode_utf8(&cursor, &codepoint) != RUNTIME_STATUS_OK)
            return FILE_SYSTEM_NAME_INVALID;
        size_t units = codepoint >= UTF16_SUPPLEMENTARY_BASE ? 2 : 1;
        if (units > capacity - length)
            return FILE_SYSTEM_NAME_TOO_LONG;
        if (units == 2) {
            codepoint -= UTF16_SUPPLEMENTARY_BASE;
            characters[length++] = UTF16_HIGH_SURROGATE + (uint16_t)(codepoint >> UTF16_SURROGATE_BITS);
            codepoint = UTF16_LOW_SURROGATE + (codepoint & UTF16_SURROGATE_MASK);
        }
        characters[length++] = (uint16_t)codepoint;
    }
    *out_length = length;
    return length ? FILE_SYSTEM_SUCCESS : FILE_SYSTEM_NAME_INVALID;
}

static FileSystemStatus validate_device_open(const FileSystemOpenRequest *request)
{
    if (request->options & (FILE_SYSTEM_OPEN_DIRECTORY | FILE_SYSTEM_OPEN_DELETE_ON_CLOSE))
        return FILE_SYSTEM_INVALID_PARAMETER;
    if (request->disposition == FILE_SYSTEM_CREATE_NEW)
        return FILE_SYSTEM_NAME_COLLISION;
    if (request->disposition != FILE_SYSTEM_OPEN_EXISTING && request->disposition != FILE_SYSTEM_OPEN_OR_CREATE)
        return FILE_SYSTEM_INVALID_PARAMETER;
    return FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus open_pipe(void *context, GuestProcess *process, const char *suffix,
                                  const FileSystemOpenRequest *request, void **out_device, uint64_t *out_action)
{
    enum {
        NT_FILE_SYNCHRONOUS_IO_ALERT = 0x10,
        NT_FILE_SYNCHRONOUS_IO_NONALERT = 0x20,
        NT_GENERIC_WRITE = 0x40000000,
        NT_GENERIC_ALL = 0x10000000
    };
    const uint32_t generic_read = UINT32_C(0x80000000);
    FileSystemStatus status = validate_device_open(request);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    uint16_t name[FILE_SYSTEM_NAME_CAPACITY];
    size_t length;
    status = pipe_name_to_utf16(suffix, name, FILE_SYSTEM_NAME_CAPACITY, &length);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    PipeDevice *device = malloc(sizeof(*device));
    if (!device)
        return FILE_SYSTEM_NO_MEMORY;
    const NamedPipeOpenRequest opening = {
        .name = {name, length},
        .access = ((request->access & (FILE_SYSTEM_READ_DATA | NT_GENERIC_ALL | generic_read)) ?
                    NAMED_PIPE_READ_ACCESS : 0) |
                  ((request->access & (FILE_SYSTEM_WRITE_DATA | FILE_SYSTEM_APPEND_DATA |
                                       NT_GENERIC_WRITE | NT_GENERIC_ALL)) ? NAMED_PIPE_WRITE_ACCESS : 0),
        .overlapped = !(request->options & (NT_FILE_SYNCHRONOUS_IO_ALERT | NT_FILE_SYNCHRONOUS_IO_NONALERT))
    };
    NamedPipeOpenReply opened = named_pipes_open(context, process, &opening);
    if (opened.status != ASYNC_STATUS_SUCCESS) {
        free(device);
        return opened.status;
    }
    *device = (PipeDevice){.process = process, .endpoint = opened.handle};
    *out_device = device;
    *out_action = FILE_SYSTEM_OPENED;
    return FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus dispatch_pipe(void *context, void *object, FileSystemOperation operation,
                                      const FileSystemRequest *request, FileSystemReply *reply)
{
    const PipeDevice *device = object;
    AsyncResult result;
    switch (operation) {
    case FILE_SYSTEM_OP_READ:
        result = named_pipes_read(context, device->process, device->endpoint,
                                  request->arguments.read.buffer, request->arguments.read.size);
        break;
    case FILE_SYSTEM_OP_WRITE:
        result = named_pipes_write(context, device->process, device->endpoint,
                                   request->arguments.write.buffer, request->arguments.write.size);
        break;
    default:
        return FILE_SYSTEM_INVALID_DEVICE_REQUEST;
    }
    reply->io.information = result.information;
    return result.status;
}

static void report_device_close(RuntimeContext *runtime, RuntimeStatus status, const char *message)
{
    if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND)
        (void)logging_write(runtime, message);
}

static void close_pipe(void *context, void *object)
{
    PipeDevice *device = object;
    RuntimeStatus status = named_pipes_close(context, device->process, device->endpoint);
    report_device_close(context, status, "wine_bridge: pipe endpoint close failed");
    free(device);
}

static FileSystemStatus open_afd(void *context, GuestProcess *process, const char *suffix,
                                 const FileSystemOpenRequest *request, void **out_device, uint64_t *out_action)
{
    (void)context;
    (void)suffix;
    FileSystemStatus status = validate_device_open(request);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    uint32_t process_id = processes_guest_process_id(process);
    if (!process_id)
        return FILE_SYSTEM_INVALID_PARAMETER;
    AfdDevice *device = calloc(1, sizeof(*device));
    if (!device)
        return FILE_SYSTEM_NO_MEMORY;
    device->process_id = process_id;
    *out_device = device;
    *out_action = FILE_SYSTEM_OPENED;
    return FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus network_status(RuntimeStatus status, NetworkError error)
{
    return error.ntstatus ? error.ntstatus : wine_bridge_runtime_to_ntstatus(status);
}

static FileSystemStatus dispatch_afd(void *context, void *object, FileSystemOperation operation,
                                     const FileSystemRequest *request, FileSystemReply *reply)
{
    AfdDevice *device = object;
    Networking *networking = networking_runtime(context);
    NetworkError error = {0};
    RuntimeStatus status;
    if (operation == FILE_SYSTEM_OP_CONTROL && request->arguments.control.code == WINE_BRIDGE_AFD_ATTACH_SOCKET) {
        if (device->socket.handle)
            return FILE_SYSTEM_NAME_COLLISION;
        NetworkSocketParameters parameters;
        if (!request->arguments.control.input || request->arguments.control.input_size != sizeof(parameters))
            return FILE_SYSTEM_INVALID_PARAMETER;
        memcpy(&parameters, request->arguments.control.input, sizeof(parameters));
        status = network_socket_open(networking, device->process_id, request->handle, &parameters,
                                     &device->socket, &error);
        return network_status(status, error);
    }
    if (!device->socket.handle)
        return FILE_SYSTEM_INVALID_HANDLE;
    size_t transferred = 0;
    switch (operation) {
    case FILE_SYSTEM_OP_READ:
        status = network_socket_receive(networking, device->socket, request->arguments.read.buffer,
                                        request->arguments.read.size, NULL, &transferred, &error);
        break;
    case FILE_SYSTEM_OP_WRITE:
        status = network_socket_send(networking, device->socket, request->arguments.write.buffer,
                                     request->arguments.write.size, NULL, &transferred, &error);
        break;
    default:
        return FILE_SYSTEM_INVALID_DEVICE_REQUEST;
    }
    reply->io.information = transferred;
    return network_status(status, error);
}

static void close_afd(void *context, void *object)
{
    AfdDevice *device = object;
    if (device->socket.handle) {
        RuntimeStatus status = network_socket_close(networking_runtime(context), device->socket);
        report_device_close(context, status, "wine_bridge: AFD socket close failed");
    }
    free(device);
}

static FileSystemStatus open_control_device(void *context, GuestProcess *process, const char *suffix,
                                            const FileSystemOpenRequest *request, void **out_device,
                                            uint64_t *out_action)
{
    (void)context;
    (void)process;
    if (*suffix)
        return FILE_SYSTEM_PATH_NOT_FOUND;
    FileSystemStatus status = validate_device_open(request);
    if (status == FILE_SYSTEM_SUCCESS) {
        *out_device = NULL;
        *out_action = FILE_SYSTEM_OPENED;
    }
    return status;
}

static void close_control_device(void *context, void *device)
{
    (void)context;
    (void)device;
}

static FileSystemStatus dispatch_nsi(void *context, void *device, FileSystemOperation operation,
                                     const FileSystemRequest *request, FileSystemReply *reply)
{
    (void)device;
    if (operation != FILE_SYSTEM_OP_CONTROL || request->arguments.control.code != WINE_BRIDGE_NSI_QUERY)
        return FILE_SYSTEM_INVALID_DEVICE_REQUEST;
    WineBridgeNsiQuery query;
    if (!request->arguments.control.input || request->arguments.control.input_size != sizeof(query))
        return FILE_SYSTEM_INVALID_PARAMETER;
    memcpy(&query, request->arguments.control.input, sizeof(query));
    static const size_t row_sizes[] = {
        [NETWORK_NSI_INTERFACES] = sizeof(NetworkInterface),
        [NETWORK_NSI_UNICAST] = sizeof(NetworkUnicast),
        [NETWORK_NSI_ROUTES] = sizeof(NetworkRoute)
    };
    if ((unsigned int)query.table >= sizeof(row_sizes) / sizeof(*row_sizes))
        return FILE_SYSTEM_INVALID_PARAMETER;
    size_t row_size = row_sizes[query.table];
    size_t count = 0;
    RuntimeStatus status = network_nsi_query(networking_runtime(context), query.table, query.family,
                                            query.interface_index, request->arguments.control.output,
                                            request->arguments.control.output_size / row_size, &count);
    if (count > SIZE_MAX / row_size)
        return FILE_SYSTEM_BUFFER_TOO_SMALL;
    reply->io.information = count * row_size;
    return wine_bridge_runtime_to_ntstatus(status);
}

static FileSystemStatus dispatch_hid(void *context, void *device, FileSystemOperation operation,
                                     const FileSystemRequest *request, FileSystemReply *reply)
{
    (void)device;
    if (operation != FILE_SYSTEM_OP_READ)
        return FILE_SYSTEM_INVALID_DEVICE_REQUEST;
    if (!request->arguments.read.buffer)
        return FILE_SYSTEM_INVALID_PARAMETER;
    WindowingGamepad state;
    if (request->arguments.read.size < sizeof(state))
        return FILE_SYSTEM_BUFFER_TOO_SMALL;
    RuntimeStatus status = windowing_get_gamepad(context, 0, &state);
    if (status == RUNTIME_STATUS_OK) {
        memcpy(request->arguments.read.buffer, &state, sizeof(state));
        reply->io.information = sizeof(state);
    }
    return wine_bridge_runtime_to_ntstatus(status);
}

static const DeviceRegistration devices[] = {
    {"\\Device\\NamedPipe", {open_pipe, dispatch_pipe, close_pipe}},
    {"\\Device\\Afd", {open_afd, dispatch_afd, close_afd}},
    {"\\Device\\Nsi", {open_control_device, dispatch_nsi, close_control_device}},
    {"\\Device\\CarafeHid", {open_control_device, dispatch_hid, close_control_device}}
};

_Static_assert(sizeof(devices) / sizeof(*devices) == WINE_BRIDGE_DEVICE_COUNT, "bridge device count");

FileSystemStatus wine_bridge_register_device(RuntimeContext *runtime, size_t index)
{
    return file_system_register_device(runtime, devices[index].path, &devices[index].operations, runtime);
}

FileSystemStatus wine_bridge_unregister_device(RuntimeContext *runtime, size_t index)
{
    return file_system_unregister_device(runtime, devices[index].path);
}
