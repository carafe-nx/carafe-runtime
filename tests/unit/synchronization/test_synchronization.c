#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "runtime.h"
#include "synchronization.h"

#define CHECK(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expression); \
        abort(); \
    } \
} while (0)
#define CHECK_OK(expression) CHECK((expression) == RUNTIME_STATUS_OK)

enum { MILLISECOND = 1000000, SHORT_WAIT = 8 * MILLISECOND, THREAD_WAIT = 2000 * MILLISECOND };

typedef struct Fixture {
    RuntimeContext *runtime;
    SynchronizationDomain *domain;
    const SynchronizationDirectOps *direct;
    SynchronizationThread *thread;
} Fixture;

typedef struct WaitingThread {
    SynchronizationSelectRequest request;
    SynchronizationWaitResult result;
    pthread_t host;
} WaitingThread;

typedef struct CustomWaitable {
    bool ready;
    unsigned consumed;
    unsigned destroyed;
    pthread_mutex_t lock;
    pthread_cond_t condition;
    bool hold;
    bool entered;
} CustomWaitable;

typedef struct AddressWait {
    SynchronizationThread *thread;
    const void *address;
    SynchronizationWaitResult result;
} AddressWait;

typedef struct FutexWait {
    RuntimeContext *runtime;
    const SynchronizationHotPath *operations;
    const uint32_t *address;
    atomic_bool finished;
    RuntimeStatus status;
} FutexWait;

static const RuntimeModule logging_dependency = { .name = "logging" };

static void fixture_initialize(Fixture *fixture)
{
    CHECK_OK(runtime_create(&fixture->runtime));
    CHECK(synchronization_get_direct_ops(fixture->runtime) == NULL);
#ifdef __ELF__
    CHECK_OK(runtime_discover_modules(fixture->runtime));
#else
    CHECK_OK(runtime_register_module(fixture->runtime, &synchronization_module));
#endif
    CHECK_OK(runtime_register_module(fixture->runtime, &logging_dependency));
    CHECK_OK(runtime_initialize(fixture->runtime));
    fixture->direct = synchronization_get_direct_ops(fixture->runtime);
    fixture->domain = synchronization_get_domain(fixture->runtime);
    CHECK(fixture->domain && fixture->direct);
    CHECK_OK(synchronization_thread_create(fixture->domain, &fixture->thread));
}

static void fixture_destroy(Fixture *fixture)
{
    CHECK_OK(synchronization_thread_destroy(fixture->thread));
    CHECK_OK(runtime_shutdown(fixture->runtime));
    CHECK(synchronization_get_domain(fixture->runtime) == NULL);
    CHECK(hot_path_get_synchronization(runtime_hot_path(fixture->runtime)) == NULL);
    CHECK_OK(runtime_destroy(fixture->runtime));
}

static RuntimeStatus dispatch(Fixture *fixture, SynchronizationOpcode opcode, const void *input, size_t input_size,
                              void *output, size_t output_size)
{
    ServerRequest request = { opcode, input, input_size };
    ServerReply reply = { .data = output, .capacity = output_size };
    RuntimeStatus status = server_bus_dispatch(runtime_server_bus(fixture->runtime), fixture->runtime,
                                               NULL, &request, &reply);
    CHECK(reply.size == (status == RUNTIME_STATUS_OK ? output_size : 0));
    return status;
}

static ServerObject *create(Fixture *fixture, SynchronizationKind kind, SynchronizationCreateRequest request)
{
    SynchronizationCreateReply reply;
    CHECK_OK(synchronization_create(fixture->domain, kind, &request, &reply));
    CHECK(reply.created);
    return reply.object;
}

static ServerObject *create_event(Fixture *fixture, bool manual, bool signaled)
{
    return create(fixture, SYNCHRONIZATION_EVENT,
                  (SynchronizationCreateRequest){ .initial.event = { manual, signaled } });
}

