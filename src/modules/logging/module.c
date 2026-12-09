#if !defined(_WIN32) && !defined(__SWITCH__)
#define _POSIX_C_SOURCE 200809L
#endif

#include "logging.h"

#include <stdatomic.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <errno.h>
#include <pthread.h>
#include <time.h>
#ifdef __SWITCH__
#include <switch.h>
#endif
#endif

#include "log_sinks.h"
#include "stream_lines.h"

enum {
    LOG_LOCK_ATTEMPTS = 50,
    LOG_LOCK_RETRY_MILLISECONDS = 1,
    LOG_PERIODIC_FLUSH_MILLISECONDS = 5000,
    MILLISECONDS_PER_SECOND = 1000,
    NANOSECONDS_PER_MILLISECOND = 1000000,
    NANOSECONDS_PER_SECOND = 1000000000
};

typedef struct DiagnosticRegistration {
    LoggingDiagnosticProvider collect;
    void *user_data;
} DiagnosticRegistration;

typedef struct RuntimeLogging {
    RuntimeContext *context;
    LoggingSinks sinks;
    LoggingStreamLines streams[STREAM_COUNT];
    DiagnosticRegistration providers[LOGGING_DIAGNOSTIC_KIND_COUNT];
} RuntimeLogging;

static RuntimeLogging runtime_logging;
static atomic_uint dropped_lines;
static atomic_uint_fast32_t periodic_flush_interval_ms = LOG_PERIODIC_FLUSH_MILLISECONDS;
static atomic_uint_fast64_t periodic_flush_count;

#ifdef _WIN32
static SRWLOCK logging_lock = SRWLOCK_INIT;

