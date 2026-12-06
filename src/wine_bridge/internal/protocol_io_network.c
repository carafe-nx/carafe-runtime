#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include <time.h>

#include "protocol_io_internal.h"

enum {
    WIRE_AFD_BIND = 0x00012003,
    WIRE_AFD_LISTEN = 0x0001200b,
    WIRE_AFD_POLL = 0x00012024,
    WIRE_AFD_GETSOCKNAME = 0x0001202f,
    WIRE_AFD_EVENT_SELECT = 0x00012087,
    WIRE_AFD_GET_EVENTS = 0x0001208b,
    WIRE_AFD_WINE_CREATE = 0x00120320,
    WIRE_AFD_WINE_ACCEPT = 0x00120324,
    WIRE_AFD_WINE_ACCEPT_INTO = 0x00120328,
    WIRE_AFD_WINE_CONNECT = 0x0012032c,
    WIRE_AFD_WINE_FIONBIO = 0x00120344,
    WIRE_AFD_WINE_FIONREAD = 0x0012034c,
    WIRE_AFD_WINE_GETPEERNAME = 0x00120360,
    WIRE_AFD_WINE_GET_SO_REUSEADDR = 0x001203a4,
    WIRE_AFD_WINE_SET_SO_REUSEADDR = 0x001203a8,
    WIRE_SOCKET_FLAG_OVERLAPPED = 1,
    WIRE_NSI_MODULE_GUID = 1,
    WIRE_NSI_INDEX_LUID_TABLE = 2,
    WIRE_NSI_STATIC_PARAMETER = 2,
    WIRE_AFD_POLL_SHORT_ENTRY = 12,
    WIRE_AFD_POLL_LIMIT = 1024,
    WIRE_AFD_ALL_EVENTS = (1u << NETWORK_AFD_STATUS_COUNT) - 1,
    WIRE_AFD_WAIT_SLICE_NS = 10000000,
    WIRE_AFD_NS_PER_SECOND = 1000000000,
    WIRE_SOCKET_IO_FORCE_ASYNC = 1,
    WIRE_EVENT_MODIFY_STATE = 2,
};

#define WIRE_STATUS_OBJECT_NAME_NOT_FOUND UINT32_C(0xc0000034)
#define WIRE_STATUS_BUFFER_OVERFLOW UINT32_C(0x80000005)
#define WIRE_STATUS_DEVICE_NOT_READY UINT32_C(0xc00000a3)
#define WIRE_STATUS_CONNECTION_ABORTED UINT32_C(0xc0000241)
#define WIRE_AFD_CONNECT_ERROR_STATUS_INDEX 8

static pthread_mutex_t afd_submit_lock = PTHREAD_MUTEX_INITIALIZER;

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

typedef struct WireAfdConnect {
    int32_t address_size, synchronous;
} WireAfdConnect;

typedef struct WireAfdAcceptInto {
    uint32_t target, receive_size, local_size;
} WireAfdAcceptInto;

typedef struct WireAfdPollHeader {
    int64_t timeout;
    uint32_t count;
    uint8_t exclusive, padding[3];
} WireAfdPollHeader;

typedef struct WireAfdPollEntry {
    uint64_t socket;
    uint32_t events, status;
} WireAfdPollEntry;

typedef struct WireAfdPollSocket {
    NetworkSocketKey key;
    WireAfdPollEntry entry;
} WireAfdPollSocket;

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
_Static_assert(sizeof(WireAfdConnect) == 8, "AFD connect wire size");
_Static_assert(sizeof(WireAfdAcceptInto) == 12, "AFD accept into wire size");
_Static_assert(sizeof(WireAfdPollHeader) == 16 && sizeof(WireAfdPollEntry) == 16, "AFD poll wire size");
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