static bool change_event(Fixture *fixture, ServerObject *event, SynchronizationEventOperation operation)
{
    SynchronizationEventRequest request = { event, operation };
    bool previous;
    CHECK_OK(dispatch(fixture, SYNCHRONIZATION_EVENT_OP, &request, sizeof(request), &previous, sizeof(previous)));
    return previous;
}

static SynchronizationWaitResult wait_single(Fixture *fixture, ServerObject *object, uint64_t timeout)
{
    SynchronizationSelectRequest request = { .thread = fixture->thread, .objects = &object, .count = 1,
                                             .timeout_nanoseconds = timeout };
    SynchronizationWaitResult result;
    CHECK_OK(synchronization_select(&request, &result));
    return result;
}

static void *run_wait(void *argument)
{
    WaitingThread *wait = argument;
    CHECK_OK(synchronization_select(&wait->request, &wait->result));
    return NULL;
}

static void start_wait(Fixture *fixture, WaitingThread *wait)
{
    CHECK_OK(synchronization_thread_create(fixture->domain, &wait->request.thread));
    CHECK(pthread_create(&wait->host, NULL, run_wait, wait) == 0);
}

static void end_wait(WaitingThread *wait, SynchronizationWaitReason expected, size_t index)
{
    CHECK(pthread_join(wait->host, NULL) == 0);
    CHECK(wait->result.reason == expected && wait->result.index == index);
    CHECK_OK(synchronization_thread_destroy(wait->request.thread));
}

static void allow_waiter_to_run(void)
{
    struct timespec delay = { .tv_nsec = MILLISECOND };
    CHECK(nanosleep(&delay, NULL) == 0);
}

static void expect_enrolled(SynchronizationThread *thread)
{
    SynchronizationSelectRequest probe = { .thread = thread };
    SynchronizationWaitResult result;
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        RuntimeStatus status = synchronization_select(&probe, &result);
        if (status == RUNTIME_STATUS_BUSY) {
            return;
        }
        CHECK_OK(status);
        CHECK(result.reason == SYNCHRONIZATION_TIMED_OUT);
        allow_waiter_to_run();
    }
    CHECK(false);
}

static void test_delay_stop(Fixture *fixture)
{
    const uint64_t timeouts[] = {THREAD_WAIT, SYNCHRONIZATION_INFINITE};
    for (size_t index = 0; index < sizeof(timeouts) / sizeof(timeouts[0]); ++index) {
        for (unsigned alertable = 0; alertable <= 1; ++alertable) {
            WaitingThread delay = {.request = {.timeout_nanoseconds = timeouts[index], .alertable = alertable}};
            start_wait(fixture, &delay);
            expect_enrolled(delay.request.thread);
            CHECK_OK(synchronization_thread_set_stop(delay.request.thread, true, false));
            end_wait(&delay, SYNCHRONIZATION_THREAD_STOPPED, SIZE_MAX);

            delay = (WaitingThread){.request = {.timeout_nanoseconds = timeouts[index], .alertable = alertable}};
            start_wait(fixture, &delay);
            expect_enrolled(delay.request.thread);
            CHECK_OK(synchronization_thread_set_stop(delay.request.thread, false, true));
            end_wait(&delay, SYNCHRONIZATION_THREAD_EXITED, SIZE_MAX);
        }
    }

    SynchronizationSelectRequest delay = {.thread = fixture->thread, .timeout_nanoseconds = SHORT_WAIT,
                                          .alertable = true};
    SynchronizationWaitResult result;
    CHECK_OK(synchronization_queue_apc(fixture->thread, false, 42));
    CHECK_OK(synchronization_thread_set_stop(fixture->thread, true, false));
    CHECK_OK(synchronization_select(&delay, &result));
    CHECK(result.reason == SYNCHRONIZATION_THREAD_STOPPED);
    CHECK_OK(synchronization_thread_set_stop(fixture->thread, false, false));
    CHECK_OK(synchronization_select(&delay, &result));
    CHECK(result.reason == SYNCHRONIZATION_USER_APC && result.apc == 42);
    CHECK_OK(synchronization_select(&delay, &result));
    CHECK(result.reason == SYNCHRONIZATION_TIMED_OUT);
}

