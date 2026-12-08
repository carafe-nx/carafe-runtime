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
    WIRE_AFD_GET_INFO = 0x00120368,
    WIRE_AFD_SHUTDOWN = 0x00120330,
    WIRE_AFD_GET_SO_BROADCAST = 0x00120370,
    WIRE_AFD_SET_SO_BROADCAST = 0x00120374,
    WIRE_AFD_GET_SO_ERROR = 0x00120378,
    WIRE_AFD_GET_SO_KEEPALIVE = 0x0012037c,
    WIRE_AFD_SET_SO_KEEPALIVE = 0x00120380,
    WIRE_AFD_SET_SO_LINGER = 0x00120388,
    WIRE_AFD_GET_SO_OOBINLINE = 0x0012038c,
    WIRE_AFD_SET_SO_OOBINLINE = 0x00120390,
    WIRE_AFD_SET_SO_RCVBUF = 0x00120394,
    WIRE_AFD_GET_SO_RCVBUF = 0x00120398,
    WIRE_AFD_SET_SO_SNDBUF = 0x001203ac,
    WIRE_AFD_GET_SO_SNDBUF = 0x001203b0,
    WIRE_AFD_SET_IP_HDRINCL = 0x001203dc,
    WIRE_AFD_GET_IPV6_V6ONLY = 0x0012045c,
    WIRE_AFD_SET_IPV6_V6ONLY = 0x00120460,
    WIRE_AFD_GET_TCP_NODELAY = 0x00120470,
    WIRE_AFD_SET_TCP_NODELAY = 0x00120474,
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
        .ipv6_only = input.family == NETWORK_FAMILY_IPV6, .overlapped = (input.flags & WIRE_SOCKET_FLAG_OVERLAPPED) != 0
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
                                               NetworkSocketKey listener, bool wait, NetworkAcceptedSocket **accepted)
{
    for (;;) {
        NetworkError error = {0};
        RuntimeStatus status = network_socket_take_accepted(networking, listener, accepted, &error);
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
    bool nonblocking;
    RuntimeStatus status = network_socket_settings(networking, key, NULL, &nonblocking);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    NetworkAcceptedSocket *accepted = NULL;
    WineBridgeNtStatus answer = afd_accept_transport(frame, networking, key, !nonblocking, &accepted);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    answer = wire_io_open_wire_path(frame, "\\Device\\Afd\\Endpoint", listener->access,
        FILE_SYSTEM_SHARE_READ | FILE_SYSTEM_SHARE_WRITE, listener->options, FILE_SYSTEM_OPEN_EXISTING, 0, &cookie);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS) {
        status = network_socket_discard_accepted(accepted);
        return status == RUNTIME_STATUS_OK ? answer : wire_status(status);
    }
    WireHandle handle;
    status = wire_lookup(frame, cookie, WIRE_HANDLE_AFD, &handle);
    if (status != RUNTIME_STATUS_OK) {
        RuntimeStatus closed = network_socket_discard_accepted(accepted);
        return afd_close_new_socket(frame, cookie, wire_status(closed == RUNTIME_STATUS_OK ? status : closed));
    }
    NetworkSocketKey target;
    status = network_socket_install_accepted(accepted, handle.native, &target);
    if (status != RUNTIME_STATUS_OK)
        return afd_close_new_socket(frame, cookie, wire_status(status));
    const FileSystemRequest attach = {.handle = handle.native,
        .arguments.control.code = WINE_BRIDGE_AFD_ATTACH_ACCEPTED_SOCKET};
    FileSystemReply attached;
    answer = file_system_execute(frame->connection->runtime, frame->connection->process,
                                 FILE_SYSTEM_OP_CONTROL, &attach, &attached);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS) {
        status = network_socket_close(networking, target);
        if (status != RUNTIME_STATUS_OK)
            answer = wire_status(status);
        return afd_close_new_socket(frame, cookie, answer);
    }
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

