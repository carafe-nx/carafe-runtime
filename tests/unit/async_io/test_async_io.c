#include "async_io.h"
#include "runtime.h"
#include "synchronization.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition)                                                          \
    do {                                                                          \
        if (!(condition)) {                                                       \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);        \
            exit(EXIT_FAILURE);                                                    \
        }                                                                         \
    } while (0)

enum {
    FIRST_PID = 71,
    SECOND_PID = 72,
    FIRST_THREAD = 81,
    SECOND_THREAD = 82,
    TEST_HANDLE = 91,
    SECOND_HANDLE = 92,
    EVENT_HANDLE = 101,
    FIRST_IOSB = 111,
    SECOND_IOSB = 112,
    TEST_APC = 121,
    APC_CONTEXT = 131,
    COMPLETION_KEY = 141,
    TIMEOUT_NANOSECONDS = 10000000
};

#define TEST_IO_FAILURE UINT32_C(0xc0000001)

typedef struct Observer {
    char trace[64];
    size_t trace_size;
    AsyncResult last_result;
    AsyncOperation last_operation;
    AsyncResult start_result;
    AsyncResult ready_result;
    size_t released_endpoints;
} Observer;

struct GuestProcess {
    uint32_t identity;
};

static void observe(Observer *observer, const AsyncOperation *operation, char action)
{
    CHECK(observer->trace_size + 1 < sizeof(observer->trace));
    observer->trace[observer->trace_size++] = action;
    observer->trace[observer->trace_size] = '\0';
    observer->last_operation = *operation;
}

static void clear_trace(Observer *observer)
{
    observer->trace_size = 0;
    observer->trace[0] = '\0';
}

static AsyncResult start_operation(void *context, const AsyncOperation *operation)
{
    Observer *observer = context;
    observe(observer, operation, 'S');
    return observer->start_result;
}

static AsyncResult ready_operation(void *context, const AsyncOperation *operation)
{
    Observer *observer = context;
    observe(observer, operation, 'R');
    return observer->ready_result;
}

static void cancel_operation(void *context, const AsyncOperation *operation)
{
    observe(context, operation, 'C');
}

static void complete_operation(void *context, const AsyncOperation *operation, const AsyncResult *result)
{
    Observer *observer = context;
    observe(observer, operation, 'F');
    observer->last_result = *result;
}

static void release_endpoint(void *context)
{
    Observer *observer = context;
    ++observer->released_endpoints;
}

static void write_iosb(void *context, const AsyncOperation *operation, const AsyncResult *result)
{
    Observer *observer = context;
    observe(observer, operation, 'I');
    observer->last_result = *result;
}

static void reset_event(void *context, const AsyncOperation *operation)
{
    observe(context, operation, 'E');
}

static void signal_event(void *context, const AsyncOperation *operation)
{
    observe(context, operation, 'G');
}

static void queue_user_apc(void *context, const AsyncOperation *operation, const AsyncResult *result)
{
    Observer *observer = context;
    CHECK(observer->last_result.status == result->status && observer->last_result.information == result->information);
    observe(observer, operation, 'A');
}

static void wake_system_apc(void *context, const AsyncOperation *operation)
{
    observe(context, operation, 'W');
}

static const AsyncEndpointOps endpoint_operations = {
    start_operation, ready_operation, cancel_operation, complete_operation, release_endpoint
};

static const AsyncDeliveryOps delivery_operations = {
    .write_iosb = write_iosb, .reset_event = reset_event, .signal_event = signal_event,
    .queue_user_apc = queue_user_apc, .wake_system_apc = wake_system_apc
};

static AsyncRegistration read_registration(void)
{
    return (AsyncRegistration){
        .handle = TEST_HANDLE, .event = EVENT_HANDLE, .iosb = FIRST_IOSB, .apc = TEST_APC,
        .apc_context = APC_CONTEXT, .thread_id = FIRST_THREAD, .direction = ASYNC_READ
    };
}

static AsyncQueue *create_queue(void)
{
    AsyncQueue *queue = NULL;
    CHECK(async_queue_create(&queue) == RUNTIME_STATUS_OK);
    return queue;
}

static AsyncEndpointId register_endpoint(AsyncQueue *queue, uint32_t process_id, ServerHandle handle,
                                         Observer *observer)
{
    AsyncEndpointId endpoint_id;
    CHECK(async_poller_register(async_queue_poller(queue), process_id, handle,
                                ASYNC_READ | ASYNC_WRITE | ASYNC_LISTEN, true, &endpoint_operations,
                                observer, &endpoint_id) == RUNTIME_STATUS_OK);
    return endpoint_id;
}