static void test_events(Fixture *fixture)
{
    for (unsigned manual = 0; manual <= 1; ++manual) {
        ServerObject *event = create_event(fixture, manual, false);
        SynchronizationEventState state;
        CHECK_OK(fixture->direct->query_event(event, &state));
        CHECK(state.manual_reset == (bool)manual && !state.signaled);
        SynchronizationEventRequest set = { event, SYNCHRONIZATION_SET_EVENT };
        bool previous;
        CHECK_OK(fixture->direct->event_op(&set, &previous));
        CHECK(!previous);
        CHECK(wait_single(fixture, event, 0).reason == SYNCHRONIZATION_SIGNALED);
        CHECK(wait_single(fixture, event, 0).reason == (manual ? SYNCHRONIZATION_SIGNALED : SYNCHRONIZATION_TIMED_OUT));
        CHECK(change_event(fixture, event, SYNCHRONIZATION_RESET_EVENT) == (bool)manual);
        CHECK(wait_single(fixture, event, 0).reason == SYNCHRONIZATION_TIMED_OUT);

        WaitingThread first = { .request = { .objects = &event, .count = 1, .timeout_nanoseconds = THREAD_WAIT } };
        WaitingThread second = first;
        start_wait(fixture, &first);
        expect_enrolled(first.request.thread);
        start_wait(fixture, &second);
        expect_enrolled(second.request.thread);
        CHECK(!change_event(fixture, event, SYNCHRONIZATION_PULSE_EVENT));
        end_wait(&first, SYNCHRONIZATION_SIGNALED, 0);
        if (!manual) {
            expect_enrolled(second.request.thread);
            CHECK(!change_event(fixture, event, SYNCHRONIZATION_SET_EVENT));
        }
        end_wait(&second, SYNCHRONIZATION_SIGNALED, 0);
        CHECK(wait_single(fixture, event, 0).reason == SYNCHRONIZATION_TIMED_OUT);
        server_object_release(event);
    }
}

static void test_mutex(Fixture *fixture)
{
    SynchronizationCreateRequest input = { .initial.mutex.initial_owner = fixture->thread };
    ServerObject *mutex = create(fixture, SYNCHRONIZATION_MUTEX, input);
    CHECK(wait_single(fixture, mutex, 0).reason == SYNCHRONIZATION_SIGNALED);
    SynchronizationThread *outsider;
    CHECK_OK(synchronization_thread_create(fixture->domain, &outsider));
    SynchronizationMutexRequest release = { mutex, outsider };
    SynchronizationMutexState state;
    uint32_t previous;
    CHECK(fixture->direct->release_mutex(&release, &previous) == RUNTIME_STATUS_PERMISSION_DENIED);
    CHECK_OK(fixture->direct->query_mutex(&release, &state));
    CHECK(!state.owned_by_thread && !state.abandoned && state.recursion == 2);
    release.thread = fixture->thread;
    CHECK_OK(fixture->direct->release_mutex(&release, &previous));
    CHECK(previous == 2);

    WaitingThread waiter = { .request = { .objects = &mutex, .count = 1, .timeout_nanoseconds = THREAD_WAIT } };
    start_wait(fixture, &waiter);
    expect_enrolled(waiter.request.thread);
    CHECK_OK(synchronization_thread_exit(fixture->thread));
    CHECK(pthread_join(waiter.host, NULL) == 0);
    CHECK(waiter.result.reason == SYNCHRONIZATION_ABANDONED && waiter.result.index == 0);
    release.thread = waiter.request.thread;
    CHECK_OK(fixture->direct->query_mutex(&release, &state));
    CHECK(state.owned_by_thread && !state.abandoned && state.recursion == 1);
    CHECK_OK(fixture->direct->release_mutex(&release, &previous));
    CHECK(previous == 1);
    CHECK_OK(synchronization_thread_destroy(waiter.request.thread));
    CHECK_OK(synchronization_thread_destroy(fixture->thread));
    fixture->thread = outsider;
    CHECK(wait_single(fixture, mutex, 0).reason == SYNCHRONIZATION_SIGNALED);
    server_object_release(mutex);
}