static WineBridgeNtStatus attach_afd_socket(WireFrame *frame, const WireHandle *handle,
                                          const NetworkSocketParameters *parameters)
{
    const FileSystemRequest request = {.handle = handle->native, .arguments.control = {
        .code = WINE_BRIDGE_AFD_ATTACH_SOCKET, .input = parameters, .input_size = sizeof(*parameters)
    }};
    FileSystemReply output;
    return file_system_execute(frame->connection->runtime, frame->connection->process, FILE_SYSTEM_OP_CONTROL,
                               &request, &output);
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
    return attach_afd_socket(frame, handle, &parameters);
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

static WineBridgeNtStatus afd_wait_slice(WireFrame *frame, uint64_t nanoseconds)
{
    uint32_t exit_code;
    RuntimeStatus runnable = processes_guest_thread_wait_until_runnable(frame->connection->runtime,
                                                                        frame->connection->thread_id, &exit_code);
    if (runnable != RUNTIME_STATUS_OK)
        return runnable == RUNTIME_STATUS_PERMISSION_DENIED ? ASYNC_STATUS_CANCELLED : wire_status(runnable);
    struct timespec delay = {.tv_nsec = (long)(nanoseconds < WIRE_AFD_WAIT_SLICE_NS ? nanoseconds :
                                                                                      WIRE_AFD_WAIT_SLICE_NS)};
    if (nanosleep(&delay, NULL) && errno != EINTR)
        return WINE_BRIDGE_STATUS_IO_DEVICE_ERROR;
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static WineBridgeNtStatus afd_wait_connect(WireFrame *frame, Networking *networking, NetworkSocketKey key)
{
    for (;;) {
        NetworkAfdEvents events;
        NetworkError error = {0};
        RuntimeStatus status = network_socket_poll(networking, key, NETWORK_AFD_CONNECT, &events, &error);
        if (status != RUNTIME_STATUS_OK)
            return error.ntstatus ? error.ntstatus : wire_status(status);
        if (events.events & NETWORK_AFD_CONNECT_ERROR)
            return events.statuses[WIRE_AFD_CONNECT_ERROR_STATUS_INDEX];
        if (events.events & NETWORK_AFD_CONNECT)
            return WINE_BRIDGE_STATUS_SUCCESS;
        if (events.events & (NETWORK_AFD_RESET | NETWORK_AFD_HUP | NETWORK_AFD_CLOSE))
            return WIRE_STATUS_CONNECTION_ABORTED;
        WineBridgeNtStatus wait = afd_wait_slice(frame, WIRE_AFD_WAIT_SLICE_NS);
        if (wait != WINE_BRIDGE_STATUS_SUCCESS)
            return wait;
    }
}

static WineBridgeNtStatus afd_queue_connect(WireFrame *frame, Networking *networking, NetworkSocketKey key,
                                            const void *initial_data, size_t initial_size)
{
    AsyncRegistration registration;
    RuntimeStatus status = wire_registration(frame, frame->input.ioctl.async, WIRE_HANDLE_AFD, &registration);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (pthread_mutex_lock(&afd_submit_lock))
        return WINE_BRIDGE_STATUS_UNSUCCESSFUL;
    status = network_socket_stage_connect(networking, key, registration.thread_id, registration.user,
                                          initial_data, initial_size);
    if (status != RUNTIME_STATUS_OK) {
        pthread_mutex_unlock(&afd_submit_lock);
        return wire_status(status);
    }
    AsyncSubmission submission = {0};
    registration.direction = ASYNC_WRITE;
    registration.count = NETWORK_SOCKET_ASYNC_CONNECT;
    status = wire_submit_async(frame, &registration, &submission);
    RuntimeStatus attached = network_socket_attach_connect(networking, key, registration.user,
        status == RUNTIME_STATUS_OK && submission.result.status == ASYNC_STATUS_PENDING ? submission.id : 0);
    pthread_mutex_unlock(&afd_submit_lock);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (attached != RUNTIME_STATUS_OK && attached != RUNTIME_STATUS_NOT_FOUND)
        return wire_status(attached);
    return submission.result.status;
}

static WineBridgeNtStatus afd_connect(WireFrame *frame, Networking *networking, NetworkSocketKey key)
{
    WireAfdConnect input;
    if (frame->data.size < sizeof(input))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    memcpy(&input, frame->data.data, sizeof(input));
    if (input.address_size <= 0 || (size_t)input.address_size > frame->data.size - sizeof(input))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    const unsigned char *address = (const unsigned char *)frame->data.data + sizeof(input);
    size_t initial_size = frame->data.size - sizeof(input) - (size_t)input.address_size;
    if (input.synchronous && initial_size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    NetworkAddress destination;
    RuntimeStatus status = network_sockaddr_decode_windows(address, (size_t)input.address_size, &destination);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    bool nonblocking;
    status = network_socket_settings(networking, key, NULL, &nonblocking);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    NetworkError error = {0};
    status = network_socket_command(networking, key, NETWORK_SOCKET_CONNECT, &destination, 0, &error);
    WineBridgeNtStatus answer = error.ntstatus ? error.ntstatus : wire_status(status);
    if (!input.synchronous && (answer == WINE_BRIDGE_STATUS_SUCCESS || answer == WIRE_STATUS_DEVICE_NOT_READY))
        return afd_queue_connect(frame, networking, key, address + input.address_size, initial_size);
    if (answer == WIRE_STATUS_DEVICE_NOT_READY && !nonblocking)
        return afd_wait_connect(frame, networking, key);
    return answer;
}

static WineBridgeNtStatus afd_accept_transport(WireFrame *frame, Networking *networking,
                                               NetworkSocketKey listener, NetworkSocketKey target, bool wait)
{
    for (;;) {
        NetworkError error = {0};
        RuntimeStatus status = network_socket_accept_into(networking, listener, target, &error);
        WineBridgeNtStatus answer = error.ntstatus ? error.ntstatus : wire_status(status);
        if (!wait || answer != WIRE_STATUS_DEVICE_NOT_READY)
            return answer;
        answer = afd_wait_slice(frame, WIRE_AFD_WAIT_SLICE_NS);
        if (answer != WINE_BRIDGE_STATUS_SUCCESS)
            return answer;
    }
}

static WineBridgeNtStatus afd_close_new_socket(WireFrame *frame, uint32_t cookie, WineBridgeNtStatus result)
{
    WireHandle handle;
    RuntimeStatus status = wire_remove(frame, cookie, WIRE_HANDLE_AFD, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    const FileSystemRequest request = {.handle = handle.native};
    FileSystemReply output;
    WineBridgeNtStatus closed = file_system_execute(frame->connection->runtime, frame->connection->process,
                                                     FILE_SYSTEM_OP_CLOSE, &request, &output);
    return closed == WINE_BRIDGE_STATUS_SUCCESS ? result : closed;
}

static WineBridgeNtStatus afd_accept(WireFrame *frame, const WireHandle *listener, Networking *networking,
                                    NetworkSocketKey key)
{
    if (frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    uint32_t cookie;
    if (frame->reply->capacity < sizeof(cookie))
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    NetworkSocketParameters parameters;
    bool nonblocking;
    RuntimeStatus status = network_socket_settings(networking, key, &parameters, &nonblocking);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WineBridgeNtStatus answer = wire_io_open_wire_path(frame, "\\Device\\Afd\\Endpoint", listener->access,
        FILE_SYSTEM_SHARE_READ | FILE_SYSTEM_SHARE_WRITE, listener->options, FILE_SYSTEM_OPEN_EXISTING, 0, &cookie);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    WireHandle handle;
    status = wire_lookup(frame, cookie, WIRE_HANDLE_AFD, &handle);
    NetworkSocketKey target;
    answer = status == RUNTIME_STATUS_OK ? attach_afd_socket(frame, &handle, &parameters) : wire_status(status);
    if (answer == WINE_BRIDGE_STATUS_SUCCESS)
        answer = wire_status(network_socket_lookup(networking, wire_pid(frame), handle.native, &target));
    if (answer == WINE_BRIDGE_STATUS_SUCCESS && nonblocking)
        answer = wire_status(network_socket_set_nonblocking(networking, target, true));
    if (answer == WINE_BRIDGE_STATUS_SUCCESS)
        answer = afd_accept_transport(frame, networking, key, target, !nonblocking);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return afd_close_new_socket(frame, cookie, answer);
    memcpy(frame->reply->data, &cookie, sizeof(cookie));
    frame->reply->size = sizeof(cookie);
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static WineBridgeNtStatus afd_accept_address(const NetworkAddress *address, unsigned char *output, size_t capacity)
{
    size_t written;
    RuntimeStatus status = network_sockaddr_encode_windows(address, output + sizeof(uint32_t),
                                                            capacity - sizeof(uint32_t), &written);
    if (status == RUNTIME_STATUS_OK) {
        uint32_t length = (uint32_t)written;
        memcpy(output, &length, sizeof(length));
    }
    return wire_status(status);
}

static WineBridgeNtStatus afd_accept_into(WireFrame *frame, Networking *networking, NetworkSocketKey key)
{
    WireAfdAcceptInto input;
    if (frame->data.size != sizeof(input))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    memcpy(&input, frame->data.data, sizeof(input));
    NetworkSocketParameters parameters;
    RuntimeStatus status = network_socket_settings(networking, key, &parameters, NULL);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    size_t address_size = sizeof(uint32_t) + (parameters.family == NETWORK_FAMILY_IPV4 ?
                                               NETWORK_IPV4_SOCKADDR_SIZE : NETWORK_IPV6_SOCKADDR_SIZE);
    uint64_t address_offset = (uint64_t)input.receive_size + input.local_size;
    if ((input.local_size && input.local_size < address_size) || address_offset > frame->reply->capacity ||
        frame->reply->capacity - address_offset < address_size)
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    WireHandle handle;
    status = wire_lookup(frame, input.target, WIRE_HANDLE_AFD, &handle);
    NetworkSocketKey target;
    if (status == RUNTIME_STATUS_OK)
        status = network_socket_lookup(networking, wire_pid(frame), handle.native, &target);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    AsyncRegistration registration;
    status = wire_registration(frame, frame->input.ioctl.async, WIRE_HANDLE_AFD, &registration);
    if (status != RUNTIME_STATUS_OK || !registration.user)
        return status == RUNTIME_STATUS_OK ? WINE_BRIDGE_STATUS_INVALID_PARAMETER : wire_status(status);
    NetworkDeferredAccept accept = {.target = target, .thread_id = registration.thread_id, .user = registration.user,
                                    .receive_size = input.receive_size, .local_size = input.local_size};
    if (pthread_mutex_lock(&afd_submit_lock))
        return WINE_BRIDGE_STATUS_UNSUCCESSFUL;
    status = network_socket_stage_accept(networking, key, &accept);
    if (status != RUNTIME_STATUS_OK) {
        pthread_mutex_unlock(&afd_submit_lock);
        return wire_status(status);
    }
    AsyncSubmission submission = {0};
    registration.direction = ASYNC_READ;
    registration.count = NETWORK_SOCKET_ASYNC_ACCEPT;
    status = wire_submit_async(frame, &registration, &submission);
    RuntimeStatus attached = network_socket_attach_accept(networking, key, &accept,
        status == RUNTIME_STATUS_OK && submission.result.status == ASYNC_STATUS_PENDING ? submission.id : 0);
    pthread_mutex_unlock(&afd_submit_lock);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (attached != RUNTIME_STATUS_OK && attached != RUNTIME_STATUS_NOT_FOUND)
        return wire_status(attached);
    return submission.result.status;
}

WineBridgeNtStatus wire_io_get_result(WireFrame *frame)
{
    WineBridgeConnection *connection = frame->connection;
    const AsyncOperation *operation = &connection->async_apc_operation;
    const AsyncRegistration *registration = &operation->registration;
    if (registration->count != NETWORK_SOCKET_ASYNC_ACCEPT && registration->count != NETWORK_SOCKET_ASYNC_CONNECT)
        return wire_io_get_async_result(frame);
    if (!operation->id || connection->async_read_delivered || registration->user != frame->input.get_async_result.user_arg)
        return WINE_BRIDGE_STATUS_INVALID_HANDLE;
    Networking *networking = networking_runtime(connection->runtime);
    NetworkSocketKey key;
    RuntimeStatus status = network_socket_lookup(networking, wire_pid(frame), registration->handle, &key);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (registration->count == NETWORK_SOCKET_ASYNC_CONNECT) {
        uint32_t result;
        status = network_socket_connect_result(networking, key, operation->id, &result);
        connection->async_read_delivered = status == RUNTIME_STATUS_OK;
        return status == RUNTIME_STATUS_OK ? result : wire_status(status);
    }
    unsigned char *output = frame->reply->data;
    if (frame->reply->capacity)
        memset(output, 0, frame->reply->capacity);
    NetworkAcceptOutput accepted;
    status = network_socket_accept_result(networking, key, operation->id, output, frame->reply->capacity, &accepted);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    connection->async_read_delivered = true;
    if (accepted.status)
        return accepted.status;
    size_t address_size = sizeof(uint32_t) + (accepted.peer.family == NETWORK_FAMILY_IPV4 ?
                                               NETWORK_IPV4_SOCKADDR_SIZE : NETWORK_IPV6_SOCKADDR_SIZE);
    uint64_t address_offset = (uint64_t)accepted.receive_size + accepted.local_size;
    if ((accepted.local_size && accepted.local_size < address_size) || address_offset > frame->reply->capacity ||
        frame->reply->capacity - address_offset < address_size)
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    WineBridgeNtStatus answer = WINE_BRIDGE_STATUS_SUCCESS;
    if (accepted.local_size)
        answer = afd_accept_address(&accepted.local, output + accepted.receive_size, accepted.local_size);
    if (answer == WINE_BRIDGE_STATUS_SUCCESS)
        answer = afd_accept_address(&accepted.peer, output + address_offset, frame->reply->capacity - address_offset);
    if (answer == WINE_BRIDGE_STATUS_SUCCESS)
        frame->reply->size = frame->reply->capacity;
    return answer;
}

static WineBridgeNtStatus resolve_afd_socket(WireFrame *frame, Networking *networking, uint32_t cookie,
                                              NetworkSocketKey *out_key)
{
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_AFD, &handle);
    if (status == RUNTIME_STATUS_OK)
        status = network_socket_lookup(networking, wire_pid(frame), handle.native, out_key);
    return wire_status(status);
}

static void pack_poll_entry(unsigned char *output, size_t entry_size, const WireAfdPollEntry *entry)
{
    size_t handle_size = entry_size - sizeof(entry->events) - sizeof(entry->status);
    memcpy(output, &entry->socket, handle_size);
    memcpy(output + handle_size, &entry->events, sizeof(entry->events));
    memcpy(output + handle_size + sizeof(entry->events), &entry->status, sizeof(entry->status));
}

static void unpack_poll_entry(WireAfdPollEntry *entry, const unsigned char *input, size_t entry_size)
{
    size_t handle_size = entry_size - sizeof(entry->events) - sizeof(entry->status);
    memcpy(&entry->socket, input, handle_size);
    memcpy(&entry->events, input + handle_size, sizeof(entry->events));
}

static WineBridgeNtStatus sample_poll_sockets(WireFrame *frame, Networking *networking,
                                              const WireAfdPollSocket *sockets, uint32_t count, size_t entry_size,
                                              uint32_t *out_count)
{
    unsigned char *output = (unsigned char *)frame->reply->data + sizeof(WireAfdPollHeader);
    *out_count = 0;
    for (uint32_t index = 0; index < count; ++index) {
        WireAfdPollEntry entry = sockets[index].entry;
        NetworkAfdEvents events;
        NetworkError error = {0};
        RuntimeStatus status = sockets[index].key.handle ?
            network_socket_poll(networking, sockets[index].key, entry.events & WIRE_AFD_ALL_EVENTS, &events,
                                &error) : RUNTIME_STATUS_NOT_FOUND;
        if (status == RUNTIME_STATUS_NOT_FOUND) {
            entry.events = NETWORK_AFD_CLOSE;
            entry.status = WINE_BRIDGE_STATUS_INVALID_HANDLE;
        } else if (status == RUNTIME_STATUS_OK) {
            entry.events = events.events;
            for (size_t bit = 0; bit < NETWORK_AFD_STATUS_COUNT && !entry.status; ++bit)
                entry.status = events.statuses[bit];
        } else {
            return error.ntstatus ? error.ntstatus : wire_status(status);
        }
        if (entry.events) {
            pack_poll_entry(output + *out_count * entry_size, entry_size, &entry);
            ++*out_count;
        }
    }
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static uint64_t afd_monotonic_ns(void)
{
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time))
        return UINT64_MAX;
    return (uint64_t)time.tv_sec * WIRE_AFD_NS_PER_SECOND + (uint64_t)time.tv_nsec;
}

static WineBridgeNtStatus afd_poll(WireFrame *frame, Networking *networking)
{
    WireAfdPollHeader input;
    if (frame->data.size < sizeof(input))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    memcpy(&input, frame->data.data, sizeof(input));
    size_t input_size = frame->data.size - sizeof(input);
    size_t entry_size = sizeof(WireAfdPollEntry);
    if (input_size == (uint64_t)input.count * WIRE_AFD_POLL_SHORT_ENTRY ||
        (input_size % entry_size && input_size % WIRE_AFD_POLL_SHORT_ENTRY == 0))
        entry_size = WIRE_AFD_POLL_SHORT_ENTRY;
    if (!input.count || input.count > WIRE_AFD_POLL_LIMIT || input_size % entry_size || input.count > input_size / entry_size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    if (frame->reply->capacity < sizeof(input) + input.count * entry_size)
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    uint64_t timeout;
    RuntimeStatus status = wire_timeout(input.timeout, false, &timeout);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WireAfdPollSocket *sockets = calloc(input.count, sizeof(*sockets));
    if (!sockets)
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    const unsigned char *entries = (const unsigned char *)frame->data.data + sizeof(input);
    for (uint32_t index = 0; index < input.count; ++index) {
        WireAfdPollSocket *socket = &sockets[index];
        unpack_poll_entry(&socket->entry, entries + index * entry_size, entry_size);
        if (socket->entry.socket <= UINT32_MAX) {
            WineBridgeNtStatus found = resolve_afd_socket(frame, networking, (uint32_t)socket->entry.socket, &socket->key);
            if (found != WINE_BRIDGE_STATUS_SUCCESS && found != WINE_BRIDGE_STATUS_INVALID_HANDLE) {
                free(sockets);
                return found;
            }
        }
    }
    uint64_t start = afd_monotonic_ns();
    uint32_t ready;
    WineBridgeNtStatus answer;
    for (;;) {
        answer = sample_poll_sockets(frame, networking, sockets, input.count, entry_size, &ready);
        if (answer != WINE_BRIDGE_STATUS_SUCCESS || ready || !timeout)
            break;
        uint64_t now = afd_monotonic_ns();
        if (now == UINT64_MAX || start == UINT64_MAX) {
            answer = WINE_BRIDGE_STATUS_IO_DEVICE_ERROR;
            break;
        }
        uint64_t elapsed = now - start;
        if (elapsed >= timeout)
            break;
        answer = afd_wait_slice(frame, timeout - elapsed);
        if (answer != WINE_BRIDGE_STATUS_SUCCESS)
            break;
    }
    free(sockets);
    if (answer == WINE_BRIDGE_STATUS_SUCCESS) {
        input.count = ready;
        memcpy(frame->reply->data, &input, sizeof(input));
        frame->reply->size = sizeof(input) + ready * entry_size;
    }
    return answer;
}

static WineBridgeNtStatus afd_select_event(WireFrame *frame, Networking *networking, NetworkSocketKey key)
{
    enum { EVENT_SELECT32_SIZE = 8, EVENT_SELECT64_SIZE = 16 };
    size_t handle_size;
    switch (frame->data.size) {
    case EVENT_SELECT32_SIZE: handle_size = sizeof(uint32_t); break;
    case EVENT_SELECT64_SIZE: handle_size = sizeof(uint64_t); break;
    default: return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    }
    uint64_t event_cookie = 0;
    uint32_t mask;
    memcpy(&event_cookie, frame->data.data, handle_size);
    memcpy(&mask, (const unsigned char *)frame->data.data + handle_size, sizeof(mask));
    if (event_cookie > UINT32_MAX)
        return WINE_BRIDGE_STATUS_INVALID_HANDLE;
    ServerObject *event = NULL;
    if (event_cookie && mask) {
        WireHandle handle;
        RuntimeStatus status = wire_lookup(frame, (uint32_t)event_cookie, WIRE_HANDLE_WAITABLE, &handle);
        if (status == RUNTIME_STATUS_OK)
            status = processes_handle_lookup(frame->connection->runtime, wire_pid(frame), handle.native,
                                             WIRE_EVENT_MODIFY_STATE, &event);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
    }
    RuntimeStatus status = network_socket_select_events(networking, key, mask, event);
    server_object_release(event);
    return wire_status(status);
}

static WineBridgeNtStatus afd_reuse_address(WireFrame *frame, Networking *networking, NetworkSocketKey key,
                                           bool writing)
{
    uint32_t value = 0;
    if (writing) {
        if (frame->data.size < sizeof(value))
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        memcpy(&value, frame->data.data, sizeof(value));
    } else if (frame->reply->capacity < sizeof(value)) {
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    }
    bool enabled = value != 0;
    NetworkError error = {0};
    RuntimeStatus status = network_socket_boolean_option(networking, key, NETWORK_SOCKET_REUSE_ADDRESS, writing,
                                                         &enabled, &error);
    if (status != RUNTIME_STATUS_OK)
        return error.ntstatus ? error.ntstatus : wire_status(status);
    if (!writing) {
        value = enabled;
        memcpy(frame->reply->data, &value, sizeof(value));
        frame->reply->size = sizeof(value);
    }
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static WineBridgeNtStatus afd_readable_bytes(WireFrame *frame, Networking *networking, NetworkSocketKey key)
{
    uint32_t size;
    if (frame->reply->capacity < sizeof(size))
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    NetworkError error = {0};
    RuntimeStatus status = network_socket_readable_bytes(networking, key, &size, &error);
    if (status != RUNTIME_STATUS_OK)
        return error.ntstatus ? error.ntstatus : wire_status(status);
    memcpy(frame->reply->data, &size, sizeof(size));
    frame->reply->size = sizeof(size);
    return WINE_BRIDGE_STATUS_SUCCESS;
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
    default: break;
    }
    Networking *networking = networking_runtime(frame->connection->runtime);
    if (frame->input.ioctl.code == WIRE_AFD_POLL)
        return afd_poll(frame, networking);
    NetworkSocketKey key;
    RuntimeStatus status = network_socket_lookup(networking, wire_pid(frame), handle->native, &key);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    switch (frame->input.ioctl.code) {
    case WIRE_AFD_WINE_CONNECT: return afd_connect(frame, networking, key);
    case WIRE_AFD_WINE_FIONREAD: return afd_readable_bytes(frame, networking, key);
    case WIRE_AFD_WINE_GET_SO_REUSEADDR: return afd_reuse_address(frame, networking, key, false);
    case WIRE_AFD_WINE_SET_SO_REUSEADDR: return afd_reuse_address(frame, networking, key, true);
    case WIRE_AFD_WINE_ACCEPT: return afd_accept(frame, handle, networking, key);
    case WIRE_AFD_WINE_ACCEPT_INTO: return afd_accept_into(frame, networking, key);
    case WIRE_AFD_EVENT_SELECT: return afd_select_event(frame, networking, key);
    case WIRE_AFD_WINE_FIONBIO: {
        uint32_t blocking_mode;
        if (frame->data.size != sizeof(blocking_mode))
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        memcpy(&blocking_mode, frame->data.data, sizeof(blocking_mode));
        return wire_status(network_socket_set_nonblocking(networking, key, blocking_mode != 0));
    }
    default: return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    }
}

WineBridgeNtStatus wire_io_socket_io(WireFrame *frame, bool writing)
{
    const WireAsyncData *data = writing ? &frame->input.send_socket.async : &frame->input.recv_socket.async;
    if ((writing && (frame->input.send_socket.flags & ~WIRE_SOCKET_IO_FORCE_ASYNC)) ||
        (!writing && frame->input.recv_socket.oob))
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, data->handle, WIRE_HANDLE_AFD, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    AsyncRegistration registration;
    status = wire_registration(frame, *data, WIRE_HANDLE_AFD, &registration);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    Networking *networking = networking_runtime(frame->connection->runtime);
    NetworkSocketKey key;
    status = network_socket_lookup(networking, wire_pid(frame), handle.native, &key);
    bool nonblocking = false;
    if (status == RUNTIME_STATUS_OK)
        status = network_socket_settings(networking, key, NULL, &nonblocking);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    bool force_async = writing ? (frame->input.send_socket.flags & WIRE_SOCKET_IO_FORCE_ASYNC) != 0 :
                                  frame->input.recv_socket.force_async != 0;
    if (nonblocking && !force_async) {
        uint32_t interest = writing ? NETWORK_AFD_WRITE : NETWORK_AFD_READ;
        NetworkAfdEvents ready;
        NetworkError error = {0};
        status = network_socket_poll(networking, key, interest, &ready, &error);
        if (status != RUNTIME_STATUS_OK)
            return error.ntstatus ? error.ntstatus : wire_status(status);
        if (!ready.events)
            return WIRE_STATUS_DEVICE_NOT_READY;
    }
    uint32_t wait = 0;
    AsyncSubmission submission;
    registration.direction = writing ? ASYNC_WRITE : ASYNC_READ;
    registration.count = NETWORK_SOCKET_ASYNC_DEFER;
    status = wire_submit_pipe_io(frame, &registration, !force_async, &wait, &submission);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (submission.id) {
        status = network_socket_track_operation(networking, key, writing, submission.id);
        if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND)
            return wire_status(status);
    }
    if (writing) {
        frame->output.send_socket.wait = wait;
        frame->output.send_socket.options = handle.options;
        frame->output.send_socket.nonblocking = nonblocking;
    } else {
        frame->output.recv_socket.wait = wait;
        frame->output.recv_socket.options = handle.options;
        frame->output.recv_socket.nonblocking = nonblocking;
    }
    return submission.result.status;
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