static AsyncSubmission submit(AsyncQueue *queue, uint32_t process_id, const AsyncRegistration *registration,
                               Observer *observer)
{
    AsyncSubmission submission;
    CHECK(async_queue_register(queue, process_id, registration, &delivery_operations,
                               observer, &submission) == RUNTIME_STATUS_OK);
    return submission;
}

static AsyncOperation take_ready(AsyncQueue *queue, uint32_t process_id, uint32_t thread_id)
{
    AsyncOperation operation;
    AsyncResult result;
    CHECK(async_queue_take_ready(queue, process_id, thread_id, &operation, &result) == RUNTIME_STATUS_OK);
    CHECK(result.status == ASYNC_STATUS_ALERTED);
    return operation;
}

static void test_pending_retry_and_apc_order(void)
{
    Observer observer = {.start_result = {ASYNC_STATUS_PENDING, 0}, .ready_result = {ASYNC_STATUS_ALERTED, 0}};
    AsyncQueue *queue = create_queue();
    AsyncPoller *poller = async_queue_poller(queue);
    AsyncEndpointId endpoint_id = register_endpoint(queue, FIRST_PID, TEST_HANDLE, &observer);
    AsyncRegistration registration = read_registration();

    AsyncSubmission first = submit(queue, FIRST_PID, &registration, &observer);
    registration.iosb = SECOND_IOSB;
    AsyncSubmission second = submit(queue, FIRST_PID, &registration, &observer);
    CHECK(first.id && second.id > first.id);
    CHECK(first.result.status == ASYNC_STATUS_PENDING && second.result.status == ASYNC_STATUS_PENDING);
    CHECK(strcmp(observer.trace, "ESE") == 0);
    CHECK(!async_io_any_ready(queue));

    CHECK(async_poller_notify(poller, endpoint_id, ASYNC_READ) == RUNTIME_STATUS_OK);
    CHECK(async_io_any_ready(queue) && async_io_any_ready(queue));
    AsyncOperation operation;
    AsyncResult result;
    CHECK(async_queue_take_ready(queue, SECOND_PID, FIRST_THREAD, &operation, &result) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(async_queue_take_ready(queue, FIRST_PID, SECOND_THREAD, &operation, &result) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(take_ready(queue, FIRST_PID, FIRST_THREAD).id == first.id);
    CHECK(!async_io_any_ready(queue));
    CHECK(async_poller_notify(poller, endpoint_id, ASYNC_READ) == RUNTIME_STATUS_OK);
    CHECK(async_queue_take_ready(queue, FIRST_PID, FIRST_THREAD, &operation, &result) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(strcmp(observer.trace, "ESERW") == 0);

    CHECK(async_queue_set_result(queue, FIRST_PID, first.id, (AsyncResult){ASYNC_STATUS_PENDING, 0},
                                 false) == RUNTIME_STATUS_OK);
    CHECK(async_queue_get_result(queue, FIRST_PID, first.id, &result) == RUNTIME_STATUS_OK);
    CHECK(result.status == ASYNC_STATUS_PENDING);
    CHECK(async_poller_notify(poller, endpoint_id, ASYNC_READ) == RUNTIME_STATUS_OK);
    CHECK(take_ready(queue, FIRST_PID, FIRST_THREAD).id == first.id);
    CHECK(async_queue_set_result(queue, FIRST_PID, first.id, (AsyncResult){ASYNC_STATUS_SUCCESS, 17},
                                 false) == RUNTIME_STATUS_OK);
    CHECK(observer.last_result.information == 17 && observer.last_operation.registration.iosb == FIRST_IOSB);
    CHECK(strcmp(observer.trace, "ESERWRWIFAG") == 0);
    CHECK(async_queue_get_result(queue, FIRST_PID, first.id, &result) == RUNTIME_STATUS_NOT_FOUND);

    CHECK(async_poller_notify(poller, endpoint_id, ASYNC_READ) == RUNTIME_STATUS_OK);
    CHECK(take_ready(queue, FIRST_PID, FIRST_THREAD).id == second.id);
    CHECK(async_queue_set_result(queue, FIRST_PID, second.id, (AsyncResult){ASYNC_STATUS_SUCCESS, 21},
                                 false) == RUNTIME_STATUS_OK);
    CHECK(strcmp(observer.trace, "ESERWRWIFAGRWIFAG") == 0);
    async_queue_destroy(queue);
}

static void test_immediate_and_direct_completion(void)
{
    Observer observer = {.start_result = {ASYNC_STATUS_SUCCESS, 12}};
    AsyncQueue *queue = create_queue();
    register_endpoint(queue, FIRST_PID, TEST_HANDLE, &observer);
    AsyncRegistration registration = read_registration();

    AsyncSubmission submission = submit(queue, FIRST_PID, &registration, &observer);
    CHECK(submission.id == 0 && submission.result.information == 12);
    CHECK(strcmp(observer.trace, "ESIFAG") == 0);

    clear_trace(&observer);
    observer.start_result = (AsyncResult){TEST_IO_FAILURE, 0};
    submission = submit(queue, FIRST_PID, &registration, &observer);
    CHECK(submission.id == 0 && submission.result.status == TEST_IO_FAILURE);
    CHECK(strcmp(observer.trace, "ESIF") == 0);

    clear_trace(&observer);
    observer.start_result = (AsyncResult){ASYNC_STATUS_ALERTED, 0};
    submission = submit(queue, FIRST_PID, &registration, &observer);
    CHECK(submission.id && submission.result.status == ASYNC_STATUS_ALERTED);
    CHECK(async_queue_set_result(queue, FIRST_PID, submission.id, (AsyncResult){TEST_IO_FAILURE, 0},
                                 true) == RUNTIME_STATUS_OK);
    CHECK(strcmp(observer.trace, "ESIFAG") == 0);
    async_queue_destroy(queue);
}

static void test_cancel_by_iosb_handle_and_pid(void)
{
    Observer first_observer = {.start_result = {ASYNC_STATUS_PENDING, 0}};
    Observer second_observer = {.start_result = {ASYNC_STATUS_PENDING, 0}};
    AsyncQueue *queue = create_queue();
    register_endpoint(queue, FIRST_PID, TEST_HANDLE, &first_observer);
    register_endpoint(queue, FIRST_PID, SECOND_HANDLE, &first_observer);
    register_endpoint(queue, SECOND_PID, TEST_HANDLE, &second_observer);
    AsyncRegistration registration = read_registration();
    AsyncSubmission first = submit(queue, FIRST_PID, &registration, &first_observer);
    AsyncSubmission foreign = submit(queue, SECOND_PID, &registration, &second_observer);
    registration.iosb = SECOND_IOSB;
    registration.thread_id = SECOND_THREAD;
    AsyncSubmission second = submit(queue, FIRST_PID, &registration, &first_observer);
    registration.handle = SECOND_HANDLE;
    AsyncSubmission unrelated = submit(queue, FIRST_PID, &registration, &first_observer);

    size_t count;
    CHECK(async_queue_cancel(queue, FIRST_PID, TEST_HANDLE, FIRST_IOSB, SECOND_THREAD, &count)
          == RUNTIME_STATUS_NOT_FOUND && count == 0);
    CHECK(async_queue_cancel(queue, FIRST_PID, TEST_HANDLE, FIRST_IOSB, FIRST_THREAD, &count)
          == RUNTIME_STATUS_OK && count == 1);
    CHECK(first_observer.last_result.status == ASYNC_STATUS_CANCELLED);
    CHECK(first_observer.last_operation.id == first.id);
    CHECK(strcmp(first_observer.trace, "ESEESCIFAG") == 0);

    CHECK(async_queue_cancel(queue, FIRST_PID, TEST_HANDLE, 0, 0, &count) == RUNTIME_STATUS_OK && count == 1);
    CHECK(first_observer.last_operation.id == second.id);
    CHECK(second_observer.last_result.status != ASYNC_STATUS_CANCELLED);
    AsyncResult result;
    CHECK(async_queue_get_result(queue, FIRST_PID, unrelated.id, &result) == RUNTIME_STATUS_OK);
    CHECK(async_queue_get_result(queue, SECOND_PID, foreign.id, &result) == RUNTIME_STATUS_OK);
    CHECK(async_queue_get_result(queue, FIRST_PID, foreign.id, &result) == RUNTIME_STATUS_NOT_FOUND);

    CHECK(async_queue_cancel_process(queue, FIRST_PID, &count) == RUNTIME_STATUS_OK && count == 1);
    CHECK(first_observer.last_operation.id == unrelated.id && first_observer.last_result.status == ASYNC_STATUS_CANCELLED);
    CHECK(async_queue_get_result(queue, SECOND_PID, foreign.id, &result) == RUNTIME_STATUS_OK);
    async_queue_destroy(queue);
}

static void test_shared_readiness_dispatch(void)
{
    Observer listener = {.start_result = {ASYNC_STATUS_PENDING, 0}, .ready_result = {ASYNC_STATUS_SUCCESS, 0}};
    Observer stream = {.start_result = {ASYNC_STATUS_PENDING, 0}, .ready_result = {ASYNC_STATUS_ALERTED, 0}};
    AsyncQueue *queue = create_queue();
    AsyncPoller *poller = async_queue_poller(queue);
    AsyncEndpointId listener_id = register_endpoint(queue, FIRST_PID, TEST_HANDLE, &listener);
    AsyncEndpointId stream_id = register_endpoint(queue, SECOND_PID, TEST_HANDLE, &stream);
    AsyncRegistration registration = read_registration();
    AsyncSubmission read = submit(queue, SECOND_PID, &registration, &stream);
    registration.direction = ASYNC_WRITE;
    AsyncSubmission write = submit(queue, SECOND_PID, &registration, &stream);
    registration.direction = ASYNC_LISTEN;
    AsyncSubmission listen = submit(queue, FIRST_PID, &registration, &listener);

    CHECK(async_poller_notify(poller, listener_id, ASYNC_READ) == RUNTIME_STATUS_OK);
    CHECK(strcmp(listener.trace, "ES") == 0 && strcmp(stream.trace, "ESES") == 0);
    CHECK(async_poller_notify(poller, listener_id, ASYNC_LISTEN) == RUNTIME_STATUS_OK);
    CHECK(strcmp(listener.trace, "ESRIFAG") == 0 && strcmp(stream.trace, "ESES") == 0);
    CHECK(listener.last_operation.id == listen.id && listener.last_result.status == ASYNC_STATUS_SUCCESS);
    CHECK(async_poller_notify(poller, stream_id, ASYNC_READ | ASYNC_WRITE) == RUNTIME_STATUS_OK);
    CHECK(take_ready(queue, SECOND_PID, FIRST_THREAD).id == read.id);
    CHECK(take_ready(queue, SECOND_PID, FIRST_THREAD).id == write.id);

    CHECK(async_poller_unregister(poller, stream_id) == RUNTIME_STATUS_OK);
    CHECK(stream.released_endpoints == 0);
    CHECK(async_poller_notify(poller, stream_id, ASYNC_READ) == RUNTIME_STATUS_NOT_FOUND);
    AsyncEndpointId replacement = register_endpoint(queue, SECOND_PID, TEST_HANDLE, &stream);
    CHECK(replacement != stream_id);
    CHECK(async_queue_set_result(queue, SECOND_PID, read.id, (AsyncResult){ASYNC_STATUS_SUCCESS, 8}, false)
          == RUNTIME_STATUS_OK);
    CHECK(stream.last_result.status == ASYNC_STATUS_SUCCESS && stream.released_endpoints == 0);
    CHECK(async_queue_set_result(queue, SECOND_PID, write.id, (AsyncResult){ASYNC_STATUS_PENDING, 0}, false)
          == RUNTIME_STATUS_OK);
    CHECK(stream.last_result.status == ASYNC_STATUS_HANDLES_CLOSED && stream.released_endpoints == 1);
    async_queue_destroy(queue);
}

static IoCompletionPacket dequeue_packet(IoCompletionPort *port)
{
    IoCompletionPacket packet;
    IoCompletionWait wait;
    CHECK(io_completion_port_dequeue(port, 0, &packet, &wait) == RUNTIME_STATUS_OK);
    CHECK(wait == IO_COMPLETION_PACKET);
    return packet;
}

static void test_completion_port_association_and_fifo(void)
{
    Observer observer = {.start_result = {ASYNC_STATUS_PENDING, 0}, .ready_result = {ASYNC_STATUS_SUCCESS, 9}};
    AsyncQueue *queue = create_queue();
    AsyncEndpointId endpoint_id = register_endpoint(queue, FIRST_PID, TEST_HANDLE, &observer);
    IoCompletionPort *port;
    CHECK(io_completion_port_create(&port) == RUNTIME_STATUS_OK);
    AsyncRegistration registration = read_registration();
    registration.apc = 0;
    submit(queue, FIRST_PID, &registration, &observer);
    CHECK(async_queue_associate_port(queue, SECOND_PID, TEST_HANDLE, port, COMPLETION_KEY) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(async_queue_associate_port(queue, FIRST_PID, TEST_HANDLE, port, COMPLETION_KEY) == RUNTIME_STATUS_OK);
    CHECK(async_queue_associate_port(queue, FIRST_PID, TEST_HANDLE, port, 0) == RUNTIME_STATUS_ALREADY_EXISTS);
    CHECK(async_poller_notify(async_queue_poller(queue), endpoint_id, ASYNC_READ) == RUNTIME_STATUS_OK);
    size_t depth;
    CHECK(io_completion_port_depth(port, &depth) == RUNTIME_STATUS_OK && depth == 0);

    observer.start_result = (AsyncResult){ASYNC_STATUS_SUCCESS, 6};
    CHECK(io_completion_port_post(port, &(IoCompletionPacket){23, 24, {ASYNC_STATUS_SUCCESS, 25}})
          == RUNTIME_STATUS_OK);
    registration.apc = TEST_APC;
    submit(queue, FIRST_PID, &registration, &observer);
    CHECK(io_completion_port_depth(port, &depth) == RUNTIME_STATUS_OK && depth == 1);

    registration.apc = 0;
    submit(queue, FIRST_PID, &registration, &observer);
    CHECK(io_completion_port_depth(port, &depth) == RUNTIME_STATUS_OK && depth == 2);
    IoCompletionPacket packet = dequeue_packet(port);
    CHECK(packet.key == 23 && packet.value == 24 && packet.result.information == 25);
    packet = dequeue_packet(port);
    CHECK(packet.key == COMPLETION_KEY && packet.value == APC_CONTEXT && packet.result.information == 6);

    CHECK(async_queue_set_completion_mode(queue, FIRST_PID, TEST_HANDLE, ASYNC_SKIP_COMPLETION_PORT_ON_SUCCESS)
          == RUNTIME_STATUS_OK);
    submit(queue, FIRST_PID, &registration, &observer);
    IoCompletionWait wait;
    CHECK(io_completion_port_dequeue(port, TIMEOUT_NANOSECONDS, &packet, &wait) == RUNTIME_STATUS_OK);
    CHECK(wait == IO_COMPLETION_TIMED_OUT);

    observer.start_result = (AsyncResult){ASYNC_STATUS_PENDING, 0};
    submit(queue, FIRST_PID, &registration, &observer);
    CHECK(async_poller_notify(async_queue_poller(queue), endpoint_id, ASYNC_READ) == RUNTIME_STATUS_OK);
    packet = dequeue_packet(port);
    CHECK(packet.result.information == 9);

    submit(queue, FIRST_PID, &registration, &observer);
    CHECK(async_poller_unregister(async_queue_poller(queue), endpoint_id) == RUNTIME_STATUS_OK);
    packet = dequeue_packet(port);
    CHECK(packet.key == COMPLETION_KEY && packet.result.status == ASYNC_STATUS_HANDLES_CLOSED);

    CHECK(io_completion_port_post(port, &packet) == RUNTIME_STATUS_OK);
    CHECK(io_completion_port_close(port) == RUNTIME_STATUS_OK);
    CHECK(io_completion_port_depth(port, &depth) == RUNTIME_STATUS_OK && depth == 0);
    CHECK(io_completion_port_post(port, &packet) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(io_completion_port_dequeue(port, 0, &packet, &wait) == RUNTIME_STATUS_OK && wait == IO_COMPLETION_CLOSED);
    io_completion_port_release(port);
    async_queue_destroy(queue);
}

typedef struct CompletionWaiter {
    IoCompletionPort *port;
    IoCompletionPacket packet;
    IoCompletionWait wait;
} CompletionWaiter;

static void *wait_for_completion(void *context)
{
    CompletionWaiter *waiter = context;
    CHECK(io_completion_port_dequeue(waiter->port, ASYNC_TIMEOUT_INFINITE, &waiter->packet,
                                     &waiter->wait) == RUNTIME_STATUS_OK);
    io_completion_port_release(waiter->port);
    return NULL;
}

static void test_completion_waiter_post_and_close(void)
{
    IoCompletionPort *port;
    CHECK(io_completion_port_create(&port) == RUNTIME_STATUS_OK);
    CompletionWaiter waiter = {.port = port};
    pthread_t thread;

    CHECK(io_completion_port_retain(port) == RUNTIME_STATUS_OK);
    CHECK(pthread_create(&thread, NULL, wait_for_completion, &waiter) == 0);
    CHECK(io_completion_port_post(port, &(IoCompletionPacket){.key = COMPLETION_KEY}) == RUNTIME_STATUS_OK);
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(waiter.wait == IO_COMPLETION_PACKET && waiter.packet.key == COMPLETION_KEY);

    CHECK(io_completion_port_retain(port) == RUNTIME_STATUS_OK);
    CHECK(pthread_create(&thread, NULL, wait_for_completion, &waiter) == 0);
    CHECK(io_completion_port_close(port) == RUNTIME_STATUS_OK);
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(waiter.wait == IO_COMPLETION_CLOSED);
    io_completion_port_release(port);
}

typedef struct ReentrantCompletion {
    AsyncQueue *queue;
    size_t calls;
} ReentrantCompletion;

static AsyncResult finish_on_ready(void *context, const AsyncOperation *operation)
{
    (void)context;
    (void)operation;
    return (AsyncResult){.status = ASYNC_STATUS_SUCCESS};
}

static void register_and_cancel_from_completion(void *context, const AsyncOperation *operation,
                                                const AsyncResult *result)
{
    ReentrantCompletion *completion = context;
    CHECK(result->status == ASYNC_STATUS_SUCCESS);
    CHECK(operation->registration.handle == TEST_HANDLE);
    ++completion->calls;
    AsyncRegistration registration = {.handle = SECOND_HANDLE, .thread_id = FIRST_THREAD, .direction = ASYNC_READ};
    AsyncSubmission submission;
    CHECK(async_queue_register(completion->queue, FIRST_PID, &registration, NULL, NULL, &submission) ==
          RUNTIME_STATUS_OK);
    CHECK(submission.id && submission.result.status == ASYNC_STATUS_PENDING);
    size_t count;
    CHECK(async_queue_cancel(completion->queue, FIRST_PID, SECOND_HANDLE, 0, FIRST_THREAD, &count) ==
          RUNTIME_STATUS_OK);
    CHECK(count == 1);
}

static void test_reentrant_completion(void)
{
    AsyncQueue *queue = create_queue();
    AsyncPoller *poller = async_queue_poller(queue);
    ReentrantCompletion completion = {.queue = queue};
    static const AsyncEndpointOps operations = {.ready = finish_on_ready, .complete = register_and_cancel_from_completion};
    Observer observer = {.start_result = {.status = ASYNC_STATUS_PENDING}};
    register_endpoint(queue, FIRST_PID, SECOND_HANDLE, &observer);
    AsyncEndpointId endpoint;
    CHECK(async_poller_register(poller, FIRST_PID, TEST_HANDLE, ASYNC_READ, true, &operations,
                                &completion, &endpoint) == RUNTIME_STATUS_OK);
    AsyncRegistration registration = {.handle = TEST_HANDLE, .thread_id = FIRST_THREAD, .direction = ASYNC_READ};
    AsyncSubmission submission;
    CHECK(async_queue_register(queue, FIRST_PID, &registration, NULL, NULL, &submission) == RUNTIME_STATUS_OK);
    CHECK(async_poller_notify(poller, endpoint, ASYNC_READ) == RUNTIME_STATUS_OK);
    CHECK(completion.calls == 1 && observer.last_result.status == ASYNC_STATUS_CANCELLED);
    async_queue_destroy(queue);
}

static void cancel_from_wake(void *context, const AsyncOperation *operation)
{
    ReentrantCompletion *completion = context;
    AsyncOperation snapshot = *operation;
    size_t count;
    CHECK(async_queue_cancel(completion->queue, operation->process_id, operation->registration.handle,
                             0, operation->registration.thread_id, &count) == RUNTIME_STATUS_OK);
    CHECK(count == 1 && completion->calls == 0);
    CHECK(operation->id == snapshot.id && operation->registration.handle == snapshot.registration.handle);
}

static void complete_after_wake(void *context, const AsyncOperation *operation, const AsyncResult *result)
{
    ReentrantCompletion *completion = context;
    CHECK(operation->registration.handle == TEST_HANDLE && result->status == ASYNC_STATUS_CANCELLED);
    ++completion->calls;
}

static AsyncResult alert_on_ready(void *context, const AsyncOperation *operation)
{
    (void)context;
    (void)operation;
    return (AsyncResult){.status = ASYNC_STATUS_ALERTED};
}

static void test_reentrant_cancel_from_wake(void)
{
    AsyncQueue *queue = create_queue();
    AsyncPoller *poller = async_queue_poller(queue);
    ReentrantCompletion completion = {.queue = queue};
    static const AsyncEndpointOps operations = {.ready = alert_on_ready, .complete = complete_after_wake};
    static const AsyncDeliveryOps delivery = {.wake_system_apc = cancel_from_wake};
    AsyncEndpointId endpoint;
    CHECK(async_poller_register(poller, FIRST_PID, TEST_HANDLE, ASYNC_READ, true, &operations,
                                &completion, &endpoint) == RUNTIME_STATUS_OK);
    AsyncRegistration registration = {.handle = TEST_HANDLE, .thread_id = FIRST_THREAD, .direction = ASYNC_READ};
    AsyncSubmission submission;
    CHECK(async_queue_register(queue, FIRST_PID, &registration, &delivery, &completion, &submission) ==
          RUNTIME_STATUS_OK);
    CHECK(async_poller_notify(poller, endpoint, ASYNC_READ) == RUNTIME_STATUS_OK);
    CHECK(completion.calls == 1 && !async_io_any_ready(queue));
    async_queue_destroy(queue);
}

typedef struct ReservationWaiter {
    IoCompletionReservation *reservation;
    SynchronizationThread *thread;
    IoCompletionPacket packet;
    IoCompletionWait wait;
} ReservationWaiter;

static void *wait_for_reservation(void *context)
{
    ReservationWaiter *waiter = context;
    ServerObject *waitable = io_completion_reservation_waitable(waiter->reservation);
    SynchronizationSelectRequest request = {
        .thread = waiter->thread, .objects = &waitable, .count = 1, .timeout_nanoseconds = SYNCHRONIZATION_INFINITE
    };
    SynchronizationWaitResult result;
    CHECK(synchronization_select(&request, &result) == RUNTIME_STATUS_OK);
    CHECK(result.reason == SYNCHRONIZATION_SIGNALED && result.index == 0);
    CHECK(io_completion_reservation_take(waiter->reservation, &waiter->packet, &waiter->wait) == RUNTIME_STATUS_OK);
    return NULL;
}

static void test_completion_reservation(void)
{
    static const RuntimeModule logging = {.name = "logging"};
    RuntimeContext *runtime;
    CHECK(runtime_create(&runtime) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(runtime, &logging) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(runtime, &synchronization_module) == RUNTIME_STATUS_OK);
    CHECK(runtime_initialize(runtime) == RUNTIME_STATUS_OK);
    SynchronizationDomain *domain = synchronization_get_domain(runtime);
    ReservationWaiter waiter;
    CHECK(synchronization_thread_create(domain, &waiter.thread) == RUNTIME_STATUS_OK);
    IoCompletionPort *port;
    CHECK(io_completion_port_create(&port) == RUNTIME_STATUS_OK);
    CHECK(io_completion_port_reserve(port, domain, &waiter.reservation) == RUNTIME_STATUS_OK);
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, wait_for_reservation, &waiter) == 0);
    CHECK(io_completion_port_post(port, &(IoCompletionPacket){.key = COMPLETION_KEY}) == RUNTIME_STATUS_OK);
    IoCompletionPacket packet;
    IoCompletionWait wait;
    CHECK(io_completion_port_dequeue(port, 0, &packet, &wait) == RUNTIME_STATUS_OK && wait == IO_COMPLETION_TIMED_OUT);
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(waiter.wait == IO_COMPLETION_PACKET && waiter.packet.key == COMPLETION_KEY);
    CHECK(io_completion_reservation_take(waiter.reservation, &packet, &wait) == RUNTIME_STATUS_NOT_FOUND);
    io_completion_reservation_release(waiter.reservation);

    CHECK(io_completion_port_post(port, &(IoCompletionPacket){.key = COMPLETION_KEY}) == RUNTIME_STATUS_OK);
    CHECK(io_completion_port_reserve(port, domain, &waiter.reservation) == RUNTIME_STATUS_OK);
    io_completion_reservation_release(waiter.reservation);
    CHECK(dequeue_packet(port).key == COMPLETION_KEY);

    CHECK(io_completion_port_reserve(port, domain, &waiter.reservation) == RUNTIME_STATUS_OK);
    CHECK(pthread_create(&thread, NULL, wait_for_reservation, &waiter) == 0);
    CHECK(io_completion_port_close(port) == RUNTIME_STATUS_OK);
    CHECK(pthread_join(thread, NULL) == 0 && waiter.wait == IO_COMPLETION_CLOSED);
    io_completion_reservation_release(waiter.reservation);
    io_completion_port_release(port);
    CHECK(synchronization_thread_exit(waiter.thread) == RUNTIME_STATUS_OK);
    CHECK(synchronization_thread_destroy(waiter.thread) == RUNTIME_STATUS_OK);
    CHECK(runtime_destroy(runtime) == RUNTIME_STATUS_OK);
}

static RuntimeStatus dispatch(RuntimeContext *runtime, GuestProcess *process, uint32_t opcode,
                              const void *input, size_t input_size, void *output, size_t output_size)
{
    ServerRequest request = {opcode, input, input_size};
    ServerReply reply = {output, output_size, 0};
    RuntimeStatus status = server_bus_dispatch(runtime_server_bus(runtime), runtime, process, &request, &reply);
    CHECK(reply.size == (status == RUNTIME_STATUS_OK ? output_size : 0));
    return status;
}

static void test_bus_registration_and_process_exit(void)
{
    static const RuntimeModule synchronization = {.name = "synchronization"};
    static const RuntimeModule processes = {.name = "processes"};
    RuntimeContext *runtime;
    CHECK(runtime_create(&runtime) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(runtime, &synchronization) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(runtime, &processes) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(runtime, &async_io_module) == RUNTIME_STATUS_OK);
    CHECK(runtime_initialize(runtime) == RUNTIME_STATUS_OK);

    GuestProcess first = {FIRST_PID};
    GuestProcess second = {SECOND_PID};
    Observer first_observer = {.start_result = {ASYNC_STATUS_PENDING, 0}, .ready_result = {ASYNC_STATUS_ALERTED, 0}};
    Observer second_observer = {.start_result = {ASYNC_STATUS_PENDING, 0}};
    CHECK(async_io_bind_process(runtime, &first, FIRST_PID, &delivery_operations, &first_observer) == RUNTIME_STATUS_OK);
    CHECK(async_io_bind_process(runtime, &second, SECOND_PID, &delivery_operations, &second_observer) == RUNTIME_STATUS_OK);
    AsyncQueue *queue = async_io_runtime_queue(runtime);
    AsyncEndpointId first_endpoint = register_endpoint(queue, FIRST_PID, TEST_HANDLE, &first_observer);
    register_endpoint(queue, SECOND_PID, TEST_HANDLE, &second_observer);

    ServerHandle port;
    CHECK(dispatch(runtime, &first, ASYNC_OPCODE_CREATE_COMPLETION, NULL, 0, &port, sizeof(port)) == RUNTIME_STATUS_OK);
    IoCompletionAssociateRequest association = {TEST_HANDLE, port, COMPLETION_KEY};
    CHECK(dispatch(runtime, &first, ASYNC_OPCODE_SET_COMPLETION_INFO, &association, sizeof(association), NULL, 0)
          == RUNTIME_STATUS_OK);

    AsyncRegistration registration = read_registration();
    registration.apc = 0;
    AsyncSubmission submission;
    CHECK(dispatch(runtime, &first, ASYNC_OPCODE_REGISTER, &registration, sizeof(registration),
                   &submission, sizeof(submission)) == RUNTIME_STATUS_OK);
    CHECK(submission.result.status == ASYNC_STATUS_PENDING && submission.id);
    AsyncSetResultRequest set_result = {.id = submission.id, .result = {ASYNC_STATUS_SUCCESS, 27}};
    CHECK(dispatch(runtime, &second, ASYNC_OPCODE_SET_ASYNC_DIRECT_RESULT, &set_result, sizeof(set_result), NULL, 0)
          == RUNTIME_STATUS_NOT_FOUND);
    CHECK(dispatch(runtime, &first, ASYNC_OPCODE_SET_ASYNC_DIRECT_RESULT, &set_result, sizeof(set_result), NULL, 0)
          == RUNTIME_STATUS_BUSY);
    CHECK(async_poller_notify(async_queue_poller(queue), first_endpoint, ASYNC_READ) == RUNTIME_STATUS_OK);
    CHECK(take_ready(queue, FIRST_PID, FIRST_THREAD).id == submission.id);
    CHECK(dispatch(runtime, &first, ASYNC_OPCODE_SET_ASYNC_DIRECT_RESULT, &set_result, sizeof(set_result), NULL, 0)
          == RUNTIME_STATUS_OK);
    IoCompletionRemoveRequest remove = {.port = port};
    IoCompletionRemoveReply removal;
    CHECK(dispatch(runtime, &first, ASYNC_OPCODE_REMOVE_COMPLETION, &remove, sizeof(remove), &removal, sizeof(removal))
          == RUNTIME_STATUS_OK);
    CHECK(removal.wait == IO_COMPLETION_PACKET && removal.packet.key == COMPLETION_KEY);
    CHECK(removal.packet.result.information == 27);

    AsyncOperationId first_id = submit(queue, FIRST_PID, &registration, &first_observer).id;
    AsyncOperationId second_id = submit(queue, SECOND_PID, &registration, &second_observer).id;
    CHECK(runtime_notify_process_exited(runtime, &first) == RUNTIME_STATUS_OK);
    CHECK(first_observer.last_operation.id == first_id && first_observer.last_result.status == ASYNC_STATUS_CANCELLED);
    CHECK(async_poller_notify(async_queue_poller(queue), first_endpoint, ASYNC_READ) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(async_io_close_port(runtime, &first, port) == RUNTIME_STATUS_NOT_FOUND);
    AsyncResult result;
    CHECK(async_queue_get_result(queue, SECOND_PID, second_id, &result) == RUNTIME_STATUS_OK);
    CHECK(result.status == ASYNC_STATUS_PENDING);
    CHECK(runtime_notify_process_exited(runtime, &second) == RUNTIME_STATUS_OK);
    CHECK(runtime_destroy(runtime) == RUNTIME_STATUS_OK);
}

int main(void)
{
    test_pending_retry_and_apc_order();
    test_immediate_and_direct_completion();
    test_cancel_by_iosb_handle_and_pid();
    test_shared_readiness_dispatch();
    test_completion_port_association_and_fifo();
    test_completion_waiter_post_and_close();
    test_completion_reservation();
    test_reentrant_completion();
    test_reentrant_cancel_from_wake();
    test_bus_registration_and_process_exit();
    return EXIT_SUCCESS;
}