static WineBridgeNtStatus afd_integer_option(WireFrame *frame, Networking *networking, NetworkSocketKey key,
                                             NetworkSocketOption option, bool writing)
{
    int value = 0;
    if (writing) {
        if (frame->data.size < sizeof(value))
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        memcpy(&value, frame->data.data, sizeof(value));
    } else if (frame->reply->capacity < sizeof(value)) {
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    }
    NetworkError error = {0};
    RuntimeStatus status = network_socket_integer_option(networking, key, option, writing, &value, &error);
    if (status == RUNTIME_STATUS_OK && !writing) {
        memcpy(frame->reply->data, &value, sizeof(value));
        frame->reply->size = sizeof(value);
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
    case WIRE_AFD_GET_INFO: {
        NetworkSocketParameters parameters;
        status = network_socket_settings(networking, key, &parameters, NULL);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
        int32_t info[] = {parameters.family, parameters.type, parameters.protocol};
        if (frame->reply->capacity < sizeof(info))
            return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
        memcpy(frame->reply->data, info, sizeof(info));
        frame->reply->size = sizeof(info);
        return WINE_BRIDGE_STATUS_SUCCESS;
    }
    case WIRE_AFD_SHUTDOWN:
        return afd_integer_option(frame, networking, key, NETWORK_SOCKET_SHUTDOWN, true);
    case WIRE_AFD_GET_SO_BROADCAST:
        return afd_integer_option(frame, networking, key, NETWORK_SOCKET_BROADCAST, false);
    case WIRE_AFD_SET_SO_BROADCAST:
        return afd_integer_option(frame, networking, key, NETWORK_SOCKET_BROADCAST, true);
    case WIRE_AFD_GET_SO_ERROR:
        return afd_integer_option(frame, networking, key, NETWORK_SOCKET_SOCKET_ERROR, false);
    case WIRE_AFD_GET_SO_KEEPALIVE:
        return afd_integer_option(frame, networking, key, NETWORK_SOCKET_KEEPALIVE, false);
    case WIRE_AFD_SET_SO_KEEPALIVE:
        return afd_integer_option(frame, networking, key, NETWORK_SOCKET_KEEPALIVE, true);
    case WIRE_AFD_SET_SO_LINGER:
        return afd_integer_option(frame, networking, key, NETWORK_SOCKET_LINGER, true);
    case WIRE_AFD_GET_SO_OOBINLINE:
        return afd_integer_option(frame, networking, key, NETWORK_SOCKET_OOBINLINE, false);
    case WIRE_AFD_SET_SO_OOBINLINE:
        return afd_integer_option(frame, networking, key, NETWORK_SOCKET_OOBINLINE, true);
    case WIRE_AFD_SET_SO_RCVBUF:
        return afd_integer_option(frame, networking, key, NETWORK_SOCKET_RECEIVE_BUFFER, true);
    case WIRE_AFD_GET_SO_RCVBUF:
        return afd_integer_option(frame, networking, key, NETWORK_SOCKET_RECEIVE_BUFFER, false);
    case WIRE_AFD_SET_SO_SNDBUF:
        return afd_integer_option(frame, networking, key, NETWORK_SOCKET_SEND_BUFFER, true);
    case WIRE_AFD_GET_SO_SNDBUF:
        return afd_integer_option(frame, networking, key, NETWORK_SOCKET_SEND_BUFFER, false);
    case WIRE_AFD_SET_IP_HDRINCL:
        return afd_integer_option(frame, networking, key, NETWORK_SOCKET_IP_HEADER_INCLUDED, true);
    case WIRE_AFD_GET_IPV6_V6ONLY:
        return afd_integer_option(frame, networking, key, NETWORK_SOCKET_IPV6_ONLY, false);
    case WIRE_AFD_SET_IPV6_V6ONLY:
        return afd_integer_option(frame, networking, key, NETWORK_SOCKET_IPV6_ONLY, true);
    case WIRE_AFD_GET_TCP_NODELAY:
        return afd_integer_option(frame, networking, key, NETWORK_SOCKET_NO_DELAY, false);
    case WIRE_AFD_SET_TCP_NODELAY:
        return afd_integer_option(frame, networking, key, NETWORK_SOCKET_NO_DELAY, true);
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
    bool direct = !(handle.options & WIRE_FILE_SYNCHRONOUS_IO);
    registration.count = direct ? 0 : NETWORK_SOCKET_ASYNC_DEFER;
    status = wire_submit_pipe_io(frame, &registration, !direct && !force_async, &wait, &submission);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (submission.result.status == ASYNC_STATUS_ALERTED) {
        WireHandle operation = {.kind = WIRE_HANDLE_DIRECT_ASYNC, .native = submission.id};
        status = wire_publish(frame, operation, false, &wait);
        if (status != RUNTIME_STATUS_OK) {
            AsyncResult failed = {.status = wire_status(status)};
            RuntimeStatus cleanup = async_queue_set_result(async_io_runtime_queue(frame->connection->runtime),
                                                           wire_pid(frame), submission.id, failed, false);
            return wire_status(cleanup == RUNTIME_STATUS_OK ? status : cleanup);
        }
    }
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

WineBridgeNtStatus wire_set_async_direct_result(WireFrame *frame)
{
    if (frame->data.size || frame->direct_result.status == ASYNC_STATUS_ALERTED)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    WireHandle operation;
    RuntimeStatus status = wire_remove(frame, frame->direct_result.handle, WIRE_HANDLE_DIRECT_ASYNC, &operation);
    if (status == RUNTIME_STATUS_NOT_FOUND)
        return WINE_BRIDGE_STATUS_SUCCESS;
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    AsyncResult result = {.status = frame->direct_result.status, .information = frame->direct_result.information};
    status = async_queue_set_result(async_io_runtime_queue(frame->connection->runtime), wire_pid(frame),
                                    operation.native, result, frame->direct_result.mark_pending != 0);
    return status == RUNTIME_STATUS_NOT_FOUND ? WINE_BRIDGE_STATUS_SUCCESS : wire_status(status);
}

enum {
    NSI_INTERFACE_INFO = 0, NSI_IP_INTERFACE = 7, NSI_UNICAST = 10, NSI_FORWARD = 16,
};
typedef struct NsiName {
    uint16_t length, text[257];
} NsiName;

typedef struct NsiPhysicalAddress {
    uint16_t length;
    uint8_t bytes[32];
} NsiPhysicalAddress;

typedef struct NsiInterfaceSettings {
    uint8_t network_guid[16];
    uint32_t admin_status;
    NsiName alias;
    NsiPhysicalAddress physical;
    uint16_t padding;
    NsiName second_name;
    uint32_t reserved;
} NsiInterfaceSettings;

typedef struct NsiInterfaceCounters {
    uint32_t operational, flags, media_state, reserved, mtu, padding;
    uint64_t transmit_speed, receive_speed, reserved2[3];
    uint64_t in_drops, in_errors, in_bytes, in_unicast, in_multicast, in_broadcast;
    uint64_t out_bytes, out_unicast, out_multicast, out_broadcast, out_errors, out_drops, reserved3[7];
} NsiInterfaceCounters;

typedef struct NsiInterfaceIdentity {
    uint32_t index;
    NsiName description;
    uint32_t type, access, reserved, connection;
    uint8_t guid[16];
    uint16_t present;
    NsiPhysicalAddress permanent;
    uint32_t flags, media, medium;
} NsiInterfaceIdentity;

typedef struct NsiIpInterfaceSettings {
    uint32_t reserved[7], metric, reserved2[22], mtu, reserved3[29];
} NsiIpInterfaceSettings;

typedef struct NsiIpInterfaceState {
    uint32_t index, reserved[3], connected, reserved2[17];
} NsiIpInterfaceState;

typedef struct NsiRouteKey {
    uint32_t reserved, prefix;
    uint8_t prefix_length, padding[3];
    uint32_t reserved2[3];
    uint64_t luid, second_luid;
    uint32_t next_hop, reserved3;
} NsiRouteKey;

typedef struct NsiUnicastKey {
    uint64_t luid;
    uint32_t address, padding;
} NsiUnicastKey;

typedef struct NsiRouteSettings {
    uint32_t site_prefix, valid_lifetime, preferred_lifetime, metric, protocol;
    uint8_t loopback, autoconf, publish, immortal;
    uint32_t reserved[2];
} NsiRouteSettings;

typedef struct NsiWireRow {
    union { uint32_t index; uint64_t luid; NsiRouteKey route; NsiUnicastKey unicast; } key;
    union {
        NsiInterfaceSettings info;
        NsiIpInterfaceSettings interface;
        struct { uint32_t preferred, valid, prefix_origin, suffix_origin, prefix_length, reserved[2]; } unicast;
        NsiRouteSettings route;
    } settings;
    union {
        NsiInterfaceCounters info;
        NsiIpInterfaceState interface;
        struct { uint32_t scope, dad_state; } unicast;
        struct { uint32_t reserved[4], prefix; } route;
    } state;
    union { uint64_t luid; NsiInterfaceIdentity info; uint32_t interface[8]; uint32_t route[2]; } identity;
} NsiWireRow;

typedef struct NsiTable {
    uint32_t module, id, sizes[4];
    NetworkNsiTable native;
    uint16_t family;
} NsiTable;

#define NSI_NDIS_MODULE UINT32_C(0xeb004a11)
#define NSI_IPV4_MODULE UINT32_C(0xeb004a00)
#define NSI_IPV6_MODULE UINT32_C(0xeb004a01)

static const NsiTable nsi_tables[] = {
    {NSI_NDIS_MODULE, NSI_INTERFACE_INFO,
     {8, sizeof(NsiInterfaceSettings), sizeof(NsiInterfaceCounters), sizeof(NsiInterfaceIdentity)},
     NETWORK_NSI_INTERFACES, NETWORK_FAMILY_UNSPECIFIED},
    {NSI_NDIS_MODULE, WIRE_NSI_INDEX_LUID_TABLE, {4, 0, 0, 8}, NETWORK_NSI_INTERFACES, NETWORK_FAMILY_UNSPECIFIED},
    {NSI_IPV4_MODULE, NSI_IP_INTERFACE, {8, sizeof(NsiIpInterfaceSettings), sizeof(NsiIpInterfaceState), 32},
     NETWORK_NSI_INTERFACES, NETWORK_FAMILY_IPV4},
    {NSI_IPV6_MODULE, NSI_IP_INTERFACE, {8, sizeof(NsiIpInterfaceSettings), sizeof(NsiIpInterfaceState), 32},
     NETWORK_NSI_INTERFACES, NETWORK_FAMILY_IPV6},
    {NSI_IPV4_MODULE, NSI_UNICAST, {sizeof(NsiUnicastKey), 28, 8, 8}, NETWORK_NSI_UNICAST, NETWORK_FAMILY_IPV4},
    {NSI_IPV6_MODULE, NSI_UNICAST, {24, 28, 8, 8}, NETWORK_NSI_UNICAST, NETWORK_FAMILY_IPV6},
    {NSI_IPV4_MODULE, NSI_FORWARD, {sizeof(NsiRouteKey), sizeof(NsiRouteSettings), 20, 8},
     NETWORK_NSI_ROUTES, NETWORK_FAMILY_IPV4},
    {NSI_IPV6_MODULE, NSI_FORWARD, {72, sizeof(NsiRouteSettings), 32, 8}, NETWORK_NSI_ROUTES, NETWORK_FAMILY_IPV6}
};

static const NsiTable *find_nsi_table(const WireNsiModule *module, uint32_t id)
{
    static const uint8_t tail[] = {0x91, 0x23, 0, 0x50, 0x04, 0x77, 0x59, 0xbc};
    if (module->length != sizeof(*module) || module->type != WIRE_NSI_MODULE_GUID ||
        module->guid_short[0] != 0x9b1a || module->guid_short[1] != 0x11d4 ||
        memcmp(module->guid_tail, tail, sizeof(tail)))
        return NULL;
    for (size_t i = 0; i < sizeof(nsi_tables) / sizeof(*nsi_tables); ++i)
        if (nsi_tables[i].module == module->guid_word && nsi_tables[i].id == id)
            return &nsi_tables[i];
    return NULL;
}

static void nsi_interface_info(const NetworkInterface *interface, NsiWireRow *row)
{
    enum { LOOPBACK_TYPE = 24, INTERFACE_UP = 1, INTERFACE_DOWN = 2, MEDIA_DISCONNECTED = 2 };
    NsiInterfaceSettings *settings = &row->settings.info;
    settings->admin_status = interface->up ? INTERFACE_UP : INTERFACE_DOWN;
    for (size_t i = 0; i < sizeof(interface->name) && interface->name[i]; ++i) {
        settings->alias.text[i] = (uint8_t)interface->name[i];
        settings->alias.length += sizeof(uint16_t);
    }
    settings->physical.length = interface->hardware_address_length < sizeof(settings->physical.bytes) ?
        interface->hardware_address_length : sizeof(settings->physical.bytes);
    memcpy(settings->physical.bytes, interface->hardware_address, settings->physical.length);
    row->state.info = (NsiInterfaceCounters){
        .operational = interface->connected ? INTERFACE_UP : INTERFACE_DOWN,
        .media_state = interface->connected ? 1 : MEDIA_DISCONNECTED,
        .flags = interface->connected ? 0 : MEDIA_DISCONNECTED, .mtu = interface->mtu,
        .transmit_speed = interface->speed, .receive_speed = interface->speed,
        .in_bytes = interface->received_bytes, .out_bytes = interface->sent_bytes,
        .in_multicast = interface->received_multicast, .out_multicast = interface->sent_multicast,
        .in_unicast = interface->received_packets < interface->received_multicast ? 0 :
            interface->received_packets - interface->received_multicast,
        .out_unicast = interface->sent_packets < interface->sent_multicast ? 0 :
            interface->sent_packets - interface->sent_multicast,
        .in_errors = interface->receive_errors, .out_errors = interface->send_errors,
        .in_drops = interface->receive_drops, .out_drops = interface->send_drops
    };
    bool hardware = interface->type != LOOPBACK_TYPE;
    row->identity.info = (NsiInterfaceIdentity){.index = interface->index, .description = settings->alias,
        .type = interface->type, .access = hardware ? 2 : 1, .connection = 1,
        .present = hardware, .permanent = settings->physical, .flags = hardware};
    memcpy(row->identity.info.guid, &interface->index, sizeof(interface->index));
    memcpy(row->identity.info.guid + 10, "NetDev", 6);
}

typedef struct NsiSnapshot {
    NetworkInterface *interfaces;
    size_t interface_count, count;
    void *entries;
} NsiSnapshot;

static RuntimeStatus read_nsi_rows(Networking *networking, NetworkNsiTable table, uint16_t family,
                                   size_t width, void **entries, size_t *count)
{
    RuntimeStatus status = network_nsi_query(networking, table, family, 0, NULL, 0, count);
    if (status != RUNTIME_STATUS_OK || !*count)
        return status;
    if (*count > SIZE_MAX / width || *count > UINT32_MAX)
        return RUNTIME_STATUS_LIMIT_REACHED;
    size_t capacity = *count;
    *entries = malloc(capacity * width);
    if (!*entries)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    return network_nsi_query(networking, table, family, 0, *entries, capacity, count);
}

static RuntimeStatus nsi_snapshot(Networking *networking, const NsiTable *table, NsiSnapshot *snapshot)
{
    if (table->family == NETWORK_FAMILY_IPV6)
        return RUNTIME_STATUS_OK;
    void *interfaces = NULL;
    RuntimeStatus status = read_nsi_rows(networking, NETWORK_NSI_INTERFACES, NETWORK_FAMILY_UNSPECIFIED,
                                         sizeof(NetworkInterface), &interfaces, &snapshot->interface_count);
    snapshot->interfaces = interfaces;
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (table->native == NETWORK_NSI_INTERFACES) {
        snapshot->count = snapshot->interface_count;
        return RUNTIME_STATUS_OK;
    }
    size_t width = table->native == NETWORK_NSI_ROUTES ? sizeof(NetworkRoute) : sizeof(NetworkUnicast);
    return read_nsi_rows(networking, table->native, table->family, width, &snapshot->entries, &snapshot->count);
}

static bool encode_nsi_row(const NsiTable *table, const NsiSnapshot *snapshot, size_t i, NsiWireRow *row)
{
    const NetworkInterface *interface;
    const NetworkUnicast *address = NULL;
    const NetworkRoute *route = NULL;
    if (table->native == NETWORK_NSI_INTERFACES) {
        interface = &snapshot->interfaces[i];
    } else {
        uint32_t index;
        if (table->native == NETWORK_NSI_UNICAST) {
            address = (const NetworkUnicast *)snapshot->entries + i;
            index = address->interface_index;
        } else {
            route = (const NetworkRoute *)snapshot->entries + i;
            index = route->interface_index;
        }
        size_t j = 0;
        while (j < snapshot->interface_count && snapshot->interfaces[j].index != index)
            ++j;
        if (j == snapshot->interface_count)
            return false;
        interface = &snapshot->interfaces[j];
    }
    uint64_t luid = network_interface_luid(interface);
    row->key.luid = luid;
    switch (table->id) {
    case WIRE_NSI_INDEX_LUID_TABLE:
        row->key.index = interface->index;
        row->identity.luid = luid;
        break;
    case NSI_INTERFACE_INFO:
        nsi_interface_info(interface, row);
        break;
    case NSI_IP_INTERFACE:
        row->settings.interface.metric = interface->metric;
        row->settings.interface.mtu = interface->mtu;
        row->state.interface.index = interface->index;
        row->state.interface.connected = interface->connected;
        break;
    case NSI_UNICAST:
        memcpy(&row->key.unicast.address, address->address.bytes, sizeof(uint32_t));
        row->settings.unicast.preferred = row->settings.unicast.valid = UINT32_MAX;
        row->settings.unicast.prefix_length = address->prefix_length;
        row->state.unicast.dad_state = 4;
        break;
    case NSI_FORWARD:
        row->key.route = (NsiRouteKey){.luid = luid, .second_luid = luid, .prefix_length = route->prefix_length};
        memcpy(&row->key.route.prefix, route->prefix.bytes, sizeof(uint32_t));
        memcpy(&row->key.route.next_hop, route->next_hop.bytes, sizeof(uint32_t));
        row->settings.route = (NsiRouteSettings){.valid_lifetime = UINT32_MAX, .preferred_lifetime = UINT32_MAX,
            .metric = route->metric, .protocol = 2, .loopback = route->loopback, .immortal = 1};
        row->state.route.prefix = row->key.route.prefix;
        row->identity.route[1] = interface->index;
        break;
    }
    return true;
}

static bool nsi_key_matches(const NsiTable *table, const NsiWireRow *row, const void *key)
{
    if (table->id == NSI_FORWARD) {
        NsiRouteKey candidate;
        memcpy(&candidate, key, sizeof(candidate));
        return candidate.luid == row->key.route.luid && candidate.prefix == row->key.route.prefix &&
            candidate.prefix_length == row->key.route.prefix_length && candidate.next_hop == row->key.route.next_hop;
    }
    size_t size = table->id == NSI_UNICAST ? offsetof(NsiUnicastKey, padding) : table->sizes[0];
    return !memcmp(&row->key, key, size);
}

typedef struct NsiQuery {
    const NsiTable *table;
    uint32_t sizes[4], count, part, offset;
    const void *key;
} NsiQuery;

static WineBridgeNtStatus run_nsi_query(WireFrame *frame, const NsiQuery *query)
{
    const NsiTable *table = query->table;
    if (!table)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    uint64_t total = query->key ? 0 : sizeof(uint32_t);
    size_t offsets[4] = {0};
    for (size_t part = 0; part < 4; ++part) {
        if (query->sizes[part] && query->sizes[part] != table->sizes[part])
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        if (part || !query->key) {
            offsets[part] = (size_t)total;
            total += (uint64_t)query->sizes[part] * query->count;
        }
    }
    if (query->part) {
        uint32_t size = table->sizes[query->part];
        if (query->offset > size || frame->reply->capacity > size - query->offset)
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        total = frame->reply->capacity;
    }
    if (total > frame->reply->capacity)
        return table->id == WIRE_NSI_INDEX_LUID_TABLE ? WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL : WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    if (query->key && query->sizes[0] != table->sizes[0])
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    uint8_t *output = frame->reply->data;
    if (total)
        memset(output, 0, (size_t)total);
    NsiSnapshot snapshot = {0};
    RuntimeStatus native = nsi_snapshot(networking_runtime(frame->connection->runtime), table, &snapshot);
    WineBridgeNtStatus status = wire_status(native);
    if (native == RUNTIME_STATUS_OK) {
        uint32_t written = 0;
        status = query->key ? WIRE_STATUS_OBJECT_NAME_NOT_FOUND : WINE_BRIDGE_STATUS_SUCCESS;
        for (size_t i = 0; i < snapshot.count; ++i) {
            NsiWireRow row = {0};
            if (!encode_nsi_row(table, &snapshot, i, &row))
                continue;
            const void *parts[] = {&row.key, &row.settings, &row.state, &row.identity};
            if (query->key && !nsi_key_matches(table, &row, query->key))
                continue;
            if (query->part) {
                if (total)
                    memcpy(output, (const uint8_t *)parts[query->part] + query->offset, (size_t)total);
            } else if (written < query->count) {
                for (size_t part = query->key ? 1 : 0; part < 4; ++part)
                    if (query->sizes[part])
                        memcpy(output + offsets[part] + (size_t)written * query->sizes[part],
                               parts[part], query->sizes[part]);
            }
            ++written;
            if (query->key) {
                status = WINE_BRIDGE_STATUS_SUCCESS;
                break;
            }
        }
        if (!query->key) {
            if (written > query->count && (query->sizes[0] || query->sizes[1] || query->sizes[2] || query->sizes[3])) {
                written = query->count;
                status = WIRE_STATUS_BUFFER_OVERFLOW;
            }
            memcpy(output, &written, sizeof(written));
        }
        if (status == WINE_BRIDGE_STATUS_SUCCESS || status == WIRE_STATUS_BUFFER_OVERFLOW)
            frame->reply->size = (size_t)total;
    }
    free(snapshot.entries);
    free(snapshot.interfaces);
    return status;
}

WineBridgeNtStatus wire_io_nsi_enumerate(WireFrame *frame)
{
    WireNsiEnumerate input;
    if (frame->data.size != sizeof(input))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    memcpy(&input, frame->data.data, sizeof(input));
    NsiQuery query = {.table = find_nsi_table(&input.module, input.table), .count = input.count,
                      .sizes = {input.key_size, input.rw_size, input.dynamic_size, input.static_size}};
    return run_nsi_query(frame, &query);
}

WineBridgeNtStatus wire_io_nsi_get_index(WireFrame *frame, bool parameter)
{
    const size_t header_size = parameter ? offsetof(WireNsiGetParameter, index) : offsetof(WireNsiGetAll, index);
    if (frame->data.size < header_size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    NsiQuery query = {.count = 1, .key = (const uint8_t *)frame->data.data + header_size};
    if (parameter) {
        WireNsiGetParameter input = {0};
        memcpy(&input, frame->data.data, header_size);
        if (input.parameter > WIRE_NSI_STATIC_PARAMETER)
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        query.table = find_nsi_table(&input.module, input.table);
        query.part = input.parameter + 1;
        query.offset = input.offset;
        query.sizes[0] = input.key_size;
    } else {
        WireNsiGetAll input = {0};
        memcpy(&input, frame->data.data, header_size);
        query.table = find_nsi_table(&input.module, input.table);
        query.sizes[0] = input.key_size;
        query.sizes[1] = input.rw_size;
        query.sizes[2] = input.dynamic_size;
        query.sizes[3] = input.static_size;
    }
    if (query.sizes[0] > frame->data.size - header_size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    return run_nsi_query(frame, &query);
}
