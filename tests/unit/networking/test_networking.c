#include "networking.h"

#include "async_io.h"
#include "runtime.h"
#include "synchronization.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(condition)                                                           \
    do {                                                                           \
        if (!(condition)) {                                                        \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);         \
            exit(EXIT_FAILURE);                                                    \
        }                                                                          \
    } while (0)

enum {
    FIRST_PID = 103,
    SECOND_PID = 104,
    SOCKET_HANDLE = 201,
    PIPE_HANDLE = 202,
    CLIENT_HANDLE = 203,
    ACCEPTED_HANDLE = 204,
    GUEST_THREAD = 301,
    IOSB_TOKEN = 401,
    MOCK_TRANSPORT_COUNT = 2,
    SECOND_RESOLVER_LAST_OCTET = 53
};

struct GuestProcess {
    uint32_t identity;
};

typedef struct MockSocket {
    bool open;
    uint8_t value;
    uint32_t events;
    int socket_error;
} MockSocket;

typedef struct MockBackend {
    MockSocket sockets[MOCK_TRANSPORT_COUNT];
    size_t opened;
    size_t closed;
    size_t polled;
    size_t transferred;
} MockBackend;

static const NetworkSocketParameters datagram_parameters = {
    .family = NETWORK_FAMILY_IPV4, .type = NETWORK_SOCKET_DATAGRAM, .overlapped = true
};

static int mock_open(void *context, const NetworkSocketParameters *parameters, NetworkTransport *out_socket)
{
    MockBackend *backend = context;
    CHECK(parameters->family == NETWORK_FAMILY_IPV4);
    for (size_t index = 0; index < MOCK_TRANSPORT_COUNT; ++index) {
        if (!backend->sockets[index].open) {
            ++backend->opened;
            backend->sockets[index] = (MockSocket){.open = true, .value = (uint8_t)backend->opened};
            *out_socket = index;
            return 0;
        }
    }
    return EMFILE;
}

static int mock_close(void *context, NetworkTransport transport)
{
    MockBackend *backend = context;
    CHECK(transport < MOCK_TRANSPORT_COUNT && backend->sockets[transport].open);
    backend->sockets[transport].open = false;
    ++backend->closed;
    return 0;
}

static int mock_transfer(void *context, NetworkTransport transport, const NetworkSocketParameters *parameters,
                         bool sending, void *buffer, size_t size, NetworkAddress *address, size_t *out_size)
{
    (void)parameters;
    (void)address;
    MockBackend *backend = context;
    CHECK(transport < MOCK_TRANSPORT_COUNT && backend->sockets[transport].open);
    ++backend->transferred;
    if (size) {
        if (sending) {
            backend->sockets[transport].value = *(const uint8_t *)buffer;
        } else {
            *(uint8_t *)buffer = backend->sockets[transport].value;
        }
    }
    *out_size = size ? 1 : 0;
    return 0;
}

static int mock_poll(void *context, NetworkTransport transport, uint32_t interests, bool listening, bool connecting,
                     uint32_t *out_events, int *out_socket_error)
{
    (void)listening;
    MockBackend *backend = context;
    CHECK(transport < MOCK_TRANSPORT_COUNT && backend->sockets[transport].open);
    ++backend->polled;
    uint32_t available = interests | NETWORK_AFD_HUP | NETWORK_AFD_RESET | NETWORK_AFD_CLOSE;
    if (connecting) {
        available |= NETWORK_AFD_CONNECT | NETWORK_AFD_CONNECT_ERROR;
    }
    *out_events = backend->sockets[transport].events & available;
    *out_socket_error = backend->sockets[transport].socket_error;
    return 0;
}

static int mock_command(void *context, NetworkTransport transport, const NetworkSocketParameters *parameters,
                        NetworkSocketCommand command, NetworkAddress *address, int backlog)
{
    (void)parameters;
    (void)address;
    (void)backlog;
    MockBackend *backend = context;
    CHECK(transport < MOCK_TRANSPORT_COUNT && backend->sockets[transport].open);
    return command == NETWORK_SOCKET_CONNECT ? EINPROGRESS : EOPNOTSUPP;
}

static const NetworkAddress loopback = {.family = NETWORK_FAMILY_IPV4, .bytes = {127, 0, 0, 1}};

