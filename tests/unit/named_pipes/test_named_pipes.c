#include "named_pipes.h"
#include "runtime.h"
#include "synchronization.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expression); \
        abort(); \
    } \
} while (0)

enum {
    SERVER_PID = 17,
    CLIENT_PID = 18,
    THREAD_ID = 8,
    COMPLETION_KEY = 23,
    EVENT_FIRST = 1,
    EVENT_SECOND = 2,
    EVENT_KERNEL = 3,
    EVENT_COUNT = 4,
    WAIT_NANOSECONDS = 2000000000
};

struct GuestProcess {
    uint32_t id;
};

typedef struct TestDelivery {
    RuntimeContext *runtime;
    ServerObject *events[EVENT_COUNT];
    SynchronizationThread *wait_thread;
} TestDelivery;

typedef struct Fixture {
    RuntimeContext *runtime;
    AsyncQueue *queue;
    GuestProcess server;
    GuestProcess client;
    TestDelivery server_delivery;
    TestDelivery client_delivery;
} Fixture;

static const uint16_t server_name[] = {
    '\\', 'D', 'e', 'v', 'i', 'c', 'e', '\\', 'N', 'a', 'm', 'e', 'd', 'P', 'i', 'p', 'e', '\\', 'P', 'i', 'p', 'e'
};
static const uint16_t client_name[] = {'\\', '?', '?', '\\', 'P', 'I', 'P', 'E', '\\', 'p', 'I', 'p', 'E'};
static const uint16_t missing_name[] = {'m', 'i', 's', 's', 'i', 'n', 'g'};

#define PIPE_NAME(array) ((NamedPipeName){array, sizeof(array) / sizeof(*array)})

static void event_operation(TestDelivery *delivery, size_t index, SynchronizationEventOperation operation)
{
    CHECK(index && index < EVENT_COUNT);
    SynchronizationEventRequest input = {delivery->events[index], operation};
    bool previous;
    ServerRequest request = {SYNCHRONIZATION_EVENT_OP, &input, sizeof(input)};
    ServerReply reply = {&previous, sizeof(previous), 0};
    CHECK(server_bus_dispatch(runtime_server_bus(delivery->runtime), delivery->runtime, NULL,
                               &request, &reply) == RUNTIME_STATUS_OK);
}