static RuntimeStatus lock_logging(void)
{
    AcquireSRWLockExclusive(&logging_lock);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus try_lock_logging(void)
{
    return TryAcquireSRWLockExclusive(&logging_lock) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_BUSY;
}

static RuntimeStatus unlock_logging(RuntimeStatus status)
{
    ReleaseSRWLockExclusive(&logging_lock);
    return status;
}

static RuntimeStatus wait_to_retry_lock(void)
{
    Sleep(LOG_LOCK_RETRY_MILLISECONDS);
    return RUNTIME_STATUS_OK;
}
#else
static pthread_mutex_t logging_lock = PTHREAD_MUTEX_INITIALIZER;

static RuntimeStatus lock_logging(void)
{
    return pthread_mutex_lock(&logging_lock) == 0 ? RUNTIME_STATUS_OK : RUNTIME_STATUS_INTERNAL_ERROR;
}

static RuntimeStatus try_lock_logging(void)
{
    int result = pthread_mutex_trylock(&logging_lock);
    if (result == 0) {
        return RUNTIME_STATUS_OK;
    }
    return result == EBUSY ? RUNTIME_STATUS_BUSY : RUNTIME_STATUS_INTERNAL_ERROR;
}

static RuntimeStatus unlock_logging(RuntimeStatus status)
{
    return pthread_mutex_unlock(&logging_lock) == 0 ? status : RUNTIME_STATUS_INTERNAL_ERROR;
}

static RuntimeStatus wait_to_retry_lock(void)
{
#ifdef __SWITCH__
    svcSleepThread(LOG_LOCK_RETRY_MILLISECONDS * NANOSECONDS_PER_MILLISECOND);
#else
    const struct timespec delay = { .tv_nsec = LOG_LOCK_RETRY_MILLISECONDS * NANOSECONDS_PER_MILLISECOND };
    if (nanosleep(&delay, NULL) != 0 && errno != EINTR) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
#endif
    return RUNTIME_STATUS_OK;
}
#endif

static RuntimeStatus lock_logging_for_write(void)
{
    for (unsigned int attempt = 0; attempt < LOG_LOCK_ATTEMPTS; ++attempt) {
        RuntimeStatus status = try_lock_logging();
        if (status != RUNTIME_STATUS_BUSY) {
            return status;
        }
        status = wait_to_retry_lock();
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
    }
    atomic_fetch_add_explicit(&dropped_lines, 1, memory_order_relaxed);
    return RUNTIME_STATUS_BUSY;
}

static RuntimeStatus lock_active_runtime(RuntimeContext *context)
{
    if (!context) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = lock_logging();
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    return runtime_logging.context == context ? RUNTIME_STATUS_OK : unlock_logging(RUNTIME_STATUS_NOT_FOUND);
}

static RuntimeStatus lock_runtime_for_write(RuntimeContext *context)
{
    if (!context) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = lock_logging_for_write();
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (runtime_logging.context != context || !runtime_logging.sinks.runtime.file) {
        return unlock_logging(RUNTIME_STATUS_NOT_FOUND);
    }
    return RUNTIME_STATUS_OK;
}

static bool valid_stream(LoggingStream stream)
{
    return stream == LOGGING_STANDARD_OUTPUT || stream == LOGGING_STANDARD_ERROR;
}

static LoggingStreamLines *stream_lines(LoggingStream stream)
{
    return &runtime_logging.streams[stream - LOGGING_STANDARD_OUTPUT];
}

static RuntimeStatus report_dropped_lines(void)
{
    unsigned int count = atomic_exchange_explicit(&dropped_lines, 0, memory_order_relaxed);
    return logging_sinks_report_dropped(&runtime_logging.sinks, count);
}

RuntimeStatus logging_open(RuntimeContext *context, const char *path, uint64_t budget_bytes)
{
    if (!path || !*path || budget_bytes > LOGGING_DEFAULT_BUDGET_BYTES) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = lock_active_runtime(context);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    uint64_t budget = budget_bytes ? budget_bytes : LOGGING_DEFAULT_BUDGET_BYTES;
    return unlock_logging(logging_sinks_open(&runtime_logging.sinks, path, budget));
}

RuntimeStatus logging_open_mirror(RuntimeContext *context, const char *path)
{
    if (!path || !*path) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = lock_active_runtime(context);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    return unlock_logging(logging_sinks_open_mirror(&runtime_logging.sinks, path));
}

RuntimeStatus logging_write(RuntimeContext *context, const char *line)
{
    if (!line) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = lock_runtime_for_write(context);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    status = report_dropped_lines();
    return unlock_logging(logging_merge_status(status, logging_sinks_write(&runtime_logging.sinks, line)));
}

RuntimeStatus logging_publish(RuntimeContext *context, const char *line)
{
    if (!line)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RuntimeStatus status = lock_active_runtime(context);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = report_dropped_lines();
    status = logging_merge_status(status, logging_sinks_write(&runtime_logging.sinks, line));
    return unlock_logging(logging_merge_status(status, logging_sinks_publish(&runtime_logging.sinks)));
}

RuntimeStatus logging_feed_stream(RuntimeContext *context, LoggingStream stream, const void *bytes, size_t size)
{
    if (!valid_stream(stream) || (!bytes && size)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = lock_runtime_for_write(context);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    status = report_dropped_lines();
    RuntimeStatus fed = logging_stream_feed(stream_lines(stream), &runtime_logging.sinks, stream, bytes, size);
    return unlock_logging(logging_merge_status(status, fed));
}

RuntimeStatus logging_stream_statistics(RuntimeContext *context, LoggingStream stream,
                                        LoggingStreamStatistics *out_statistics)
{
    if (!valid_stream(stream) || !out_statistics) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = lock_active_runtime(context);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    *out_statistics = stream_lines(stream)->statistics;
    return unlock_logging(RUNTIME_STATUS_OK);
}

static RuntimeStatus flush_logging(bool drain_partial_lines)
{
    RuntimeStatus status = report_dropped_lines();
    for (size_t index = 0; index < STREAM_COUNT; ++index) {
        LoggingStream stream = (LoggingStream)(LOGGING_STANDARD_OUTPUT + index);
        RuntimeStatus stream_status = drain_partial_lines
            ? logging_stream_drain(stream_lines(stream), &runtime_logging.sinks, stream)
            : logging_stream_tick(stream_lines(stream), &runtime_logging.sinks, stream);
        status = logging_merge_status(status, stream_status);
    }
    return logging_merge_status(status, logging_sinks_flush(&runtime_logging.sinks));
}

RuntimeStatus logging_tick(RuntimeContext *context)
{
    RuntimeStatus status = lock_active_runtime(context);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    return unlock_logging(flush_logging(false));
}

RuntimeStatus logging_flush(RuntimeContext *context)
{
    RuntimeStatus status = lock_active_runtime(context);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    return unlock_logging(flush_logging(true));
}

RuntimeStatus logging_suspend(RuntimeContext *context)
{
    RuntimeStatus status = lock_active_runtime(context);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = flush_logging(true);
    return unlock_logging(logging_merge_status(status, logging_sinks_suspend(&runtime_logging.sinks)));
}

RuntimeStatus logging_resume(RuntimeContext *context)
{
    RuntimeStatus status = lock_active_runtime(context);
    if (status != RUNTIME_STATUS_OK)
        return status;
    return unlock_logging(logging_sinks_resume(&runtime_logging.sinks));
}

static bool valid_diagnostic_kind(LoggingDiagnosticKind kind)
{
    return (unsigned int)kind < LOGGING_DIAGNOSTIC_KIND_COUNT;
}

RuntimeStatus logging_register_provider(RuntimeContext *context, LoggingDiagnosticKind kind,
                                        LoggingDiagnosticProvider provider, void *user_data)
{
    if (!valid_diagnostic_kind(kind) || !provider) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = lock_active_runtime(context);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    DiagnosticRegistration *registration = &runtime_logging.providers[kind];
    if (registration->collect) {
        return unlock_logging(RUNTIME_STATUS_ALREADY_EXISTS);
    }
    *registration = (DiagnosticRegistration){ .collect = provider, .user_data = user_data };
    return unlock_logging(RUNTIME_STATUS_OK);
}

RuntimeStatus logging_unregister_provider(RuntimeContext *context, LoggingDiagnosticKind kind)
{
    if (!valid_diagnostic_kind(kind)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = lock_active_runtime(context);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    DiagnosticRegistration *registration = &runtime_logging.providers[kind];
    if (!registration->collect) {
        return unlock_logging(RUNTIME_STATUS_NOT_FOUND);
    }
    *registration = (DiagnosticRegistration){0};
    return unlock_logging(RUNTIME_STATUS_OK);
}

static RuntimeStatus emit_to_log(void *user_data, const char *line)
{
    return logging_write(user_data, line);
}

RuntimeStatus logging_collect_snapshot(RuntimeContext *context, LoggingDiagnosticKind kind,
                                       LoggingDiagnosticEmit emit, void *emit_data)
{
    if (!valid_diagnostic_kind(kind)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = lock_active_runtime(context);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    DiagnosticRegistration registration = runtime_logging.providers[kind];
    status = unlock_logging(RUNTIME_STATUS_OK);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (!registration.collect) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    return emit ? registration.collect(registration.user_data, emit, emit_data)
                : registration.collect(registration.user_data, emit_to_log, context);
}

static int initialize_logging(RuntimeContext *context);
static void report_lifecycle_failure(RuntimeStatus status);

#ifdef _WIN32
static HANDLE flush_thread;
static HANDLE flush_stop_event;
static bool flush_thread_running;

static DWORD WINAPI flush_worker(LPVOID context)
{
    (void)context;
    for (;;) {
        DWORD interval = (DWORD)atomic_load_explicit(&periodic_flush_interval_ms, memory_order_relaxed);
        DWORD wait_result = WaitForSingleObject(flush_stop_event, interval);
        if (wait_result == WAIT_OBJECT_0)
            break;
        if (wait_result == WAIT_TIMEOUT &&
            atomic_load_explicit(&runtime_logging.sinks.pending_flush, memory_order_acquire)) {
            if (lock_logging() == RUNTIME_STATUS_OK) {
                if (runtime_logging.context && runtime_logging.sinks.runtime.file &&
                    atomic_load_explicit(&runtime_logging.sinks.pending_flush, memory_order_relaxed)) {
                    if (logging_sinks_flush(&runtime_logging.sinks) == RUNTIME_STATUS_OK)
                        atomic_fetch_add_explicit(&periodic_flush_count, 1, memory_order_relaxed);
                }
                (void)unlock_logging(RUNTIME_STATUS_OK);
            }
        }
    }
    return 0;
}

static RuntimeStatus start_flush_thread(void)
{
    flush_stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!flush_stop_event)
        return RUNTIME_STATUS_INTERNAL_ERROR;
    flush_thread = CreateThread(NULL, 0, flush_worker, NULL, 0, NULL);
    if (!flush_thread) {
        CloseHandle(flush_stop_event);
        flush_stop_event = NULL;
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    flush_thread_running = true;
    return RUNTIME_STATUS_OK;
}

static void stop_flush_thread(void)
{
    if (!flush_thread_running)
        return;
    SetEvent(flush_stop_event);
    WaitForSingleObject(flush_thread, INFINITE);
    CloseHandle(flush_thread);
    CloseHandle(flush_stop_event);
    flush_thread = NULL;
    flush_stop_event = NULL;
    flush_thread_running = false;
}
#else
static pthread_t flush_thread;
static pthread_mutex_t flush_timer_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t flush_timer_cond;
static bool flush_timer_cond_initialized;
static bool flush_thread_running;
static bool flush_stop_requested;

static void *flush_worker(void *context)
{
    (void)context;
    if (pthread_mutex_lock(&flush_timer_mutex) != 0)
        return NULL;
    while (!flush_stop_requested) {
        uint32_t interval = atomic_load_explicit(&periodic_flush_interval_ms, memory_order_relaxed);
        struct timespec deadline;
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        deadline.tv_sec += (time_t)(interval / MILLISECONDS_PER_SECOND);
        long nsec = deadline.tv_nsec + (long)(interval % MILLISECONDS_PER_SECOND) * NANOSECONDS_PER_MILLISECOND;
        if (nsec >= NANOSECONDS_PER_SECOND) {
            ++deadline.tv_sec;
            nsec -= NANOSECONDS_PER_SECOND;
        }
        deadline.tv_nsec = nsec;
        int wait_result = pthread_cond_timedwait(&flush_timer_cond, &flush_timer_mutex, &deadline);
        if (flush_stop_requested)
            break;
        if (wait_result == ETIMEDOUT &&
            atomic_load_explicit(&runtime_logging.sinks.pending_flush, memory_order_acquire)) {
            pthread_mutex_unlock(&flush_timer_mutex);
            if (lock_logging() == RUNTIME_STATUS_OK) {
                if (runtime_logging.context && runtime_logging.sinks.runtime.file &&
                    atomic_load_explicit(&runtime_logging.sinks.pending_flush, memory_order_relaxed)) {
                    if (logging_sinks_flush(&runtime_logging.sinks) == RUNTIME_STATUS_OK)
                        atomic_fetch_add_explicit(&periodic_flush_count, 1, memory_order_relaxed);
                }
                (void)unlock_logging(RUNTIME_STATUS_OK);
            }
            if (pthread_mutex_lock(&flush_timer_mutex) != 0)
                return NULL;
        }
    }
    pthread_mutex_unlock(&flush_timer_mutex);
    return NULL;
}

static RuntimeStatus start_flush_thread(void)
{
    pthread_condattr_t attributes;
    if (pthread_condattr_init(&attributes) != 0)
        return RUNTIME_STATUS_INTERNAL_ERROR;
    int clock_result = pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);
    int cond_result = clock_result == 0 ? pthread_cond_init(&flush_timer_cond, &attributes) : clock_result;
    pthread_condattr_destroy(&attributes);
    if (cond_result != 0)
        return RUNTIME_STATUS_INTERNAL_ERROR;
    flush_timer_cond_initialized = true;
    if (pthread_mutex_lock(&flush_timer_mutex) != 0) {
        pthread_cond_destroy(&flush_timer_cond);
        flush_timer_cond_initialized = false;
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    flush_stop_requested = false;
    pthread_mutex_unlock(&flush_timer_mutex);
    if (pthread_create(&flush_thread, NULL, flush_worker, NULL) != 0) {
        pthread_cond_destroy(&flush_timer_cond);
        flush_timer_cond_initialized = false;
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    flush_thread_running = true;
    return RUNTIME_STATUS_OK;
}

static void stop_flush_thread(void)
{
    if (!flush_thread_running)
        return;
    if (pthread_mutex_lock(&flush_timer_mutex) == 0) {
        flush_stop_requested = true;
        pthread_cond_signal(&flush_timer_cond);
        pthread_mutex_unlock(&flush_timer_mutex);
    }
    pthread_join(flush_thread, NULL);
    flush_thread_running = false;
    if (flush_timer_cond_initialized) {
        pthread_cond_destroy(&flush_timer_cond);
        flush_timer_cond_initialized = false;
    }
}
#endif

void logging_set_flush_interval_for_test(uint32_t milliseconds)
{
    atomic_store_explicit(&periodic_flush_interval_ms,
                          milliseconds ? milliseconds : LOG_PERIODIC_FLUSH_MILLISECONDS,
                          memory_order_relaxed);
}

uint64_t logging_periodic_flush_count_for_test(void)
{
    return atomic_load_explicit(&periodic_flush_count, memory_order_relaxed);
}

static int initialize_logging(RuntimeContext *context)
{
    if (!context) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = lock_logging();
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (runtime_logging.context) {
        return unlock_logging(RUNTIME_STATUS_BUSY);
    }
    runtime_logging.context = context;
    status = unlock_logging(RUNTIME_STATUS_OK);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    status = start_flush_thread();
    if (status != RUNTIME_STATUS_OK) {
        if (lock_logging() == RUNTIME_STATUS_OK) {
            if (runtime_logging.context == context)
                runtime_logging.context = NULL;
            (void)unlock_logging(RUNTIME_STATUS_OK);
        }
        return status;
    }
    return RUNTIME_STATUS_OK;
}

static void report_lifecycle_failure(RuntimeStatus status)
{
    if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_LIMIT_REACHED) {
        fprintf(stderr, "[LOG] exit flush failed (status %d)\n", (int)status);
    }
}

static void process_exited(RuntimeContext *context, GuestProcess *process)
{
    (void)process;
    report_lifecycle_failure(logging_flush(context));
}

static void shutdown_logging(RuntimeContext *context)
{
    stop_flush_thread();
    RuntimeStatus status = lock_active_runtime(context);
    if (status != RUNTIME_STATUS_OK) {
        report_lifecycle_failure(status);
        return;
    }
    status = flush_logging(true);
    status = logging_merge_status(status, logging_sinks_close(&runtime_logging.sinks));
    runtime_logging = (RuntimeLogging){0};
    report_lifecycle_failure(unlock_logging(status));
}

const RuntimeModule logging_module = {
    .name = "logging",
    .dependencies = NULL,
    .initialize = initialize_logging,
    .on_process_exited = process_exited,
    .shutdown = shutdown_logging,
};

CARAFE_REGISTER_MODULE(logging_module);