static void test_semaphore(Fixture *fixture)
{
    SynchronizationCreateRequest input = { .initial.semaphore = { .count = 1, .maximum = 2 } };
    ServerObject *semaphore = create(fixture, SYNCHRONIZATION_SEMAPHORE, input);
    CHECK(wait_single(fixture, semaphore, 0).reason == SYNCHRONIZATION_SIGNALED);
    CHECK(wait_single(fixture, semaphore, 0).reason == SYNCHRONIZATION_TIMED_OUT);
    SynchronizationSemaphoreRequest release = { semaphore, 2 };
    uint32_t previous;
    CHECK_OK(fixture->direct->release_semaphore(&release, &previous));
    CHECK(previous == 0);
    release.count = 1;
    CHECK(fixture->direct->release_semaphore(&release, &previous) == RUNTIME_STATUS_LIMIT_REACHED);
    SynchronizationSemaphoreState state;
    CHECK_OK(fixture->direct->query_semaphore(semaphore, &state));
    CHECK(state.count == 2 && state.maximum == 2);
    CHECK(wait_single(fixture, semaphore, 0).reason == SYNCHRONIZATION_SIGNALED);
    CHECK_OK(dispatch(fixture, SYNCHRONIZATION_RELEASE_SEMAPHORE, &release, sizeof(release),
                      &previous, sizeof(previous)));
    CHECK(previous == 1);
    server_object_release(semaphore);
}

static bool custom_is_ready(void *data, const SynchronizationThread *thread)
{
    (void)thread;
    CustomWaitable *object = data;
    CHECK(pthread_mutex_lock(&object->lock) == 0);
    object->entered = true;
    CHECK(pthread_cond_signal(&object->condition) == 0);
    while (object->hold) {
        CHECK(pthread_cond_wait(&object->condition, &object->lock) == 0);
    }
    CHECK(pthread_mutex_unlock(&object->lock) == 0);
    return object->ready;
}

static bool consume_custom(void *data, SynchronizationThread *thread)
{
    (void)thread;
    CustomWaitable *object = data;
    object->ready = false;
    ++object->consumed;
    return false;
}

static void destroy_custom(void *data)
{
    CustomWaitable *object = data;
    ++object->destroyed;
}

static void set_custom_ready(void *data, void *argument)
{
    (void)argument;
    ((CustomWaitable *)data)->ready = true;
}

static const WaitableOps custom_operations = { custom_is_ready, consume_custom, destroy_custom };