static RuntimeStatus test_ioctl_handler(RuntimeContext *runtime, GuestProcess *process,
                                        const ServerRequest *request, ServerReply *reply)
{
    NamedPipeIoctlRequest input;
    NamedPipeIoctlReply output;
    if (request->size != sizeof(input) || reply->capacity < sizeof(output)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    memcpy(&input, request->data, sizeof(input));
    RuntimeStatus status = named_pipes_ioctl(runtime, process, &input, &output);
    if (status == RUNTIME_STATUS_OK) {
        memcpy(reply->data, &output, sizeof(output));
        reply->size = sizeof(output);
    }
    return status;
}

static int register_file_system(ServerBus *bus, HotPath *hot_path)
{
    (void)hot_path;
    return server_bus_register_handler(bus, NAMED_PIPE_OPCODE_IOCTL, test_ioctl_handler);
}

static void send_request(Fixture *fixture, GuestProcess *process, uint32_t opcode,
                         const void *input, size_t input_size, void *output, size_t output_size)
{
    ServerRequest request = {opcode, input, input_size};
    ServerReply reply = {output, output_size, 0};
    CHECK(server_bus_dispatch(runtime_server_bus(fixture->runtime), fixture->runtime, process,
                               &request, &reply) == RUNTIME_STATUS_OK);
    CHECK(reply.size == output_size);
}

static void write_iosb(void *context, const AsyncOperation *operation, const AsyncResult *result)
{
    (void)context;
    AsyncResult *iosb = (AsyncResult *)(uintptr_t)operation->registration.iosb;
    *iosb = *result;
}

static void reset_event(void *context, const AsyncOperation *operation)
{
    event_operation(context, operation->registration.event, SYNCHRONIZATION_RESET_EVENT);
}

static void signal_event(void *context, const AsyncOperation *operation)
{
    event_operation(context, operation->registration.event, SYNCHRONIZATION_SET_EVENT);
}

static void wake_retry(void *context, const AsyncOperation *operation)
{
    (void)operation;
    event_operation(context, EVENT_KERNEL, SYNCHRONIZATION_SET_EVENT);
}

static void bind_guest(Fixture *fixture, GuestProcess *process, TestDelivery *delivery)
{
    static const AsyncDeliveryOps operations = {
        .write_iosb = write_iosb,
        .reset_event = reset_event,
        .signal_event = signal_event,
        .wake_system_apc = wake_retry
    };
    delivery->runtime = fixture->runtime;
    SynchronizationDomain *domain = synchronization_get_domain(fixture->runtime);
    CHECK(synchronization_thread_create(domain, &delivery->wait_thread) == RUNTIME_STATUS_OK);
    for (size_t index = 1; index < EVENT_COUNT; ++index) {
        SynchronizationCreateRequest request = {.initial.event = {.manual_reset = true}};
        SynchronizationCreateReply reply;
        CHECK(synchronization_create(domain, SYNCHRONIZATION_EVENT, &request, &reply) == RUNTIME_STATUS_OK);
        delivery->events[index] = reply.object;
    }
    CHECK(runtime_notify_process_created(fixture->runtime, process) == RUNTIME_STATUS_OK);
    CHECK(async_io_bind_process(fixture->runtime, process, process->id, &operations, delivery) == RUNTIME_STATUS_OK);
    CHECK(named_pipes_bind_process(fixture->runtime, process, process->id) == RUNTIME_STATUS_OK);
}

static void close_delivery(TestDelivery *delivery)
{
    CHECK(synchronization_thread_exit(delivery->wait_thread) == RUNTIME_STATUS_OK);
    CHECK(synchronization_thread_destroy(delivery->wait_thread) == RUNTIME_STATUS_OK);
    for (size_t index = 1; index < EVENT_COUNT; ++index) {
        server_object_release(delivery->events[index]);
    }
}

static void start_fixture(Fixture *fixture)
{
    static const RuntimeModule logging = {.name = "logging"};
    static const RuntimeModule processes = {.name = "processes"};
    static const RuntimeModule file_system = {.name = "file_system", .register_handlers = register_file_system};
    *fixture = (Fixture){.server.id = SERVER_PID, .client.id = CLIENT_PID};
    CHECK(runtime_create(&fixture->runtime) == RUNTIME_STATUS_OK);
    const RuntimeModule *modules[] = {
        &logging, &processes, &file_system, &synchronization_module, &async_io_module, &named_pipes_module
    };
    for (size_t index = 0; index < sizeof(modules) / sizeof(*modules); ++index) {
        CHECK(runtime_register_module(fixture->runtime, modules[index]) == RUNTIME_STATUS_OK);
    }
    CHECK(runtime_initialize(fixture->runtime) == RUNTIME_STATUS_OK);
    fixture->queue = async_io_runtime_queue(fixture->runtime);
    CHECK(fixture->queue != NULL);
    bind_guest(fixture, &fixture->server, &fixture->server_delivery);
    bind_guest(fixture, &fixture->client, &fixture->client_delivery);
}

static void stop_fixture(Fixture *fixture)
{
    CHECK(runtime_notify_process_exited(fixture->runtime, &fixture->client) == RUNTIME_STATUS_OK);
    CHECK(runtime_notify_process_exited(fixture->runtime, &fixture->server) == RUNTIME_STATUS_OK);
    close_delivery(&fixture->client_delivery);
    close_delivery(&fixture->server_delivery);
    CHECK(runtime_destroy(fixture->runtime) == RUNTIME_STATUS_OK);
}

static bool event_signaled(TestDelivery *delivery, size_t index, uint64_t timeout)
{
    SynchronizationSelectRequest request = {
        .thread = delivery->wait_thread,
        .objects = &delivery->events[index],
        .count = 1,
        .timeout_nanoseconds = timeout
    };
    SynchronizationWaitResult result;
    CHECK(synchronization_select(&request, &result) == RUNTIME_STATUS_OK);
    CHECK(result.reason == SYNCHRONIZATION_TIMED_OUT || result.reason == SYNCHRONIZATION_SIGNALED);
    return result.reason == SYNCHRONIZATION_SIGNALED;
}

static NamedPipeCreateRequest server_request(uint32_t access, uint32_t instances)
{
    return (NamedPipeCreateRequest){
        .name = PIPE_NAME(server_name),
        .server_access = access,
        .maximum_instances = instances,
        .inbound_capacity = 5,
        .outbound_capacity = 5,
        .overlapped = true
    };
}

static NamedPipeOpenReply create_pipe(Fixture *fixture, NamedPipeCreateRequest request)
{
    NamedPipeOpenReply output;
    send_request(fixture, &fixture->server, NAMED_PIPE_OPCODE_CREATE, &request, sizeof(request),
                 &output, sizeof(output));
    return output;
}

static ServerHandle create_server(Fixture *fixture, uint32_t access)
{
    NamedPipeOpenReply output = create_pipe(fixture, server_request(access, 1));
    CHECK(output.status == ASYNC_STATUS_SUCCESS && output.handle);
    return output.handle;
}

static NamedPipeOpenReply open_pipe(Fixture *fixture, uint32_t access, bool overlapped)
{
    NamedPipeOpenRequest request = {PIPE_NAME(client_name), access, overlapped};
    return named_pipes_open(fixture->runtime, &fixture->client, &request);
}

static ServerHandle open_client(Fixture *fixture, uint32_t access, bool overlapped)
{
    NamedPipeOpenReply output = open_pipe(fixture, access, overlapped);
    CHECK(output.status == ASYNC_STATUS_SUCCESS && output.handle);
    return output.handle;
}

static NamedPipeIoctlReply ioctl_pipe(Fixture *fixture, GuestProcess *process, NamedPipeIoctlRequest request)
{
    NamedPipeIoctlReply output;
    send_request(fixture, process, NAMED_PIPE_OPCODE_IOCTL, &request, sizeof(request), &output, sizeof(output));
    return output;
}

static AsyncRegistration registration(ServerHandle handle, uint32_t direction,
                                      uint32_t count, ServerHandle event, AsyncResult *iosb)
{
    return (AsyncRegistration){
        .handle = handle,
        .event = event,
        .iosb = (uintptr_t)iosb,
        .apc_context = (uintptr_t)iosb,
        .thread_id = THREAD_ID,
        .direction = direction,
        .count = count
    };
}

static AsyncSubmission listen_on_pipe(Fixture *fixture, ServerHandle server, AsyncResult *iosb)
{
    NamedPipeIoctlRequest request = {
        .code = NAMED_PIPE_FSCTL_LISTEN,
        .registration = registration(server, ASYNC_LISTEN, 0, EVENT_FIRST, iosb)
    };
    return ioctl_pipe(fixture, &fixture->server, request).submission;
}

static AsyncSubmission arm_transfer(Fixture *fixture, GuestProcess *process, AsyncRegistration request)
{
    AsyncSubmission output;
    send_request(fixture, process, ASYNC_OPCODE_REGISTER, &request, sizeof(request), &output, sizeof(output));
    CHECK(output.result.status == ASYNC_STATUS_PENDING && output.id);
    return output;
}

static void cancel_transfer(Fixture *fixture, GuestProcess *process, const AsyncRegistration *registration)
{
    AsyncCancelRequest request = {registration->handle, registration->iosb, registration->thread_id};
    size_t cancelled;
    send_request(fixture, process, ASYNC_OPCODE_CANCEL, &request, sizeof(request), &cancelled, sizeof(cancelled));
    CHECK(cancelled == 1);
}

static AsyncOperation take_retry(Fixture *fixture, GuestProcess *guest, TestDelivery *delivery, AsyncOperationId id)
{
    CHECK(event_signaled(delivery, EVENT_KERNEL, WAIT_NANOSECONDS));
    event_operation(delivery, EVENT_KERNEL, SYNCHRONIZATION_RESET_EVENT);
    AsyncOperation operation;
    AsyncResult result;
    CHECK(async_queue_take_ready(fixture->queue, guest->id, THREAD_ID, &operation, &result) == RUNTIME_STATUS_OK);
    CHECK(result.status == ASYNC_STATUS_ALERTED && operation.id == id);
    return operation;
}

static AsyncResult retry_once(Fixture *fixture, GuestProcess *guest, const AsyncOperation *operation,
                              void *buffer, size_t size)
{
    size_t transferred = 0;
    AsyncResult result;
    CHECK(named_pipes_retry(fixture->runtime, guest, operation, buffer, size, &transferred, &result)
          == RUNTIME_STATUS_OK);
    return result;
}

static void check_result(AsyncResult result, AsyncNtStatus status, uint64_t bytes, int line)
{
    if (result.status != status || result.information != bytes) {
        fprintf(stderr, "%s:%d: result (0x%08x, %llu), expected (0x%08x, %llu)\n", __FILE__, line,
                (unsigned)result.status, (unsigned long long)result.information,
                (unsigned)status, (unsigned long long)bytes);
        abort();
    }
}

#define expect_result(result, status, bytes) check_result((result), (status), (bytes), __LINE__)

static ServerHandle associate_port(Fixture *fixture, GuestProcess *process, ServerHandle endpoint)
{
    ServerHandle handle;
    send_request(fixture, process, ASYNC_OPCODE_CREATE_COMPLETION, NULL, 0, &handle, sizeof(handle));
    IoCompletionAssociateRequest request = {endpoint, handle, COMPLETION_KEY};
    send_request(fixture, process, ASYNC_OPCODE_SET_COMPLETION_INFO, &request, sizeof(request), NULL, 0);
    return handle;
}

static void expect_completion(Fixture *fixture, GuestProcess *process, ServerHandle port,
                              AsyncResult *iosb, AsyncNtStatus status, uint64_t bytes)
{
    IoCompletionRemoveRequest request = {port, WAIT_NANOSECONDS};
    IoCompletionRemoveReply output;
    send_request(fixture, process, ASYNC_OPCODE_REMOVE_COMPLETION, &request, sizeof(request), &output, sizeof(output));
    CHECK(output.wait == IO_COMPLETION_PACKET);
    CHECK(output.packet.key == COMPLETION_KEY && output.packet.value == (uintptr_t)iosb);
    expect_result(output.packet.result, status, bytes);
    expect_result(*iosb, status, bytes);
}

static void test_preconnected_read_and_cancel(void)
{
    Fixture fixture;
    start_fixture(&fixture);
    ServerHandle server = create_server(&fixture, NAMED_PIPE_READ_ACCESS);
    ServerHandle client = open_client(&fixture, NAMED_PIPE_WRITE_ACCESS, false);
    ServerHandle port = associate_port(&fixture, &fixture.server, server);
    AsyncResult iosb = {ASYNC_STATUS_PENDING, 0};
    expect_result(listen_on_pipe(&fixture, server, &iosb).result, NAMED_PIPE_STATUS_PIPE_CONNECTED, 0);

    AsyncResult cancelled_iosb = {ASYNC_STATUS_PENDING, 0};
    AsyncRegistration cancelled = registration(server, ASYNC_READ, 1, EVENT_SECOND, &cancelled_iosb);
    arm_transfer(&fixture, &fixture.server, cancelled);
    AsyncSubmission pending = arm_transfer(&fixture, &fixture.server,
                                           registration(server, ASYNC_READ, 8, EVENT_FIRST, &iosb));
    cancel_transfer(&fixture, &fixture.server, &cancelled);
    CHECK(event_signaled(&fixture.server_delivery, EVENT_SECOND, WAIT_NANOSECONDS));
    CHECK(!event_signaled(&fixture.server_delivery, EVENT_FIRST, 0));
    expect_completion(&fixture, &fixture.server, port, &cancelled_iosb, ASYNC_STATUS_CANCELLED, 0);

    expect_result(named_pipes_write(fixture.runtime, &fixture.client, client, "abc", 3), ASYNC_STATUS_SUCCESS, 3);
    AsyncOperation retry = take_retry(&fixture, &fixture.server, &fixture.server_delivery, pending.id);
    CHECK(!event_signaled(&fixture.server_delivery, EVENT_FIRST, 0));
    char buffer[8];
    AsyncResult result = named_pipes_read(fixture.runtime, &fixture.server, server, buffer, sizeof(buffer));
    AsyncSetResultRequest direct = {retry.id, result, true};
    send_request(&fixture, &fixture.server, ASYNC_OPCODE_SET_ASYNC_DIRECT_RESULT, &direct, sizeof(direct), NULL, 0);
    CHECK(event_signaled(&fixture.server_delivery, EVENT_FIRST, WAIT_NANOSECONDS));
    expect_completion(&fixture, &fixture.server, port, &iosb, ASYNC_STATUS_SUCCESS, 3);
    CHECK(!memcmp(buffer, "abc", 3));

    pending = arm_transfer(&fixture, &fixture.server, registration(server, ASYNC_READ, 8, EVENT_FIRST, &iosb));
    CHECK(!event_signaled(&fixture.server_delivery, EVENT_KERNEL, 0));
    CHECK(named_pipes_close(fixture.runtime, &fixture.client, client) == RUNTIME_STATUS_OK);
    retry = take_retry(&fixture, &fixture.server, &fixture.server_delivery, pending.id);
    expect_result(retry_once(&fixture, &fixture.server, &retry, buffer, sizeof(buffer)),
                  NAMED_PIPE_STATUS_PIPE_BROKEN, 0);
    expect_completion(&fixture, &fixture.server, port, &iosb, NAMED_PIPE_STATUS_PIPE_BROKEN, 0);
    expect_result(named_pipes_read(fixture.runtime, &fixture.server, server, buffer, sizeof(buffer)),
                  NAMED_PIPE_STATUS_PIPE_BROKEN, 0);
    stop_fixture(&fixture);
}

static void test_listener_completion_and_cancellation(void)
{
    Fixture fixture;
    start_fixture(&fixture);
    ServerHandle server = create_server(&fixture, NAMED_PIPE_READ_ACCESS);
    ServerHandle port = associate_port(&fixture, &fixture.server, server);
    AsyncResult iosb = {ASYNC_STATUS_PENDING, 0};
    AsyncSubmission pending = listen_on_pipe(&fixture, server, &iosb);
    CHECK(pending.id && pending.result.status == ASYNC_STATUS_PENDING);
    AsyncRegistration cancelled = registration(server, ASYNC_LISTEN, 0, EVENT_FIRST, &iosb);
    cancel_transfer(&fixture, &fixture.server, &cancelled);
    CHECK(event_signaled(&fixture.server_delivery, EVENT_FIRST, WAIT_NANOSECONDS));
    expect_completion(&fixture, &fixture.server, port, &iosb, ASYNC_STATUS_CANCELLED, 0);

    pending = listen_on_pipe(&fixture, server, &iosb);
    CHECK(pending.id && pending.result.status == ASYNC_STATUS_PENDING);
    CHECK(!event_signaled(&fixture.server_delivery, EVENT_FIRST, 0));
    open_client(&fixture, NAMED_PIPE_WRITE_ACCESS, false);
    CHECK(event_signaled(&fixture.server_delivery, EVENT_FIRST, WAIT_NANOSECONDS));
    expect_completion(&fixture, &fixture.server, port, &iosb, ASYNC_STATUS_SUCCESS, 0);
    CHECK(!event_signaled(&fixture.server_delivery, EVENT_KERNEL, 0));
    CHECK(async_queue_get_result(fixture.queue, SERVER_PID, pending.id, &iosb) == RUNTIME_STATUS_NOT_FOUND);
    stop_fixture(&fixture);
}

static void test_backpressure_peek_and_broken_write(void)
{
    Fixture fixture;
    start_fixture(&fixture);
    ServerHandle server = create_server(&fixture, NAMED_PIPE_READ_ACCESS);
    ServerHandle client = open_client(&fixture, NAMED_PIPE_WRITE_ACCESS, true);
    ServerHandle port = associate_port(&fixture, &fixture.client, client);
    expect_result(named_pipes_write(fixture.runtime, &fixture.client, client, "abcdefg", 7), ASYNC_STATUS_SUCCESS, 5);
    expect_result(named_pipes_write(fixture.runtime, &fixture.client, client, "fgh", 3), ASYNC_STATUS_PENDING, 0);

    AsyncResult cancelled_iosb = {ASYNC_STATUS_PENDING, 0};
    AsyncRegistration cancelled = registration(client, ASYNC_WRITE, 1, EVENT_SECOND, &cancelled_iosb);
    arm_transfer(&fixture, &fixture.client, cancelled);
    AsyncResult written = {ASYNC_STATUS_PENDING, 0};
    AsyncSubmission pending = arm_transfer(&fixture, &fixture.client,
                                          registration(client, ASYNC_WRITE, 3, EVENT_FIRST, &written));
    cancel_transfer(&fixture, &fixture.client, &cancelled);
    CHECK(event_signaled(&fixture.client_delivery, EVENT_SECOND, WAIT_NANOSECONDS));
    expect_completion(&fixture, &fixture.client, port, &cancelled_iosb, ASYNC_STATUS_CANCELLED, 0);
    CHECK(!event_signaled(&fixture.client_delivery, EVENT_KERNEL, 0));

    char buffer[8];
    NamedPipeIoctlRequest request = {
        .code = NAMED_PIPE_FSCTL_PEEK, .registration.handle = server, .buffer = buffer, .capacity = 3
    };
    NamedPipeIoctlReply peek = ioctl_pipe(&fixture, &fixture.server, request);
    expect_result(peek.submission.result, ASYNC_STATUS_SUCCESS, 3);
    CHECK(!memcmp(buffer, "abc", 3) && peek.peek.bytes_available == 5 && !peek.peek.message_count);
    expect_result(named_pipes_read(fixture.runtime, &fixture.server, server, buffer, 2), ASYNC_STATUS_SUCCESS, 2);
    CHECK(!memcmp(buffer, "ab", 2));
    AsyncOperation retry = take_retry(&fixture, &fixture.client, &fixture.client_delivery, pending.id);
    char write_buffer[] = "fgh";
    AsyncResult result;
    size_t transferred = 0;
    CHECK(named_pipes_retry(fixture.runtime, &fixture.client, &retry, write_buffer, 3, &transferred, &result)
          == RUNTIME_STATUS_OK);
    expect_result(result, ASYNC_STATUS_PENDING, 2);
    CHECK(!event_signaled(&fixture.client_delivery, EVENT_FIRST, 0));
    expect_result(written, ASYNC_STATUS_PENDING, 0);
    request.capacity = sizeof(buffer);
    peek = ioctl_pipe(&fixture, &fixture.server, request);
    expect_result(peek.submission.result, ASYNC_STATUS_SUCCESS, 5);
    CHECK(!memcmp(buffer, "cdefg", 5));

    expect_result(named_pipes_read(fixture.runtime, &fixture.server, server, buffer, 1), ASYNC_STATUS_SUCCESS, 1);
    CHECK(buffer[0] == 'c');
    retry = take_retry(&fixture, &fixture.client, &fixture.client_delivery, pending.id);
    CHECK(named_pipes_retry(fixture.runtime, &fixture.client, &retry, write_buffer, 3, &transferred, &result)
          == RUNTIME_STATUS_OK);
    expect_result(result, ASYNC_STATUS_SUCCESS, 3);
    CHECK(event_signaled(&fixture.client_delivery, EVENT_FIRST, WAIT_NANOSECONDS));
    expect_completion(&fixture, &fixture.client, port, &written, ASYNC_STATUS_SUCCESS, 3);
    peek = ioctl_pipe(&fixture, &fixture.server, request);
    CHECK(!memcmp(buffer, "defgh", 5) && peek.peek.bytes_available == 5);

    pending = arm_transfer(&fixture, &fixture.client, registration(client, ASYNC_WRITE, 3, EVENT_FIRST, &written));
    CHECK(named_pipes_close(fixture.runtime, &fixture.server, server) == RUNTIME_STATUS_OK);
    retry = take_retry(&fixture, &fixture.client, &fixture.client_delivery, pending.id);
    expect_result(retry_once(&fixture, &fixture.client, &retry, write_buffer, 3), NAMED_PIPE_STATUS_PIPE_BROKEN, 0);
    expect_completion(&fixture, &fixture.client, port, &written, NAMED_PIPE_STATUS_PIPE_BROKEN, 0);
    stop_fixture(&fixture);
}

static void test_fifo_and_rearm(void)
{
    Fixture fixture;
    start_fixture(&fixture);
    ServerHandle server = create_server(&fixture, NAMED_PIPE_READ_ACCESS);
    ServerHandle client = open_client(&fixture, NAMED_PIPE_WRITE_ACCESS, false);
    AsyncResult first_iosb = {ASYNC_STATUS_PENDING, 0};
    AsyncResult second_iosb = {ASYNC_STATUS_PENDING, 0};
    AsyncSubmission first = arm_transfer(&fixture, &fixture.server,
                                         registration(server, ASYNC_READ, 2, EVENT_FIRST, &first_iosb));
    AsyncSubmission second = arm_transfer(&fixture, &fixture.server,
                                          registration(server, ASYNC_READ, 1, EVENT_SECOND, &second_iosb));
    expect_result(named_pipes_write(fixture.runtime, &fixture.client, client, "xyz", 1), ASYNC_STATUS_SUCCESS, 1);
    AsyncOperation retry = take_retry(&fixture, &fixture.server, &fixture.server_delivery, first.id);
    char buffer[2];
    expect_result(named_pipes_read(fixture.runtime, &fixture.server, server, buffer, 1), ASYNC_STATUS_SUCCESS, 1);
    expect_result(retry_once(&fixture, &fixture.server, &retry, buffer, sizeof(buffer)), ASYNC_STATUS_PENDING, 0);
    CHECK(!event_signaled(&fixture.server_delivery, EVENT_FIRST, 0));

    expect_result(named_pipes_write(fixture.runtime, &fixture.client, client, "abc", 3), ASYNC_STATUS_SUCCESS, 3);
    retry = take_retry(&fixture, &fixture.server, &fixture.server_delivery, first.id);
    expect_result(retry_once(&fixture, &fixture.server, &retry, buffer, sizeof(buffer)), ASYNC_STATUS_SUCCESS, 2);
    CHECK(event_signaled(&fixture.server_delivery, EVENT_FIRST, WAIT_NANOSECONDS));
    expect_result(first_iosb, ASYNC_STATUS_SUCCESS, 2);
    CHECK(!memcmp(buffer, "ab", 2));

    retry = take_retry(&fixture, &fixture.server, &fixture.server_delivery, second.id);
    expect_result(retry_once(&fixture, &fixture.server, &retry, buffer, 1), ASYNC_STATUS_SUCCESS, 1);
    CHECK(event_signaled(&fixture.server_delivery, EVENT_SECOND, WAIT_NANOSECONDS));
    expect_result(second_iosb, ASYNC_STATUS_SUCCESS, 1);
    CHECK(buffer[0] == 'c');
    stop_fixture(&fixture);
}

static void test_message_framing(void)
{
    Fixture fixture;
    start_fixture(&fixture);
    NamedPipeCreateRequest request = server_request(NAMED_PIPE_READ_ACCESS | NAMED_PIPE_WRITE_ACCESS, 1);
    request.message_type = true;
    request.message_read = true;
    NamedPipeOpenReply created = create_pipe(&fixture, request);
    CHECK(created.status == ASYNC_STATUS_SUCCESS);
    ServerHandle server = created.handle;
    ServerHandle client = open_client(&fixture, NAMED_PIPE_READ_ACCESS | NAMED_PIPE_WRITE_ACCESS, true);
    expect_result(named_pipes_write(fixture.runtime, &fixture.client, client, "abc", 3), ASYNC_STATUS_SUCCESS, 3);
    expect_result(named_pipes_write(fixture.runtime, &fixture.client, client, "XYZ", 3), ASYNC_STATUS_PENDING, 0);
    expect_result(named_pipes_write(fixture.runtime, &fixture.client, client, "de", 2), ASYNC_STATUS_SUCCESS, 2);
    char buffer[8];
    NamedPipeIoctlRequest peek_request = {
        .code = NAMED_PIPE_FSCTL_PEEK, .registration.handle = server, .buffer = buffer, .capacity = sizeof(buffer)
    };
    NamedPipeIoctlReply peek = ioctl_pipe(&fixture, &fixture.server, peek_request);
    expect_result(peek.submission.result, ASYNC_STATUS_SUCCESS, 3);
    CHECK(peek.peek.message_count == 2 && peek.peek.message_length == 3 && peek.peek.bytes_available == 5);
    CHECK(!memcmp(buffer, "abc", 3));

    expect_result(named_pipes_read(fixture.runtime, &fixture.server, server, buffer, 2),
                  NAMED_PIPE_STATUS_BUFFER_OVERFLOW, 2);
    CHECK(!memcmp(buffer, "ab", 2));
    expect_result(named_pipes_read(fixture.runtime, &fixture.server, server, buffer, sizeof(buffer)),
                  ASYNC_STATUS_SUCCESS, 1);
    CHECK(buffer[0] == 'c');
    expect_result(named_pipes_write(fixture.runtime, &fixture.client, client, "fgh", 3), ASYNC_STATUS_SUCCESS, 3);
    peek = ioctl_pipe(&fixture, &fixture.server, peek_request);
    CHECK(peek.peek.message_count == 2 && peek.peek.message_length == 2 && peek.peek.bytes_available == 5);
    NamedPipeSetInfoRequest mode = {.handle = server, .message_read = false};
    AsyncNtStatus status;
    send_request(&fixture, &fixture.server, NAMED_PIPE_OPCODE_SET_INFO, &mode, sizeof(mode), &status, sizeof(status));
    CHECK(status == ASYNC_STATUS_SUCCESS);
    expect_result(named_pipes_read(fixture.runtime, &fixture.server, server, buffer, sizeof(buffer)),
                  ASYNC_STATUS_SUCCESS, 5);
    CHECK(!memcmp(buffer, "defgh", 5));
    peek = ioctl_pipe(&fixture, &fixture.server, peek_request);
    CHECK(!peek.peek.message_count && !peek.peek.message_length && !peek.peek.bytes_available);

    expect_result(named_pipes_write(fixture.runtime, &fixture.server, server, "12345", 5), ASYNC_STATUS_SUCCESS, 5);
    expect_result(named_pipes_read(fixture.runtime, &fixture.client, client, buffer, sizeof(buffer)),
                  ASYNC_STATUS_SUCCESS, 5);
    CHECK(!memcmp(buffer, "12345", 5));
    stop_fixture(&fixture);
}

static AsyncNtStatus wait_for_pipe(Fixture *fixture, NamedPipeName name, uint64_t timeout)
{
    NamedPipeIoctlRequest request = {
        .code = NAMED_PIPE_FSCTL_WAIT, .name = name, .timeout_nanoseconds = timeout
    };
    return ioctl_pipe(fixture, &fixture->client, request).submission.result.status;
}

typedef struct WaitingClient {
    Fixture *fixture;
    AsyncNtStatus status;
} WaitingClient;

static void *waiting_client(void *context)
{
    WaitingClient *waiting = context;
    waiting->status = wait_for_pipe(waiting->fixture, PIPE_NAME(client_name), WAIT_NANOSECONDS);
    return NULL;
}

static void test_listen_after_client_close_and_disconnect(void)
{
    Fixture fixture;
    start_fixture(&fixture);
    ServerHandle server = create_server(&fixture, NAMED_PIPE_READ_ACCESS);
    AsyncResult first_iosb = {ASYNC_STATUS_PENDING, 0};
    AsyncSubmission first = listen_on_pipe(&fixture, server, &first_iosb);
    CHECK(first.id && first.result.status == ASYNC_STATUS_PENDING);
    ServerHandle client = open_client(&fixture, NAMED_PIPE_WRITE_ACCESS, false);
    CHECK(event_signaled(&fixture.server_delivery, EVENT_FIRST, WAIT_NANOSECONDS));
    expect_result(first_iosb, ASYNC_STATUS_SUCCESS, 0);

    char buffer[2];
    expect_result(named_pipes_write(fixture.runtime, &fixture.client, client, "ab", 2), ASYNC_STATUS_SUCCESS, 2);
    expect_result(named_pipes_read(fixture.runtime, &fixture.server, server, buffer, 1), ASYNC_STATUS_SUCCESS, 1);
    CHECK(buffer[0] == 'a');
    CHECK(named_pipes_close(fixture.runtime, &fixture.client, client) == RUNTIME_STATUS_OK);
    AsyncResult second_iosb = {ASYNC_STATUS_PENDING, 0};
    expect_result(listen_on_pipe(&fixture, server, &second_iosb).result, NAMED_PIPE_STATUS_PIPE_CLOSING, 0);
    expect_result(second_iosb, ASYNC_STATUS_PENDING, 0);
    CHECK(event_signaled(&fixture.server_delivery, EVENT_FIRST, 0));
    NamedPipeIoctlRequest disconnect = {.code = NAMED_PIPE_FSCTL_DISCONNECT, .registration.handle = server};
    expect_result(ioctl_pipe(&fixture, &fixture.server, disconnect).submission.result, ASYNC_STATUS_SUCCESS, 0);
    CHECK(open_pipe(&fixture, NAMED_PIPE_WRITE_ACCESS, false).status == NAMED_PIPE_STATUS_PIPE_NOT_AVAILABLE);

    AsyncSubmission second = listen_on_pipe(&fixture, server, &second_iosb);
    CHECK(second.id && second.id != first.id && second.result.status == ASYNC_STATUS_PENDING);
    CHECK(!event_signaled(&fixture.server_delivery, EVENT_FIRST, 0));
    ServerHandle second_client = open_client(&fixture, NAMED_PIPE_WRITE_ACCESS, false);
    CHECK(event_signaled(&fixture.server_delivery, EVENT_FIRST, WAIT_NANOSECONDS));
    expect_result(second_iosb, ASYNC_STATUS_SUCCESS, 0);
    expect_result(named_pipes_write(fixture.runtime, &fixture.client, second_client, "cd", 2),
                  ASYNC_STATUS_SUCCESS, 2);
    expect_result(named_pipes_read(fixture.runtime, &fixture.server, server, buffer, sizeof(buffer)),
                  ASYNC_STATUS_SUCCESS, sizeof(buffer));
    CHECK(!memcmp(buffer, "cd", sizeof(buffer)));
    stop_fixture(&fixture);
}

static void test_namespace_and_reconnect(void)
{
    Fixture fixture;
    start_fixture(&fixture);
    NamedPipeCreateRequest request = server_request(NAMED_PIPE_READ_ACCESS, 2);
    CHECK(wait_for_pipe(&fixture, PIPE_NAME(missing_name), UINT64_MAX) == NAMED_PIPE_STATUS_NAME_NOT_FOUND);
    NamedPipeOpenReply first = create_pipe(&fixture, request);
    NamedPipeOpenReply second = create_pipe(&fixture, request);
    CHECK(first.status == ASYNC_STATUS_SUCCESS && second.status == ASYNC_STATUS_SUCCESS);
    CHECK(first.handle != second.handle);
    CHECK(create_pipe(&fixture, request).status == NAMED_PIPE_STATUS_INSTANCE_NOT_AVAILABLE);
    CHECK(open_pipe(&fixture, NAMED_PIPE_READ_ACCESS, false).status == NAMED_PIPE_STATUS_ACCESS_DENIED);
    CHECK(wait_for_pipe(&fixture, PIPE_NAME(client_name), 0) == ASYNC_STATUS_SUCCESS);
    ServerHandle first_client = open_client(&fixture, NAMED_PIPE_WRITE_ACCESS, true);
    ServerHandle second_client = open_client(&fixture, NAMED_PIPE_WRITE_ACCESS, true);
    CHECK(open_pipe(&fixture, NAMED_PIPE_WRITE_ACCESS, true).status == NAMED_PIPE_STATUS_PIPE_NOT_AVAILABLE);
    CHECK(wait_for_pipe(&fixture, PIPE_NAME(client_name), 1000000) == NAMED_PIPE_STATUS_IO_TIMEOUT);
    expect_result(named_pipes_write(fixture.runtime, &fixture.client, first_client, "2", 1), ASYNC_STATUS_SUCCESS, 1);
    expect_result(named_pipes_write(fixture.runtime, &fixture.client, second_client, "1", 1), ASYNC_STATUS_SUCCESS, 1);
    char byte;
    expect_result(named_pipes_read(fixture.runtime, &fixture.server, first.handle, &byte, 1), ASYNC_STATUS_SUCCESS, 1);
    CHECK(byte == '1');
    expect_result(named_pipes_read(fixture.runtime, &fixture.server, second.handle, &byte, 1), ASYNC_STATUS_SUCCESS, 1);
    CHECK(byte == '2');

    NamedPipeIoctlRequest disconnect = {.code = NAMED_PIPE_FSCTL_DISCONNECT, .registration.handle = second.handle};
    expect_result(ioctl_pipe(&fixture, &fixture.server, disconnect).submission.result, ASYNC_STATUS_SUCCESS, 0);
    expect_result(named_pipes_write(fixture.runtime, &fixture.client, first_client, "3", 1),
                  NAMED_PIPE_STATUS_PIPE_DISCONNECTED, 0);
    CHECK(wait_for_pipe(&fixture, PIPE_NAME(client_name), 0) == NAMED_PIPE_STATUS_IO_TIMEOUT);
    WaitingClient waiting = {.fixture = &fixture};
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, waiting_client, &waiting));
    AsyncResult iosb = {ASYNC_STATUS_PENDING, 0};
    AsyncSubmission pending = listen_on_pipe(&fixture, second.handle, &iosb);
    CHECK(pending.id && pending.result.status == ASYNC_STATUS_PENDING);
    CHECK(!pthread_join(thread, NULL));
    CHECK(waiting.status == ASYNC_STATUS_SUCCESS);
    open_client(&fixture, NAMED_PIPE_WRITE_ACCESS, false);
    CHECK(event_signaled(&fixture.server_delivery, EVENT_FIRST, WAIT_NANOSECONDS));
    expect_result(iosb, ASYNC_STATUS_SUCCESS, 0);
    expect_result(named_pipes_write(fixture.runtime, &fixture.client, first_client, "4", 1),
                  NAMED_PIPE_STATUS_PIPE_DISCONNECTED, 0);
    stop_fixture(&fixture);
}