static RuntimeStatus mock_nsi_query(void *context, NetworkNsiTable table, uint16_t family, uint32_t interface_index,
                                    void *rows, size_t capacity, size_t *out_count)
{
    (void)context;
    enum { LOOPBACK_INDEX = 1, LOOPBACK_TYPE = 24 };
    if (family == NETWORK_FAMILY_IPV6 || (interface_index && interface_index != LOOPBACK_INDEX)) {
        return RUNTIME_STATUS_OK;
    }
    *out_count = 1;
    if (!capacity) {
        return RUNTIME_STATUS_OK;
    }
    switch (table) {
    case NETWORK_NSI_INTERFACES:
        *(NetworkInterface *)rows = (NetworkInterface){
            .index = LOOPBACK_INDEX, .type = LOOPBACK_TYPE, .mtu = 1500, .name = "loopback",
            .up = true, .connected = true
        };
        break;
    case NETWORK_NSI_UNICAST:
        *(NetworkUnicast *)rows = (NetworkUnicast){
            .interface_index = LOOPBACK_INDEX, .address = loopback, .prefix_length = 8
        };
        break;
    case NETWORK_NSI_ROUTES:
        *(NetworkRoute *)rows = (NetworkRoute){
            .interface_index = LOOPBACK_INDEX, .prefix = {.family = NETWORK_FAMILY_IPV4, .bytes = {127}},
            .next_hop.family = NETWORK_FAMILY_IPV4, .prefix_length = 8, .loopback = true
        };
        break;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus mock_dns_query(void *context, const NetworkDnsQuery *query,
                                    NetworkAddress *addresses, size_t capacity, size_t *out_count)
{
    (void)context;
    if (strcmp(query->name, "loopback.test") || query->family == NETWORK_FAMILY_IPV6) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    *out_count = 1;
    if (capacity) {
        addresses[0] = loopback;
        addresses[0].port = query->port;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus mock_dns_servers(void *context, uint16_t family, NetworkAddress *addresses,
                                      size_t capacity, size_t *out_count)
{
    (void)context;
    if (family != NETWORK_FAMILY_IPV6) {
        *out_count = 2;
        if (capacity) {
            addresses[0] = loopback;
        }
        if (capacity > 1) {
            addresses[1] = (NetworkAddress){
                .family = NETWORK_FAMILY_IPV4, .bytes = {192, 0, 2, SECOND_RESOLVER_LAST_OCTET}
            };
        }
    }
    return RUNTIME_STATUS_OK;
}

static const NetworkBackendOps mock_operations = {
    .open = mock_open, .close = mock_close, .command = mock_command, .transfer = mock_transfer, .poll = mock_poll,
    .nsi_query = mock_nsi_query, .dns_query = mock_dns_query, .dns_servers = mock_dns_servers
};

static void check_sockaddr_round_trip(const uint8_t *windows, const uint8_t *bsd, size_t length)
{
    uint8_t converted[NETWORK_IPV6_SOCKADDR_SIZE] = {0};
    size_t size = 0;
    CHECK(network_sockaddr_windows_to_bsd(windows, length, converted, sizeof(converted), &size) == RUNTIME_STATUS_OK);
    CHECK(size == length && !memcmp(converted, bsd, length));
    CHECK(network_sockaddr_bsd_to_windows(converted, length, converted, sizeof(converted), &size) == RUNTIME_STATUS_OK);
    CHECK(size == length && !memcmp(converted, windows, length));
}

static void test_sockaddr_and_errors(void)
{
    const uint8_t windows_ipv4[NETWORK_IPV4_SOCKADDR_SIZE] = {2, 0, 0x12, 0x34, 192, 0, 2, 42};
    const uint8_t bsd_ipv4[NETWORK_IPV4_SOCKADDR_SIZE] = {16, 2, 0x12, 0x34, 192, 0, 2, 42};
    const uint8_t windows_ipv6[NETWORK_IPV6_SOCKADDR_SIZE] = {
        23, 0, 0xab, 0xcd, 0x01, 0x02, 0x03, 0x04, 0xfe, 0x80,
        [23] = 4, [24] = 0x89, [25] = 0x67, [26] = 0x45, [27] = 0x23
    };
    const uint8_t bsd_ipv6[NETWORK_IPV6_SOCKADDR_SIZE] = {
        28, 28, 0xab, 0xcd, 0x01, 0x02, 0x03, 0x04, 0xfe, 0x80,
        [23] = 4, [24] = 0x89, [25] = 0x67, [26] = 0x45, [27] = 0x23
    };
    check_sockaddr_round_trip(windows_ipv4, bsd_ipv4, sizeof(bsd_ipv4));
    check_sockaddr_round_trip(windows_ipv6, bsd_ipv6, sizeof(bsd_ipv6));

    NetworkAddress address;
    CHECK(network_sockaddr_decode_windows(windows_ipv6, sizeof(windows_ipv6), &address) == RUNTIME_STATUS_OK);
    CHECK(address.port == 0xabcd && address.flow_info == UINT32_C(0x01020304) &&
          address.scope_id == UINT32_C(0x23456789));
    CHECK(network_sockaddr_decode_windows(windows_ipv6, 24, &address) == RUNTIME_STATUS_OK);
    CHECK(address.scope_id == 0);
    CHECK(network_sockaddr_decode_windows(windows_ipv6, 23, &address) == RUNTIME_STATUS_INVALID_ARGUMENT);

    uint8_t output[NETWORK_IPV6_SOCKADDR_SIZE] = {0xaa};
    size_t size = 0;
    CHECK(network_sockaddr_encode_windows(&address, output, sizeof(output), &size) == RUNTIME_STATUS_OK);
    CHECK(size == sizeof(output) && !memcmp(output, windows_ipv6, 24) && !output[24] && !output[27]);
    output[0] = 0xaa;
    CHECK(network_sockaddr_windows_to_bsd(windows_ipv4, sizeof(windows_ipv4), output, 1, &size) ==
          RUNTIME_STATUS_LIMIT_REACHED);
    CHECK(size == sizeof(windows_ipv4) && output[0] == 0xaa);
    CHECK(network_sockaddr_windows_to_bsd(windows_ipv4, 1, output, sizeof(output), &size) ==
          RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(network_sockaddr_bsd_to_windows(bsd_ipv6, sizeof(bsd_ipv6) - 1, output, sizeof(output), &size) ==
          RUNTIME_STATUS_INVALID_ARGUMENT);
    uint8_t unknown[NETWORK_IPV4_SOCKADDR_SIZE] = {99};
    CHECK(network_sockaddr_windows_to_bsd(unknown, sizeof(unknown), output, sizeof(output), &size) ==
          RUNTIME_STATUS_NOT_SUPPORTED);

    NetworkError error = network_error_from_errno(ECONNREFUSED);
    CHECK(error.winsock == 10061 && error.ntstatus == UINT32_C(0xc0000236));
    error = network_error_from_errno(EWOULDBLOCK);
    CHECK(error.winsock == 10035 && error.ntstatus == UINT32_C(0xc00000a3));
}

typedef struct DeliveryObserver {
    size_t wake_count;
    size_t completion_count;
    AsyncResult last_result;
} DeliveryObserver;

static void report_result(void *context, const AsyncOperation *operation, const AsyncResult *result)
{
    DeliveryObserver *observer = context;
    CHECK(operation->registration.iosb == IOSB_TOKEN);
    ++observer->completion_count;
    observer->last_result = *result;
}

static void wake_apc(void *context, const AsyncOperation *operation)
{
    DeliveryObserver *observer = context;
    CHECK(operation->registration.thread_id == GUEST_THREAD);
    ++observer->wake_count;
}

static const AsyncDeliveryOps delivery = {.write_iosb = report_result, .wake_system_apc = wake_apc};

static AsyncOperationId register_async(AsyncQueue *queue, uint32_t process_id, ServerHandle handle,
                                       uint32_t direction, DeliveryObserver *observer)
{
    AsyncRegistration registration = {
        .handle = handle, .iosb = IOSB_TOKEN, .thread_id = GUEST_THREAD, .direction = direction, .count = 1
    };
    AsyncSubmission submission;
    CHECK(async_queue_register(queue, process_id, &registration, &delivery, observer, &submission) == RUNTIME_STATUS_OK);
    CHECK(submission.id);
    if (submission.result.status == ASYNC_STATUS_ALERTED) {
        AsyncResult pending = {.status = ASYNC_STATUS_PENDING};
        CHECK(async_queue_set_result(queue, process_id, submission.id, pending, true) == RUNTIME_STATUS_OK);
    } else {
        CHECK(submission.result.status == ASYNC_STATUS_PENDING);
    }
    return submission.id;
}

static AsyncResult pipe_ready(void *context, const AsyncOperation *operation)
{
    (void)context;
    CHECK(operation->registration.direction == ASYNC_LISTEN);
    return (AsyncResult){.status = ASYNC_STATUS_SUCCESS};
}

static void test_fd_lifetime_and_readiness(void)
{
    AsyncQueue *queue;
    CHECK(async_queue_create(&queue) == RUNTIME_STATUS_OK);
    MockBackend backend = {0};
    Networking *networking;
    CHECK(networking_create(queue, &mock_operations, &backend, NULL, &networking) == RUNTIME_STATUS_OK);

    AsyncEndpointOps pipe_operations = {.ready = pipe_ready};
    AsyncEndpointId pipe_id;
    CHECK(async_poller_register(async_queue_poller(queue), FIRST_PID, PIPE_HANDLE, ASYNC_LISTEN, true,
                                 &pipe_operations, NULL, &pipe_id) == RUNTIME_STATUS_OK);
    DeliveryObserver pipe_observer = {0};
    register_async(queue, FIRST_PID, PIPE_HANDLE, ASYNC_LISTEN, &pipe_observer);
    NetworkSocketKey rejected_key;
    CHECK(network_socket_open(networking, FIRST_PID, PIPE_HANDLE, &datagram_parameters, &rejected_key, NULL) ==
          RUNTIME_STATUS_ALREADY_EXISTS);
    CHECK(backend.opened == 1 && backend.closed == 1 && !backend.sockets[0].open);

    NetworkSocketKey first, second;
    CHECK(network_socket_open(networking, FIRST_PID, SOCKET_HANDLE, &datagram_parameters, &first, NULL) ==
          RUNTIME_STATUS_OK);
    CHECK(network_socket_open(networking, SECOND_PID, SOCKET_HANDLE, &datagram_parameters, &second, NULL) ==
          RUNTIME_STATUS_OK);
    CHECK(network_socket_open(networking, FIRST_PID, SOCKET_HANDLE, &datagram_parameters, &rejected_key, NULL) ==
          RUNTIME_STATUS_ALREADY_EXISTS);
    CHECK(backend.opened == 3 && backend.closed == 1);
    DeliveryObserver first_observer = {0}, second_observer = {0};
    AsyncOperationId first_id = register_async(queue, FIRST_PID, SOCKET_HANDLE, ASYNC_READ, &first_observer);
    register_async(queue, SECOND_PID, SOCKET_HANDLE, ASYNC_READ, &second_observer);

    NetworkAfdEvents events;
    CHECK(network_socket_poll(networking, first, NETWORK_AFD_READ, &events, NULL) == RUNTIME_STATUS_OK);
    CHECK(!events.events && !first_observer.wake_count);
    backend.sockets[0].events = NETWORK_AFD_READ;
    CHECK(network_socket_poll(networking, first, NETWORK_AFD_READ, &events, NULL) == RUNTIME_STATUS_OK);
    CHECK(events.events == NETWORK_AFD_READ && first_observer.wake_count == 1);
    CHECK(!pipe_observer.completion_count && !second_observer.wake_count);
    AsyncOperation operation;
    AsyncResult result;
    CHECK(async_queue_take_ready(queue, FIRST_PID, GUEST_THREAD, &operation, &result) == RUNTIME_STATUS_OK);
    CHECK(operation.id == first_id && result.status == ASYNC_STATUS_ALERTED);
    result = (AsyncResult){.status = ASYNC_STATUS_SUCCESS, .information = 1};
    CHECK(async_queue_set_result(queue, FIRST_PID, first_id, result, false) == RUNTIME_STATUS_OK);
    CHECK(first_observer.completion_count == 1 && first_observer.last_result.information == 1);

    register_async(queue, FIRST_PID, SOCKET_HANDLE, ASYNC_WRITE, &first_observer);
    size_t count = 0;
    CHECK(network_socket_cancel(networking, first, IOSB_TOKEN, GUEST_THREAD, &count) == RUNTIME_STATUS_OK);
    CHECK(count == 1 && first_observer.completion_count == 2 && first_observer.last_result.status == ASYNC_STATUS_CANCELLED);
    CHECK(!second_observer.completion_count);

    register_async(queue, FIRST_PID, SOCKET_HANDLE, ASYNC_READ, &first_observer);
    CHECK(network_socket_close(networking, first) == RUNTIME_STATUS_OK);
    CHECK(first_observer.completion_count == 3 && first_observer.last_result.status == ASYNC_STATUS_HANDLES_CLOSED);
    CHECK(!backend.sockets[0].open && backend.sockets[1].open);
    NetworkSocketKey replacement;
    CHECK(network_socket_open(networking, FIRST_PID, SOCKET_HANDLE, &datagram_parameters, &replacement, NULL) ==
          RUNTIME_STATUS_OK);
    CHECK(replacement.generation != first.generation && backend.sockets[0].open && backend.sockets[0].value == 4);
    uint8_t byte = 0;
    CHECK(network_socket_receive(networking, first, &byte, 1, NULL, &count, NULL) == RUNTIME_STATUS_NOT_FOUND);
    size_t polled = backend.polled;
    CHECK(network_socket_poll(networking, first, NETWORK_AFD_READ, &events, NULL) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(backend.polled == polled && !backend.transferred);
    CHECK(network_socket_close(networking, first) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(network_socket_receive(networking, replacement, &byte, 1, NULL, &count, NULL) == RUNTIME_STATUS_OK);
    CHECK(count == 1 && byte == 4);
    CHECK(network_socket_receive(networking, second, &byte, 1, NULL, &count, NULL) == RUNTIME_STATUS_OK);
    CHECK(byte == 3);

    CHECK(networking_remove_process(networking, FIRST_PID) == RUNTIME_STATUS_OK);
    CHECK(network_socket_lookup(networking, FIRST_PID, SOCKET_HANDLE, &replacement) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(network_socket_lookup(networking, SECOND_PID, SOCKET_HANDLE, &replacement) == RUNTIME_STATUS_OK);
    CHECK(!pipe_observer.completion_count && !second_observer.completion_count);
    CHECK(async_poller_notify(async_queue_poller(queue), pipe_id, ASYNC_LISTEN) == RUNTIME_STATUS_OK);
    CHECK(pipe_observer.completion_count == 1 && pipe_observer.last_result.status == ASYNC_STATUS_SUCCESS);
    CHECK(networking_destroy(networking) == RUNTIME_STATUS_OK);
    CHECK(backend.closed == backend.opened && second_observer.last_result.status == ASYNC_STATUS_HANDLES_CLOSED);
    async_queue_destroy(queue);
}

static void test_nsi_and_dns(void)
{
    AsyncQueue *queue;
    CHECK(async_queue_create(&queue) == RUNTIME_STATUS_OK);
    MockBackend backend = {0};
    Networking *networking;
    CHECK(networking_create(queue, &mock_operations, &backend, NULL, &networking) == RUNTIME_STATUS_OK);
    size_t count = 0;
    CHECK(network_nsi_query(networking, NETWORK_NSI_INTERFACES, NETWORK_FAMILY_UNSPECIFIED, 0, NULL, 0, &count) ==
          RUNTIME_STATUS_OK);
    CHECK(count == 1);
    NetworkInterface interface;
    CHECK(network_nsi_query(networking, NETWORK_NSI_INTERFACES, NETWORK_FAMILY_IPV4, 1, &interface, 1, &count) ==
          RUNTIME_STATUS_OK);
    CHECK(count == 1 && interface.connected && !strcmp(interface.name, "loopback"));
    CHECK(network_interface_luid(&interface) == UINT64_C(0x0018000001000000));
    NetworkUnicast address;
    CHECK(network_nsi_query(networking, NETWORK_NSI_UNICAST, NETWORK_FAMILY_IPV4, interface.index, &address, 1,
                            &count) == RUNTIME_STATUS_OK);
    CHECK(count == 1 && address.interface_index == interface.index && address.prefix_length == 8);
    CHECK(!memcmp(address.address.bytes, loopback.bytes, sizeof(loopback.bytes)));
    NetworkRoute route;
    CHECK(network_nsi_query(networking, NETWORK_NSI_ROUTES, NETWORK_FAMILY_IPV4, 0, &route, 1, &count) ==
          RUNTIME_STATUS_OK);
    CHECK(count == 1 && route.loopback && route.prefix_length == 8 && route.prefix.bytes[0] == 127);
    CHECK(network_nsi_query(networking, NETWORK_NSI_ROUTES, NETWORK_FAMILY_IPV6, 0, NULL, 0, &count) ==
          RUNTIME_STATUS_OK && !count);
    CHECK(network_nsi_query(networking, NETWORK_NSI_INTERFACES, NETWORK_FAMILY_IPV4, 999, NULL, 0, &count) ==
          RUNTIME_STATUS_OK && !count);
    CHECK(network_nsi_query(networking, NETWORK_NSI_ROUTES, NETWORK_FAMILY_IPV4, 0, NULL, 1, &count) ==
          RUNTIME_STATUS_INVALID_ARGUMENT);

    NetworkDnsQuery query = {.name = "loopback.test", .family = NETWORK_FAMILY_IPV4, .port = 443};
    NetworkAddress servers[2];
    CHECK(network_dns_query(networking, &query, servers, 1, &count) == RUNTIME_STATUS_OK);
    CHECK(count == 1 && servers[0].port == query.port && servers[0].bytes[3] == 1);
    query.name = "missing.test";
    CHECK(network_dns_query(networking, &query, servers, 1, &count) == RUNTIME_STATUS_NOT_FOUND && !count);
    CHECK(network_dns_servers(networking, NETWORK_FAMILY_IPV4, NULL, 0, &count) == RUNTIME_STATUS_OK && count == 2);
    CHECK(network_dns_servers(networking, NETWORK_FAMILY_IPV4, servers, 1, &count) == RUNTIME_STATUS_LIMIT_REACHED);
    CHECK(count == 2);
    CHECK(network_dns_servers(networking, NETWORK_FAMILY_IPV4, servers, 2, &count) == RUNTIME_STATUS_OK);
    CHECK(count == 2 && servers[1].bytes[3] == SECOND_RESOLVER_LAST_OCTET);

    CHECK(networking_destroy(networking) == RUNTIME_STATUS_OK);
    async_queue_destroy(queue);
}

static RuntimeContext *create_runtime(void)
{
    static const RuntimeModule file_system = {.name = "file_system"};
    static const RuntimeModule processes = {.name = "processes"};
    static const RuntimeModule logging = {.name = "logging"};
    RuntimeContext *context;
    CHECK(runtime_create(&context) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(context, &networking_module) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(context, &file_system) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(context, &processes) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(context, &logging) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(context, &synchronization_module) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(context, &async_io_module) == RUNTIME_STATUS_OK);
    CHECK(runtime_initialize(context) == RUNTIME_STATUS_OK);
    return context;
}

static void check_event_state(const SynchronizationDirectOps *event_operations, ServerObject *event, bool signaled)
{
    SynchronizationEventState state;
    CHECK(event_operations->query_event(event, &state) == RUNTIME_STATUS_OK);
    CHECK(state.signaled == signaled);
}

static const SynchronizationDirectOps *real_event_operations;
static bool defer_event_signal;

static RuntimeStatus try_event_operation(const SynchronizationEventRequest *request, bool *previous)
{
    if (defer_event_signal && request->operation == SYNCHRONIZATION_SET_EVENT) {
        defer_event_signal = false;
        return RUNTIME_STATUS_BUSY;
    }
    return real_event_operations->event_op(request, previous);
}

static void test_afd_event_generations(void)
{
    RuntimeContext *context = create_runtime();
    SynchronizationCreateRequest event_request = {.initial.event.manual_reset = true};
    SynchronizationCreateReply event_reply;
    CHECK(synchronization_create(synchronization_get_domain(context), SYNCHRONIZATION_EVENT, &event_request,
                                 &event_reply) == RUNTIME_STATUS_OK);
    ServerObject *event = event_reply.object;
    MockBackend backend = {0};
    Networking *networking;
    real_event_operations = synchronization_get_direct_ops(context);
    SynchronizationDirectOps event_operations = *real_event_operations;
    event_operations.event_op = try_event_operation;
    CHECK(networking_create(async_io_runtime_queue(context), &mock_operations, &backend, &event_operations, &networking) ==
          RUNTIME_STATUS_OK);
    NetworkSocketKey key;
    CHECK(network_socket_open(networking, FIRST_PID, SOCKET_HANDLE, &datagram_parameters, &key, NULL) ==
          RUNTIME_STATUS_OK);
    CHECK(network_socket_select_events(networking, key, NETWORK_AFD_READ | NETWORK_AFD_CONNECT_ERROR, event) ==
          RUNTIME_STATUS_OK);
    check_event_state(&event_operations, event, false);
    NetworkAfdEvents events;
    CHECK(network_socket_take_events(networking, key, &events) == RUNTIME_STATUS_OK);
    uint64_t generation = events.generation;
    CHECK(generation && !events.events);
    backend.sockets[0].events = NETWORK_AFD_READ;
    defer_event_signal = true;
    CHECK(network_socket_poll(networking, key, 0, &events, NULL) == RUNTIME_STATUS_BUSY);
    CHECK(events.generation > generation && !events.events);
    check_event_state(&event_operations, event, false);
    backend.sockets[0].events = 0;
    CHECK(network_socket_poll(networking, key, 0, &events, NULL) == RUNTIME_STATUS_OK);
    check_event_state(&event_operations, event, true);
    CHECK(network_socket_take_events(networking, key, &events) == RUNTIME_STATUS_OK);
    CHECK(events.events == NETWORK_AFD_READ);
    generation = events.generation;
    check_event_state(&event_operations, event, false);
    backend.sockets[0].events = NETWORK_AFD_READ;
    CHECK(network_socket_poll(networking, key, NETWORK_AFD_READ, &events, NULL) == RUNTIME_STATUS_OK);
    CHECK(events.events == NETWORK_AFD_READ && events.generation > generation);
    CHECK(network_socket_take_events(networking, key, &events) == RUNTIME_STATUS_OK);
    generation = events.generation;
    CHECK(network_socket_poll(networking, key, NETWORK_AFD_READ, &events, NULL) == RUNTIME_STATUS_OK);
    CHECK(events.events == NETWORK_AFD_READ && events.generation == generation);
    check_event_state(&event_operations, event, false);
    uint8_t byte;
    size_t size;
    CHECK(network_socket_receive(networking, key, &byte, 1, NULL, &size, NULL) == RUNTIME_STATUS_OK);
    CHECK(network_socket_poll(networking, key, 0, &events, NULL) == RUNTIME_STATUS_OK);
    CHECK(events.generation > generation);
    check_event_state(&event_operations, event, true);

    NetworkAddress address = loopback;
    CHECK(network_socket_command(networking, key, NETWORK_SOCKET_CONNECT, &address, 0, NULL) == RUNTIME_STATUS_BUSY);
    backend.sockets[0].events = NETWORK_AFD_CONNECT_ERROR;
    backend.sockets[0].socket_error = ECONNREFUSED;
    CHECK(network_socket_poll(networking, key, NETWORK_AFD_CONNECT_ERROR, &events, NULL) == RUNTIME_STATUS_OK);
    CHECK(events.events == NETWORK_AFD_CONNECT_ERROR && events.statuses[8] == UINT32_C(0xc0000236));
    CHECK(network_socket_take_events(networking, key, &events) == RUNTIME_STATUS_OK);
    CHECK(events.events == (NETWORK_AFD_CONNECT_ERROR | NETWORK_AFD_READ));
    CHECK(events.statuses[8] == UINT32_C(0xc0000236));
    check_event_state(&event_operations, event, false);
    CHECK(network_socket_select_events(networking, key, 0, NULL) == RUNTIME_STATUS_OK);
    CHECK(network_socket_close(networking, key) == RUNTIME_STATUS_OK);
    server_object_release(event);
    CHECK(networking_destroy(networking) == RUNTIME_STATUS_OK);
    CHECK(runtime_destroy(context) == RUNTIME_STATUS_OK);
}

static void test_runtime_loopback_and_process_exit(void)
{
    RuntimeContext *context = create_runtime();
    GuestProcess first = {.identity = FIRST_PID}, second = {.identity = SECOND_PID};
    CHECK(runtime_notify_process_created(context, &first) == RUNTIME_STATUS_OK);
    CHECK(runtime_notify_process_created(context, &second) == RUNTIME_STATUS_OK);
    CHECK(networking_bind_process(context, &first, FIRST_PID) == RUNTIME_STATUS_OK);
    CHECK(networking_bind_process(context, &second, SECOND_PID) == RUNTIME_STATUS_OK);
    CHECK(networking_bind_process(context, &second, FIRST_PID) == RUNTIME_STATUS_ALREADY_EXISTS);
    Networking *networking = networking_runtime(context);
    CHECK(networking);
    AsyncQueue *queue = async_io_runtime_queue(context);
    CHECK(async_io_bind_process(context, &first, FIRST_PID, NULL, NULL) == RUNTIME_STATUS_OK);
    CHECK(async_io_bind_process(context, &second, SECOND_PID, NULL, NULL) == RUNTIME_STATUS_OK);
    NetworkSocketKey listener, client, accepted, other;
    NetworkSocketParameters stream = datagram_parameters;
    stream.type = NETWORK_SOCKET_STREAM;
    CHECK(network_socket_open(networking, FIRST_PID, SOCKET_HANDLE, &stream, &listener, NULL) == RUNTIME_STATUS_OK);
    CHECK(network_socket_open(networking, FIRST_PID, CLIENT_HANDLE, &stream, &client, NULL) == RUNTIME_STATUS_OK);
    CHECK(network_socket_open(networking, SECOND_PID, SOCKET_HANDLE, &datagram_parameters, &other, NULL) ==
          RUNTIME_STATUS_OK);
    NetworkAddress address = loopback;
    CHECK(network_socket_command(networking, listener, NETWORK_SOCKET_BIND, &address, 0, NULL) == RUNTIME_STATUS_OK);
    CHECK(network_socket_command(networking, listener, NETWORK_SOCKET_LISTEN, NULL, 1, NULL) == RUNTIME_STATUS_OK);
    CHECK(network_socket_command(networking, listener, NETWORK_SOCKET_LOCAL_ADDRESS, &address, 0, NULL) ==
          RUNTIME_STATUS_OK);
    CHECK(address.port);
    RuntimeStatus status = network_socket_command(networking, client, NETWORK_SOCKET_CONNECT, &address, 0, NULL);
    CHECK(status == RUNTIME_STATUS_OK || status == RUNTIME_STATUS_BUSY);
    NetworkAfdEvents events;
    CHECK(network_socket_poll(networking, listener, NETWORK_AFD_ACCEPT, &events, NULL) == RUNTIME_STATUS_OK);
    CHECK(events.events == NETWORK_AFD_ACCEPT);
    NetworkAddress peer;
    CHECK(network_socket_accept(networking, listener, ACCEPTED_HANDLE, &accepted, &peer, NULL) == RUNTIME_STATUS_OK);
    CHECK(peer.bytes[0] == 127 && peer.port);
    CHECK(network_socket_poll(networking, client, NETWORK_AFD_CONNECT, &events, NULL) == RUNTIME_STATUS_OK);
    CHECK(events.events == NETWORK_AFD_CONNECT);

    char sending[] = "loopback";
    char received[sizeof(sending)] = {0};
    AsyncRegistration pending_read = {.handle = accepted.handle, .thread_id = GUEST_THREAD,
                                      .count = NETWORK_SOCKET_ASYNC_DEFER, .direction = ASYNC_READ};
    AsyncSubmission deferred;
    CHECK(async_queue_register(queue, FIRST_PID, &pending_read, NULL, NULL, &deferred) == RUNTIME_STATUS_OK);
    CHECK(deferred.id && deferred.result.status == ASYNC_STATUS_PENDING);
    AsyncOperation ready;
    AsyncResult result;
    CHECK(async_queue_take_ready(queue, FIRST_PID, GUEST_THREAD, &ready, &result) == RUNTIME_STATUS_NOT_FOUND);
    AsyncRegistration input = {.handle = client.handle, .thread_id = GUEST_THREAD, .count = sizeof(sending)};
    NetworkSocketIoReply output;
    ServerRequest request = {.opcode = NETWORK_OPCODE_SEND, .data = &input, .size = sizeof(input)};
    ServerReply reply = {.data = &output, .capacity = sizeof(output)};
    ServerBus *bus = runtime_server_bus(context);
    CHECK(server_bus_dispatch(bus, context, &first, &request, &reply) == RUNTIME_STATUS_OK);
    CHECK(reply.size == sizeof(output) && output.status == ASYNC_STATUS_ALERTED && output.operation_id);
    size_t transferred;
    CHECK(network_socket_send(networking, output.key, sending, sizeof(sending), NULL, &transferred, NULL) ==
          RUNTIME_STATUS_OK);
    CHECK(transferred == sizeof(sending));
    AsyncResult completed = {.status = ASYNC_STATUS_SUCCESS, .information = transferred};
    CHECK(async_queue_set_result(queue, FIRST_PID, output.operation_id, completed, false) == RUNTIME_STATUS_OK);
    enum { READINESS_ATTEMPTS = 100, READINESS_INTERVAL_NS = 10000000 };
    const struct timespec readiness_interval = {.tv_nsec = READINESS_INTERVAL_NS};
    for (unsigned attempt = 0; attempt < READINESS_ATTEMPTS; ++attempt) {
        status = async_queue_take_ready(queue, FIRST_PID, GUEST_THREAD, &ready, &result);
        if (status != RUNTIME_STATUS_NOT_FOUND)
            break;
        nanosleep(&readiness_interval, NULL);
    }
    CHECK(status == RUNTIME_STATUS_OK && ready.id == deferred.id && result.status == ASYNC_STATUS_ALERTED);
    CHECK(async_queue_set_result(queue, FIRST_PID, ready.id, completed, true) == RUNTIME_STATUS_OK);
    CHECK(network_socket_select_events(networking, accepted, NETWORK_AFD_READ, NULL) == RUNTIME_STATUS_OK);
    CHECK(network_socket_poll(networking, accepted, NETWORK_AFD_READ, &events, NULL) == RUNTIME_STATUS_OK);
    CHECK(events.events == NETWORK_AFD_READ);
    request = (ServerRequest){.opcode = NETWORK_OPCODE_GET_EVENTS, .data = &accepted.handle, .size = sizeof(accepted.handle)};
    reply = (ServerReply){.data = &events, .capacity = sizeof(events)};
    CHECK(server_bus_dispatch(bus, context, &first, &request, &reply) == RUNTIME_STATUS_OK);
    CHECK(reply.size == sizeof(events) && events.events == NETWORK_AFD_READ);
    input = (AsyncRegistration){.handle = accepted.handle, .thread_id = GUEST_THREAD, .count = sizeof(received)};
    request = (ServerRequest){.opcode = NETWORK_OPCODE_RECEIVE, .data = &input, .size = sizeof(input)};
    reply = (ServerReply){.data = &output, .capacity = sizeof(output)};
    CHECK(server_bus_dispatch(bus, context, &first, &request, &reply) == RUNTIME_STATUS_OK);
    CHECK(output.status == ASYNC_STATUS_ALERTED && output.operation_id);
    CHECK(network_socket_receive(networking, output.key, received, sizeof(received), NULL, &transferred, NULL) ==
          RUNTIME_STATUS_OK);
    CHECK(transferred == sizeof(received) && !memcmp(sending, received, sizeof(received)));
    completed.information = transferred;
    CHECK(async_queue_set_result(queue, FIRST_PID, output.operation_id, completed, false) == RUNTIME_STATUS_OK);
    CHECK(server_bus_dispatch(bus, context, &second, &request, &reply) == RUNTIME_STATUS_NOT_FOUND);

    DeliveryObserver exited = {0}, survivor = {0};
    register_async(queue, FIRST_PID, SOCKET_HANDLE, ASYNC_READ, &exited);
    register_async(queue, SECOND_PID, SOCKET_HANDLE, ASYNC_READ, &survivor);
    CHECK(runtime_notify_process_exited(context, &first) == RUNTIME_STATUS_OK);
    CHECK(exited.completion_count == 1 && exited.last_result.status == ASYNC_STATUS_HANDLES_CLOSED);
    CHECK(network_socket_lookup(networking, FIRST_PID, SOCKET_HANDLE, &listener) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(network_socket_lookup(networking, FIRST_PID, ACCEPTED_HANDLE, &accepted) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(network_socket_lookup(networking, SECOND_PID, SOCKET_HANDLE, &other) == RUNTIME_STATUS_OK);
    CHECK(!survivor.completion_count);
    CHECK(runtime_notify_process_exited(context, &second) == RUNTIME_STATUS_OK);
    CHECK(survivor.completion_count == 1 && survivor.last_result.status == ASYNC_STATUS_HANDLES_CLOSED);
    CHECK(runtime_destroy(context) == RUNTIME_STATUS_OK);
}

int main(void)
{
    test_sockaddr_and_errors();
    test_fd_lifetime_and_readiness();
    test_nsi_and_dns();
    test_afd_event_generations();
    test_runtime_loopback_and_process_exit();
    return EXIT_SUCCESS;
}