static void test_mixed_waits_and_fallback(Fixture *fixture)
{
    CustomWaitable custom = { .lock = PTHREAD_MUTEX_INITIALIZER, .condition = PTHREAD_COND_INITIALIZER };
    ServerObject *adapter;
    CHECK_OK(synchronization_waitable_create(fixture->domain, &custom_operations, &custom, &adapter));
    ServerObject *event = create_event(fixture, false, true);
    ServerObject *objects[] = { event, adapter };
    SynchronizationSelectRequest request = { .thread = fixture->thread, .objects = objects, .count = 2,
                                             .wait_all = true, .timeout_nanoseconds = SHORT_WAIT };
    SynchronizationWaitResult result;
    CHECK(fixture->direct->select(&request, &result) == RUNTIME_STATUS_BUSY);
    CHECK_OK(dispatch(fixture, SYNCHRONIZATION_SELECT, &request, sizeof(request), &result, sizeof(result)));
    CHECK(result.reason == SYNCHRONIZATION_TIMED_OUT && custom.consumed == 0);
    SynchronizationEventState state;
    CHECK_OK(fixture->direct->query_event(event, &state));
    CHECK(state.signaled);

    WaitingThread wait = { .request = request };
    wait.request.timeout_nanoseconds = THREAD_WAIT;
    start_wait(fixture, &wait);
    expect_enrolled(wait.request.thread);
    CHECK_OK(synchronization_wait_queue_update(synchronization_wait_queue(adapter), set_custom_ready, NULL));
    end_wait(&wait, SYNCHRONIZATION_SIGNALED, 0);
    CHECK(custom.consumed == 1 && wait_single(fixture, event, 0).reason == SYNCHRONIZATION_TIMED_OUT);

    CHECK_OK(synchronization_wait_queue_update(synchronization_wait_queue(adapter), set_custom_ready, NULL));
    request.wait_all = false;
    request.timeout_nanoseconds = 0;
    CHECK_OK(fixture->direct->select(&request, &result));
    CHECK(result.index == 1 && result.reason == SYNCHRONIZATION_SIGNALED);

    CHECK(pthread_mutex_lock(&custom.lock) == 0);
    custom.entered = false;
    custom.hold = true;
    wait.request.wait_all = false;
    start_wait(fixture, &wait);
    while (!custom.entered) {
        CHECK(pthread_cond_wait(&custom.condition, &custom.lock) == 0);
    }
    CHECK(fixture->direct->query_event(event, &state) == RUNTIME_STATUS_BUSY);
    CHECK(fixture->direct->select(&request, &result) == RUNTIME_STATUS_BUSY);
    custom.hold = false;
    CHECK(pthread_cond_signal(&custom.condition) == 0);
    CHECK(pthread_mutex_unlock(&custom.lock) == 0);
    CHECK(!change_event(fixture, event, SYNCHRONIZATION_SET_EVENT));
    end_wait(&wait, SYNCHRONIZATION_SIGNALED, 0);

    server_object_release(event);
    server_object_release(adapter);
    CHECK(custom.destroyed == 1);
    CHECK(pthread_mutex_destroy(&custom.lock) == 0);
    CHECK(pthread_cond_destroy(&custom.condition) == 0);
}

static void test_apc_and_alert(Fixture *fixture)
{
    ServerObject *event = create_event(fixture, true, true);
    SynchronizationSelectRequest request = { .thread = fixture->thread, .objects = &event, .count = 1 };
    SynchronizationWaitResult result;
    CHECK_OK(synchronization_queue_apc(fixture->thread, false, 101));
    CHECK_OK(synchronization_queue_apc(fixture->thread, false, 102));
    CHECK_OK(synchronization_queue_apc(fixture->thread, true, 201));
    CHECK(fixture->direct->select(&request, &result) == RUNTIME_STATUS_BUSY);
    CHECK_OK(synchronization_select(&request, &result));
    CHECK(result.reason == SYNCHRONIZATION_KERNEL_APC && result.apc == 201);
    CHECK_OK(fixture->direct->select(&request, &result));
    CHECK(result.reason == SYNCHRONIZATION_SIGNALED);

    request.alertable = true;
    CHECK(fixture->direct->select(&request, &result) == RUNTIME_STATUS_BUSY);
    CHECK_OK(synchronization_select(&request, &result));
    CHECK(result.reason == SYNCHRONIZATION_USER_APC && result.apc == 101);
    CHECK_OK(synchronization_select(&request, &result));
    CHECK(result.reason == SYNCHRONIZATION_USER_APC && result.apc == 102);
    CHECK_OK(synchronization_thread_alert(fixture->thread));
    CHECK_OK(synchronization_select(&request, &result));
    CHECK(result.reason == SYNCHRONIZATION_ALERTED);

    CHECK(change_event(fixture, event, SYNCHRONIZATION_RESET_EVENT));
    request.timeout_nanoseconds = THREAD_WAIT;
    WaitingThread wait = { .request = request };
    start_wait(fixture, &wait);
    expect_enrolled(wait.request.thread);
    CHECK_OK(synchronization_queue_apc(wait.request.thread, false, 103));
    end_wait(&wait, SYNCHRONIZATION_USER_APC, SIZE_MAX);
    CHECK(wait.result.apc == 103);

    start_wait(fixture, &wait);
    expect_enrolled(wait.request.thread);
    CHECK_OK(synchronization_thread_alert(wait.request.thread));
    end_wait(&wait, SYNCHRONIZATION_ALERTED, SIZE_MAX);
    server_object_release(event);
}