static void test_inherited_pipe_endpoints(void)
{
    Fixture fixture;
    start_fixture(&fixture);
    ServerHandle reader = create_server(&fixture, NAMED_PIPE_READ_ACCESS);
    ServerHandle writer = open_client(&fixture, NAMED_PIPE_WRITE_ACCESS, true);
    ServerHandle inherited_writer;
    CHECK(named_pipes_inherit(fixture.runtime, &fixture.client, writer, &fixture.server,
                              &inherited_writer) == RUNTIME_STATUS_OK);
    CHECK(named_pipes_close(fixture.runtime, &fixture.client, writer) == RUNTIME_STATUS_OK);
    char content;
    expect_result(named_pipes_read(fixture.runtime, &fixture.server, reader, &content, 1),
                  ASYNC_STATUS_PENDING, 0);
    expect_result(named_pipes_write(fixture.runtime, &fixture.server, inherited_writer, "a", 1),
                  ASYNC_STATUS_SUCCESS, 1);
    expect_result(named_pipes_read(fixture.runtime, &fixture.server, reader, &content, 1),
                  ASYNC_STATUS_SUCCESS, 1);
    CHECK(content == 'a');

    ServerHandle inherited_reader;
    CHECK(named_pipes_inherit(fixture.runtime, &fixture.server, reader, &fixture.client,
                              &inherited_reader) == RUNTIME_STATUS_OK);
    CHECK(named_pipes_close(fixture.runtime, &fixture.server, reader) == RUNTIME_STATUS_OK);
    expect_result(named_pipes_write(fixture.runtime, &fixture.server, inherited_writer, "b", 1),
                  ASYNC_STATUS_SUCCESS, 1);
    expect_result(named_pipes_read(fixture.runtime, &fixture.client, inherited_reader, &content, 1),
                  ASYNC_STATUS_SUCCESS, 1);
    CHECK(content == 'b');
    CHECK(named_pipes_close(fixture.runtime, &fixture.server, inherited_writer) == RUNTIME_STATUS_OK);
    expect_result(named_pipes_read(fixture.runtime, &fixture.client, inherited_reader, &content, 1),
                  NAMED_PIPE_STATUS_PIPE_BROKEN, 0);
    CHECK(named_pipes_close(fixture.runtime, &fixture.client, inherited_reader) == RUNTIME_STATUS_OK);
    stop_fixture(&fixture);
}

