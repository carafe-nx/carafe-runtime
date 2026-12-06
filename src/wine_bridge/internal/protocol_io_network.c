#include <stdlib.h>
#include <string.h>

#include "protocol_io_internal.h"

enum {
    WIRE_AFD_BIND = 0x00012003,
    WIRE_AFD_LISTEN = 0x0001200b,
    WIRE_AFD_GETSOCKNAME = 0x0001202f,
    WIRE_AFD_GET_EVENTS = 0x0001208b,
    WIRE_AFD_WINE_CREATE = 0x00120320,
    WIRE_AFD_WINE_GETPEERNAME = 0x00120360,
    WIRE_SOCKET_FLAG_OVERLAPPED = 1,
    WIRE_NSI_MODULE_GUID = 1,
    WIRE_NSI_INDEX_LUID_TABLE = 2,
    WIRE_NSI_STATIC_PARAMETER = 2,
};

#define WIRE_STATUS_OBJECT_NAME_NOT_FOUND UINT32_C(0xc0000034)
#define WIRE_STATUS_BUFFER_OVERFLOW UINT32_C(0x80000005)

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

_Static_assert(sizeof(WireAfdCreate) == 16, "AFD create wire size");
_Static_assert(sizeof(WireAfdEvents) == 56, "AFD events wire size");
_Static_assert(sizeof(WireNsiModule) == 24, "NSI module wire size");
_Static_assert(sizeof(WireNsiEnumerate) == 56, "NSI enumerate wire size");
_Static_assert(sizeof(WireNsiGetAll) == 52, "NSI get-all wire size");
_Static_assert(sizeof(WireNsiGetParameter) == 48, "NSI get-parameter wire size");

WineBridgeNtStatus wire_io_afd_events(WireFrame *frame, const WireHandle *handle, bool ioctl)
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

WineBridgeNtStatus wire_io_afd_ioctl(WireFrame *frame, const WireHandle *handle)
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
        return wire_io_afd_events(frame, handle, true);
    default: return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    }
}

WineBridgeNtStatus wire_io_socket_io(WireFrame *frame, bool writing)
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

WineBridgeNtStatus wire_io_nsi_enumerate(WireFrame *frame)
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

WineBridgeNtStatus wire_io_nsi_get_index(WireFrame *frame, bool parameter)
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