static void test_timer(Fixture *fixture)
{
    ServerObject *timer = create(fixture, SYNCHRONIZATION_TIMER, (SynchronizationCreateRequest){0});
    SynchronizationTimerRequest request = { .object = timer, .delay_nanoseconds = SHORT_WAIT };
    SynchronizationTimerState state;
    bool previous;
    CHECK_OK(synchronization_set_timer(&request, &previous));
    CHECK(!previous);
    CHECK(wait_single(fixture, timer, THREAD_WAIT).reason == SYNCHRONIZATION_SIGNALED);
    CHECK(wait_single(fixture, timer, 0).reason == SYNCHRONIZATION_TIMED_OUT);
    CHECK_OK(synchronization_query_timer(timer, &state));
    CHECK(!state.armed && !state.signaled);
    request.period_nanoseconds = SHORT_WAIT;
    CHECK_OK(synchronization_set_timer(&request, &previous));
    CHECK(wait_single(fixture, timer, THREAD_WAIT).reason == SYNCHRONIZATION_SIGNALED);
    CHECK(wait_single(fixture, timer, THREAD_WAIT).reason == SYNCHRONIZATION_SIGNALED);
    CHECK_OK(synchronization_cancel_timer(timer, &previous));
    CHECK(wait_single(fixture, timer, SHORT_WAIT).reason == SYNCHRONIZATION_TIMED_OUT);

    WaitingThread wait = { .request = { .objects = &timer, .count = 1, .timeout_nanoseconds = THREAD_WAIT } };
    start_wait(fixture, &wait);
    expect_enrolled(wait.request.thread);
    request.period_nanoseconds = 0;
    CHECK_OK(synchronization_set_timer(&request, &previous));
    end_wait(&wait, SYNCHRONIZATION_SIGNALED, 0);
    server_object_release(timer);

    timer = create(fixture, SYNCHRONIZATION_TIMER,
                   (SynchronizationCreateRequest){ .initial.timer.manual_reset = true });
    request = (SynchronizationTimerRequest){ .object = timer };
    CHECK_OK(synchronization_set_timer(&request, &previous));
    CHECK(wait_single(fixture, timer, 0).reason == SYNCHRONIZATION_SIGNALED);
    CHECK(wait_single(fixture, timer, 0).reason == SYNCHRONIZATION_SIGNALED);
    CHECK_OK(synchronization_cancel_timer(timer, &previous));
    CHECK(previous);
    server_object_release(timer);
}

static void test_keyed_event(Fixture *fixture)
{
    ServerObject *object = create(fixture, SYNCHRONIZATION_KEYED_EVENT, (SynchronizationCreateRequest){0});
    for (unsigned release = 0; release <= 1; ++release) {
        WaitingThread wait = { .request = { .keyed_event = object, .key = 42, .release_key = release,
                                             .timeout_nanoseconds = THREAD_WAIT } };
        start_wait(fixture, &wait);
        expect_enrolled(wait.request.thread);
        SynchronizationSelectRequest peer = { .thread = fixture->thread, .keyed_event = object,
                                               .key = 44, .release_key = !release };
        SynchronizationWaitResult result;
        CHECK(fixture->direct->select(&peer, &result) == RUNTIME_STATUS_BUSY);
        CHECK_OK(synchronization_select(&peer, &result));
        CHECK(result.reason == SYNCHRONIZATION_TIMED_OUT);
        peer.key = 42;
        CHECK_OK(dispatch(fixture, SYNCHRONIZATION_SELECT, &peer, sizeof(peer), &result, sizeof(result)));
        CHECK(result.reason == SYNCHRONIZATION_SIGNALED);
        end_wait(&wait, SYNCHRONIZATION_SIGNALED, SIZE_MAX);
    }
    server_object_release(object);
}