static void test_process_exit_and_read_eof(void)
{
    Fixture fixture;
    start_fixture(&fixture);
    ServerHandle server = create_server(&fixture, NAMED_PIPE_READ_ACCESS);
    ServerHandle client = open_client(&fixture, NAMED_PIPE_WRITE_ACCESS, true);
    char buffer[5];
    expect_result(named_pipes_write(fixture.runtime, &fixture.client, client, "12345", 5), ASYNC_STATUS_SUCCESS, 5);
    AsyncResult cancelled = {ASYNC_STATUS_PENDING, 0};
    arm_transfer(&fixture, &fixture.client, registration(client, ASYNC_WRITE, 1, EVENT_FIRST, &cancelled));
    expect_result(named_pipes_write(fixture.runtime, &fixture.server, client, "x", 1),
                  NAMED_PIPE_STATUS_INVALID_HANDLE, 0);
    CHECK(named_pipes_close(fixture.runtime, &fixture.server, client) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(runtime_notify_process_exited(fixture.runtime, &fixture.client) == RUNTIME_STATUS_OK);
    CHECK(event_signaled(&fixture.client_delivery, EVENT_FIRST, WAIT_NANOSECONDS));
    expect_result(cancelled, ASYNC_STATUS_CANCELLED, 0);
    expect_result(named_pipes_write(fixture.runtime, &fixture.client, client, "x", 1),
                  NAMED_PIPE_STATUS_INVALID_HANDLE, 0);
    expect_result(named_pipes_read(fixture.runtime, &fixture.server, server, buffer, sizeof(buffer)),
                  ASYNC_STATUS_SUCCESS, 5);
    CHECK(!memcmp(buffer, "12345", 5));
    AsyncResult eof = {ASYNC_STATUS_PENDING, 0};
    AsyncSubmission pending = arm_transfer(&fixture, &fixture.server,
                                           registration(server, ASYNC_READ, sizeof(buffer), EVENT_FIRST, &eof));
    AsyncOperation retry = take_retry(&fixture, &fixture.server, &fixture.server_delivery, pending.id);
    expect_result(retry_once(&fixture, &fixture.server, &retry, buffer, sizeof(buffer)),
                  NAMED_PIPE_STATUS_PIPE_BROKEN, 0);
    CHECK(event_signaled(&fixture.server_delivery, EVENT_FIRST, WAIT_NANOSECONDS));
    expect_result(eof, NAMED_PIPE_STATUS_PIPE_BROKEN, 0);
    CHECK(runtime_notify_process_exited(fixture.runtime, &fixture.server) == RUNTIME_STATUS_OK);
    close_delivery(&fixture.client_delivery);
    close_delivery(&fixture.server_delivery);
    CHECK(runtime_destroy(fixture.runtime) == RUNTIME_STATUS_OK);
}

int main(void)
{
    test_preconnected_read_and_cancel();
    test_listener_completion_and_cancellation();
    test_backpressure_peek_and_broken_write();
    test_fifo_and_rearm();
    test_message_framing();
    test_namespace_and_reconnect();
    test_listen_after_client_close_and_disconnect();
    test_inherited_pipe_endpoints();
    test_process_exit_and_read_eof();
    return EXIT_SUCCESS;
}