static void *run_address_wait(void *argument)
{
    AddressWait *wait = argument;
    uint32_t expected = 0;
    CHECK_OK(synchronization_address_wait(wait->thread, wait->address, &expected, sizeof(expected),
                                           THREAD_WAIT, &wait->result));
    return NULL;
}

static pthread_t start_address_wait(Fixture *fixture, AddressWait *wait, const void *address)
{
    wait->address = address;
    CHECK_OK(synchronization_thread_create(fixture->domain, &wait->thread));
    pthread_t host;
    CHECK(pthread_create(&host, NULL, run_address_wait, wait) == 0);
    expect_enrolled(wait->thread);
    return host;
}

static void *run_futex_wait(void *argument)
{
    FutexWait *wait = argument;
    wait->status = wait->operations->wait(wait->runtime, wait->address, 0, THREAD_WAIT);
    atomic_store_explicit(&wait->finished, true, memory_order_release);
    return NULL;
}

static void test_futex_wake(Fixture *fixture, const SynchronizationHotPath *hot_path, const uint32_t *address)
{
    FutexWait wait = { .runtime = fixture->runtime, .operations = hot_path, .address = address };
    pthread_t host;
    CHECK(pthread_create(&host, NULL, run_futex_wait, &wait) == 0);
    for (unsigned attempt = 0; attempt < 1000 && !atomic_load_explicit(&wait.finished, memory_order_acquire);
         ++attempt) {
        CHECK_OK(hot_path->wake(fixture->runtime, address, 1));
        allow_waiter_to_run();
    }
    CHECK(pthread_join(host, NULL) == 0);
    CHECK_OK(wait.status);
}

static void test_addresses_and_futex(Fixture *fixture)
{
    _Atomic uint32_t address = 0;
    uint32_t expected = 1;
    SynchronizationWaitResult result;
    uint32_t woken;
    CHECK_OK(fixture->direct->address_wait(fixture->thread, &address, &expected, sizeof(expected),
                                          THREAD_WAIT, &result));
    CHECK(result.reason == SYNCHRONIZATION_SIGNALED);
    expected = 0;
    CHECK_OK(fixture->direct->address_wait(fixture->thread, &address, &expected, sizeof(expected),
                                          SHORT_WAIT, &result));
    CHECK(result.reason == SYNCHRONIZATION_TIMED_OUT);
    CHECK_OK(fixture->direct->address_wake(fixture->domain, &address, UINT32_MAX, &woken));
    CHECK(woken == 0);

    AddressWait first;
    AddressWait second;
    pthread_t first_host = start_address_wait(fixture, &first, &address);
    pthread_t second_host = start_address_wait(fixture, &second, &address);
    CHECK_OK(fixture->direct->address_wake(fixture->domain, &address, 1, &woken));
    CHECK(woken == 1);
    CHECK(pthread_join(first_host, NULL) == 0 && first.result.reason == SYNCHRONIZATION_SIGNALED);
    CHECK_OK(synchronization_thread_exit(second.thread));
    CHECK(pthread_join(second_host, NULL) == 0 && second.result.reason == SYNCHRONIZATION_THREAD_EXITED);
    CHECK_OK(fixture->direct->address_wake(fixture->domain, &address, UINT32_MAX, &woken));
    CHECK(woken == 0);
    CHECK_OK(synchronization_thread_destroy(first.thread));
    CHECK_OK(synchronization_thread_destroy(second.thread));

    first_host = start_address_wait(fixture, &first, &address);
    CHECK(pthread_cancel(first_host) == 0);
    void *exit_value;
    CHECK(pthread_join(first_host, &exit_value) == 0 && exit_value == PTHREAD_CANCELED);
    CHECK_OK(fixture->direct->address_wake(fixture->domain, &address, UINT32_MAX, &woken));
    CHECK(woken == 0);
    CHECK(synchronization_thread_alert(first.thread) == RUNTIME_STATUS_PERMISSION_DENIED);
    CHECK_OK(synchronization_thread_destroy(first.thread));

    const SynchronizationHotPath *hot_path = hot_path_get_synchronization(runtime_hot_path(fixture->runtime));
    CHECK(hot_path && hot_path->wait && hot_path->wake);
    const uint32_t *futex_word = (const uint32_t *)&address;
    CHECK_OK(hot_path->wait(fixture->runtime, futex_word, 1, THREAD_WAIT));
    CHECK(hot_path->wait(fixture->runtime, futex_word, 0, SHORT_WAIT) == RUNTIME_STATUS_BUSY);
    CHECK_OK(hot_path->wake(fixture->runtime, futex_word, UINT32_MAX));
    test_futex_wake(fixture, hot_path, futex_word);
}

static void test_named_and_signal_wait(Fixture *fixture)
{
    SynchronizationCreateRequest create_request = { .name = "named_event", .initial.event = { false, false } };
    SynchronizationCreateReply create_reply;
    CHECK_OK(dispatch(fixture, SYNCHRONIZATION_CREATE_EVENT, &create_request, sizeof(create_request),
                      &create_reply, sizeof(create_reply)));
    CHECK(create_reply.created);
    ServerObject *event = create_reply.object;
    SynchronizationOpenRequest open_request = { .name = create_request.name };
    ServerObject *alias;
    CHECK_OK(dispatch(fixture, SYNCHRONIZATION_OPEN_EVENT, &open_request, sizeof(open_request),
                      &alias, sizeof(alias)));
    create_request.initial.event.signaled = true;
    CHECK_OK(synchronization_create(fixture->domain, SYNCHRONIZATION_EVENT, &create_request, &create_reply));
    CHECK(!create_reply.created);
    server_object_release(create_reply.object);
    CHECK(wait_single(fixture, alias, 0).reason == SYNCHRONIZATION_TIMED_OUT);

    ServerObject *duplicates[] = { event, alias };
    SynchronizationSelectRequest request = { .thread = fixture->thread, .objects = duplicates,
                                             .count = 2, .wait_all = true };
    SynchronizationWaitResult result;
    CHECK(synchronization_select(&request, &result) == RUNTIME_STATUS_INVALID_ARGUMENT);
    request.count = 1;
    request.wait_all = false;
    request.signal = alias;
    CHECK(fixture->direct->select(&request, &result) == RUNTIME_STATUS_BUSY);
    CHECK_OK(synchronization_select(&request, &result));
    CHECK(result.reason == SYNCHRONIZATION_SIGNALED);
    CHECK(wait_single(fixture, event, 0).reason == SYNCHRONIZATION_TIMED_OUT);

    server_object_release(event);
    server_object_release(alias);
    CHECK(synchronization_open(fixture->domain, SYNCHRONIZATION_EVENT, open_request.name, &alias) ==
          RUNTIME_STATUS_NOT_FOUND);
}

int main(void)
{
    Fixture fixture = {0};
    fixture_initialize(&fixture);
    test_events(&fixture);
    test_mutex(&fixture);
    test_semaphore(&fixture);
    test_mixed_waits_and_fallback(&fixture);
    test_apc_and_alert(&fixture);
    test_delay_stop(&fixture);
    test_timer(&fixture);
    test_keyed_event(&fixture);
    test_addresses_and_futex(&fixture);
    test_named_and_signal_wait(&fixture);
    fixture_destroy(&fixture);
    puts("synchronization tests passed");
    return 0;
}
