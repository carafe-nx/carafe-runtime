#define _POSIX_C_SOURCE 200809L
#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "logging.h"
#include "runtime.h"
#include "../../../src/modules/logging/internal/log_sinks.h"

extern int wine_nx_runtime_verbose;
void horizon_trace(const char *format, ...);
void carafe_runtime_trace(const char *message);
void carafe_runtime_tracef(const char *format, ...);

static RuntimeContext *trace_runtime;

RuntimeContext *wine_bridge_active_runtime(void)
{
    return trace_runtime;
}

enum {
    TEST_BUDGET = 1024 * 1024,
    TEST_SINK_BUDGET = TEST_BUDGET / 2,
    TEST_URGENT_LIMIT = TEST_SINK_BUDGET - 64 * 1024,
    TEST_NORMAL_LIMIT = TEST_URGENT_LIMIT - 256 * 1024,
    LOG_TEXT_LIMIT = 1022,
    STREAM_TEXT_LIMIT = 511,
    STREAM_LINE_LIMIT = 2000
};

struct GuestProcess {
    unsigned int identifier;
};

static const char runtime_path[] = "logging_test_runtime.log";
static const char mirror_path[] = "logging_test_mirror.log";
static const char second_mirror_path[] = "logging_test_second_mirror.log";
static const char budget_marker[] = "[LOG] the log reached its 0 MiB budget; only terminal lines follow\n";
static const char terminal_records[] = "[EXIT] final exit\n[LIFECYCLE] final status\n[LIFECYCLE] verdict ok\n";

static RuntimeContext *start_runtime_with_log(const char *path, uint64_t budget)
{
    RuntimeContext *context;
    assert(runtime_create(&context) == RUNTIME_STATUS_OK);
#ifdef CARAFE_TEST_ELF_DISCOVERY
    assert(runtime_discover_modules(context) == RUNTIME_STATUS_OK);
#else
    assert(runtime_register_module(context, &logging_module) == RUNTIME_STATUS_OK);
#endif
    assert(runtime_initialize(context) == RUNTIME_STATUS_OK);
    assert(logging_open(context, path, budget) == RUNTIME_STATUS_OK);
    return context;
}

static RuntimeContext *start_runtime(uint64_t budget)
{
    return start_runtime_with_log(runtime_path, budget);
}

static long file_size(const char *path)
{
    FILE *file = fopen(path, "rb");
    assert(file);
    assert(fseek(file, 0, SEEK_END) == 0);
    long size = ftell(file);
    assert(size >= 0);
    assert(fclose(file) == 0);
    return size;
}

static void check_file_range(const char *path, long offset, int origin, const char *expected)
{
    char content[2048];
    size_t size = strlen(expected);
    assert(size < sizeof(content));
    FILE *file = fopen(path, "rb");
    assert(file);
    assert(fseek(file, offset, origin) == 0);
    assert(fread(content, 1, size, file) == size);
    assert(memcmp(content, expected, size) == 0);
    assert(fclose(file) == 0);
}

static void check_file(const char *path, const char *expected)
{
    assert((uint64_t)file_size(path) == strlen(expected));
    check_file_range(path, 0, SEEK_SET, expected);
}

static void write_repeated_records(RuntimeContext *context, size_t remaining, const char *prefix)
{
    char line[LOG_TEXT_LIMIT + 1];
    size_t prefix_size = strlen(prefix);
    while (remaining) {
        size_t record_size = remaining < sizeof(line) ? remaining : sizeof(line);
        if (remaining > sizeof(line) && remaining - sizeof(line) <= prefix_size) {
            record_size -= prefix_size + 1;
        }
        assert(record_size > prefix_size);
        memset(line, 'x', record_size - 1);
        memcpy(line, prefix, prefix_size);
        line[record_size - 1] = '\0';
        assert(logging_write(context, line) == RUNTIME_STATUS_OK);
        remaining -= record_size;
    }
}

static void test_budget_and_terminal_records(void)
{
    RuntimeContext *context = start_runtime(TEST_BUDGET);
    assert(logging_open_mirror(context, mirror_path) == RUNTIME_STATUS_OK);
    write_repeated_records(context, TEST_NORMAL_LIMIT, "");
    assert(logging_flush(context) == RUNTIME_STATUS_OK);
    assert(file_size(runtime_path) == TEST_NORMAL_LIMIT);
    assert(file_size(mirror_path) == TEST_NORMAL_LIMIT);

    assert(logging_write(context, "does not fit") == RUNTIME_STATUS_LIMIT_REACHED);
    assert(logging_write(context, "does not fit again") == RUNTIME_STATUS_LIMIT_REACHED);
    long marked_size = TEST_NORMAL_LIMIT + (long)strlen(budget_marker);
    assert(file_size(runtime_path) == marked_size);
    assert(file_size(mirror_path) == marked_size);
    check_file_range(runtime_path, TEST_NORMAL_LIMIT, SEEK_SET, budget_marker);
    check_file_range(mirror_path, TEST_NORMAL_LIMIT, SEEK_SET, budget_marker);

    write_repeated_records(context, TEST_URGENT_LIMIT - (size_t)marked_size, "[EXC]");
    assert(file_size(runtime_path) == TEST_URGENT_LIMIT);
    assert(file_size(mirror_path) == TEST_URGENT_LIMIT);
    assert(logging_write(context, "[FAIL] cannot consume terminal reserve") == RUNTIME_STATUS_LIMIT_REACHED);
    assert(logging_write(context, "[EXIT] final exit") == RUNTIME_STATUS_OK);
    for (unsigned int attempt = 0; attempt < 100; ++attempt) {
        assert(logging_write(context, "[EXIT] duplicate") == RUNTIME_STATUS_LIMIT_REACHED);
    }
    assert(logging_write(context, "[LIFECYCLE] final status") == RUNTIME_STATUS_OK);
    assert(logging_write(context, "[LIFECYCLE] verdict ok") == RUNTIME_STATUS_OK);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);

    long final_size = TEST_URGENT_LIMIT + (long)strlen(terminal_records);
    assert(file_size(runtime_path) == final_size);
    assert(file_size(mirror_path) == final_size);
    assert(final_size <= TEST_SINK_BUDGET && 2 * final_size <= TEST_BUDGET);
    check_file_range(runtime_path, -(long)strlen(terminal_records), SEEK_END, terminal_records);
    check_file_range(mirror_path, -(long)strlen(terminal_records), SEEK_END, terminal_records);
}

static void test_exact_sink_cap(void)
{
    static const char record[] = "[EXIT] x\n";
    RuntimeContext *context = start_runtime(2 * (sizeof(record) - 1) + 1);
    assert(logging_open_mirror(context, mirror_path) == RUNTIME_STATUS_OK);
    assert(logging_write(context, "normal") == RUNTIME_STATUS_LIMIT_REACHED);
    assert(logging_write(context, "[EXC] urgent") == RUNTIME_STATUS_LIMIT_REACHED);
    assert(logging_write(context, "[EXIT] x") == RUNTIME_STATUS_OK);
    assert(logging_write(context, "[LIFECYCLE] final cannot fit") == RUNTIME_STATUS_LIMIT_REACHED);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
    check_file(runtime_path, record);
    check_file(mirror_path, record);
}

static void test_mirror_rotation(void)
{
    RuntimeContext *context = start_runtime(TEST_BUDGET);
    assert(logging_write(context, "startup") == RUNTIME_STATUS_OK);
    assert(logging_open_mirror(context, "CARAFE-RUNTIME.LOG") == RUNTIME_STATUS_INVALID_ARGUMENT);
    assert(logging_open_mirror(context, "CARAFE-RUNTIME.1.LOG") == RUNTIME_STATUS_INVALID_ARGUMENT);
    assert(logging_open_mirror(context, "CARAFE-RUNTIME.5.LOG") == RUNTIME_STATUS_INVALID_ARGUMENT);
    assert(logging_open_mirror(context, "./LOGGING_TEST_RUNTIME.LOG") == RUNTIME_STATUS_INVALID_ARGUMENT);
    assert(logging_open_mirror(context, mirror_path) == RUNTIME_STATUS_OK);
    check_file(mirror_path, "startup\n");
    assert(logging_write(context, "first mirror") == RUNTIME_STATUS_OK);
    assert(logging_open_mirror(context, second_mirror_path) == RUNTIME_STATUS_OK);
    check_file(mirror_path, "startup\nfirst mirror\n");
    check_file(second_mirror_path, "startup\nfirst mirror\n");
    assert(logging_write(context, "second mirror") == RUNTIME_STATUS_OK);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
    check_file(mirror_path, "startup\nfirst mirror\n");
    check_file(second_mirror_path, "startup\nfirst mirror\nsecond mirror\n");
}

static void test_runtime_log_rotation(void)
{
    static const char current[] = "./carafe-runtime.log";
    static const char *const rotated[5] = {
        "./carafe-runtime.1.log",
        "./carafe-runtime.2.log",
        "./carafe-runtime.3.log",
        "./carafe-runtime.4.log",
        "./carafe-runtime.5.log",
    };

    RuntimeContext *context = start_runtime_with_log(current, 0);
    assert(logging_write(context, "launch 1") == RUNTIME_STATUS_OK);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);

    context = start_runtime_with_log(current, 0);
    check_file(current, "");
    check_file(rotated[0], "launch 1\n");
    assert(logging_publish(context, "launch 2") == RUNTIME_STATUS_OK);
    assert(logging_suspend(context) == RUNTIME_STATUS_OK);
    assert(logging_resume(context) == RUNTIME_STATUS_OK);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
    check_file(rotated[0], "launch 1\n");

    for (unsigned int launch = 3; launch <= 6; ++launch) {
        char message[32];
        int size = snprintf(message, sizeof(message), "launch %u", launch);
        assert(size > 0 && (size_t)size < sizeof(message));
        context = start_runtime_with_log(current, 0);
        assert(logging_write(context, message) == RUNTIME_STATUS_OK);
        assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
    }

    check_file(current, "launch 6\n");
    check_file(rotated[0], "launch 5\n");
    check_file(rotated[1], "launch 4\n");
    check_file(rotated[2], "launch 3\n");
    check_file(rotated[3], "launch 2\n");
    check_file(rotated[4], "launch 1\n");

    context = start_runtime_with_log(current, 0);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
    check_file(current, "");
    check_file(rotated[0], "launch 6\n");
    check_file(rotated[1], "launch 5\n");
    check_file(rotated[2], "launch 4\n");
    check_file(rotated[3], "launch 3\n");
    check_file(rotated[4], "launch 2\n");

    assert(remove(current) == 0);
    context = start_runtime_with_log(current, 0);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
    check_file(current, "");
    assert(fopen(rotated[0], "rb") == NULL);
    check_file(rotated[1], "launch 6\n");
    check_file(rotated[2], "launch 5\n");
    check_file(rotated[3], "launch 4\n");
    check_file(rotated[4], "launch 3\n");

    assert(remove(current) == 0);
    for (unsigned int index = 1; index < 5; ++index) {
        assert(remove(rotated[index]) == 0);
    }
}

static void test_mirror_startup_copy_budget(void)
{
    RuntimeContext *context = start_runtime(TEST_BUDGET);
    write_repeated_records(context, TEST_URGENT_LIMIT, "[EXC]");
    assert(logging_write(context, "[EXIT] first") == RUNTIME_STATUS_OK);
    assert(logging_open_mirror(context, mirror_path) == RUNTIME_STATUS_LIMIT_REACHED);
    assert(file_size(mirror_path) == TEST_URGENT_LIMIT);
    assert(logging_write(context, "[LIFECYCLE] final ok") == RUNTIME_STATUS_OK);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
    check_file_range(mirror_path, TEST_URGENT_LIMIT, SEEK_SET, "[LIFECYCLE] final ok\n");
    assert(file_size(mirror_path) == TEST_URGENT_LIMIT + (long)strlen("[LIFECYCLE] final ok\n"));
}

static void test_record_truncation(void)
{
    char long_line[LOG_TEXT_LIMIT + 3];
    char clipped_record[LOG_TEXT_LIMIT + 2];
    memset(long_line, 'a', sizeof(long_line) - 1);
    long_line[sizeof(long_line) - 1] = '\0';
    memcpy(clipped_record, long_line, LOG_TEXT_LIMIT);
    memcpy(clipped_record + LOG_TEXT_LIMIT, "\n", sizeof("\n"));

    RuntimeContext *context = start_runtime(0);
    assert(logging_write(context, long_line) == RUNTIME_STATUS_LIMIT_REACHED);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
    check_file(runtime_path, clipped_record);
}

static void feed_text(RuntimeContext *context, LoggingStream stream, const char *text)
{
    assert(logging_feed_stream(context, stream, text, strlen(text)) == RUNTIME_STATUS_OK);
}

static void test_stream_splitting_and_lifecycle_flush(void)
{
    static const char first_chunk[] = "one  \r\nline";
    static const char second_chunk[] = "\bX\t\001\177\n   \nprogress";
    RuntimeContext *context = start_runtime(0);
    assert(logging_open_mirror(context, mirror_path) == RUNTIME_STATUS_OK);
    feed_text(context, LOGGING_STANDARD_OUTPUT, first_chunk);
    feed_text(context, LOGGING_STANDARD_OUTPUT, second_chunk);
    feed_text(context, LOGGING_STANDARD_ERROR, "error");
    for (unsigned int tick = 0; tick < 4; ++tick) {
        assert(logging_tick(context) == RUNTIME_STATUS_OK);
    }
    check_file(runtime_path, "[STDOUT] one\n[STDOUT] linX\t\n");
    assert(logging_tick(context) == RUNTIME_STATUS_OK);
    check_file(runtime_path, "[STDOUT] one\n[STDOUT] linX\t\n[STDOUT] progress\n[STDERR] error\n");

    feed_text(context, LOGGING_STANDARD_OUTPUT, "exit tail");
    struct GuestProcess process = { .identifier = 1 };
    assert(runtime_notify_process_exited(context, &process) == RUNTIME_STATUS_OK);
    static const char expected_at_exit[] =
        "[STDOUT] one\n[STDOUT] linX\t\n[STDOUT] progress\n[STDERR] error\n[STDOUT] exit tail\n";
    check_file(runtime_path, expected_at_exit);
    check_file(mirror_path, expected_at_exit);

    LoggingStreamStatistics statistics;
    assert(logging_stream_statistics(context, LOGGING_STANDARD_OUTPUT, &statistics) == RUNTIME_STATUS_OK);
    assert(statistics.bytes_received == strlen(first_chunk) + strlen(second_chunk) + strlen("exit tail"));
    assert(statistics.lines_emitted == 4);
    feed_text(context, LOGGING_STANDARD_ERROR, "shutdown tail");
    assert(runtime_shutdown(context) == RUNTIME_STATUS_OK);
    static const char expected_at_shutdown[] =
        "[STDOUT] one\n[STDOUT] linX\t\n[STDOUT] progress\n[STDERR] error\n"
        "[STDOUT] exit tail\n[STDERR] shutdown tail\n";
    check_file(runtime_path, expected_at_shutdown);
    check_file(mirror_path, expected_at_shutdown);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
}

static void test_stream_length_and_line_cap(void)
{
    char long_line[STREAM_TEXT_LIMIT + 2];
    memset(long_line, 'x', STREAM_TEXT_LIMIT);
    memcpy(long_line + STREAM_TEXT_LIMIT, "Z", sizeof("Z"));

    RuntimeContext *context = start_runtime(0);
    feed_text(context, LOGGING_STANDARD_OUTPUT, long_line);
    feed_text(context, LOGGING_STANDARD_OUTPUT, "\n");
    assert(logging_flush(context) == RUNTIME_STATUS_OK);
    char split_records[STREAM_TEXT_LIMIT + 2 * sizeof("[STDOUT] ") + sizeof("Z\n")];
    int size = snprintf(split_records, sizeof(split_records), "[STDOUT] %.*s\n[STDOUT] Z\n",
                        STREAM_TEXT_LIMIT, long_line);
    assert(size > 0 && (size_t)size < sizeof(split_records));
    check_file(runtime_path, split_records);

    for (unsigned int index = 0; index < STREAM_LINE_LIMIT - 2; ++index) {
        feed_text(context, LOGGING_STANDARD_OUTPUT, "repeat\n");
    }
    static const char hidden[] = "hidden\nhidden\n";
    assert(logging_feed_stream(context, LOGGING_STANDARD_OUTPUT, hidden, sizeof(hidden) - 1)
           == RUNTIME_STATUS_LIMIT_REACHED);
    feed_text(context, LOGGING_STANDARD_ERROR, "independent\n");
    LoggingStreamStatistics statistics;
    assert(logging_stream_statistics(context, LOGGING_STANDARD_OUTPUT, &statistics) == RUNTIME_STATUS_OK);
    assert(statistics.lines_emitted == STREAM_LINE_LIMIT + 2);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
    static const char tail[] = "[STDOUT] (further output only in stdout.txt)\n[STDERR] independent\n";
    assert(file_size(runtime_path) == size + (STREAM_LINE_LIMIT - 2) * (long)strlen("[STDOUT] repeat\n")
                                      + (long)strlen(tail));
    check_file_range(runtime_path, -(long)strlen(tail), SEEK_END, tail);
}

typedef struct SnapshotCounter {
    const char *name;
    unsigned int value;
    unsigned int calls;
} SnapshotCounter;

typedef struct SnapshotCapture {
    char line[64];
    RuntimeStatus result;
} SnapshotCapture;

static RuntimeStatus provide_counter(void *user_data, LoggingDiagnosticEmit emit, void *emit_data)
{
    SnapshotCounter *counter = user_data;
    char line[64];
    int size = snprintf(line, sizeof(line), "%s=%u", counter->name, counter->value);
    assert(size > 0 && (size_t)size < sizeof(line));
    ++counter->calls;
    return emit(emit_data, line);
}

static RuntimeStatus capture_snapshot(void *user_data, const char *line)
{
    SnapshotCapture *capture = user_data;
    assert(strlen(line) < sizeof(capture->line));
    memcpy(capture->line, line, strlen(line) + 1);
    return capture->result;
}

static void test_diagnostic_providers(void)
{
    SnapshotCounter counters[] = {
        [LOGGING_DIAGNOSTIC_SERVER_STALLS] = { .name = "server_stalls", .value = 7 },
        [LOGGING_DIAGNOSTIC_GUEST_STALLS] = { .name = "guest_stalls", .value = 3 },
        [LOGGING_DIAGNOSTIC_WAITS] = { .name = "waits", .value = 14 },
        [LOGGING_DIAGNOSTIC_FEX] = { .name = "fex_compiled_blocks", .value = 91 },
        [LOGGING_DIAGNOSTIC_BENCHMARK] = { .name = "bench_samples", .value = 32 },
    };
    RuntimeContext *context = start_runtime(0);
    for (unsigned int kind = 0; kind < LOGGING_DIAGNOSTIC_KIND_COUNT; ++kind) {
        assert(logging_register_provider(context, (LoggingDiagnosticKind)kind, provide_counter, &counters[kind])
               == RUNTIME_STATUS_OK);
        assert(logging_collect_snapshot(context, (LoggingDiagnosticKind)kind, NULL, NULL) == RUNTIME_STATUS_OK);
        assert(counters[kind].calls == 1);
    }
    assert(logging_register_provider(context, LOGGING_DIAGNOSTIC_WAITS, provide_counter, &counters[0])
           == RUNTIME_STATUS_ALREADY_EXISTS);
    counters[LOGGING_DIAGNOSTIC_WAITS].value = 26;
    SnapshotCapture capture = { .result = RUNTIME_STATUS_IO_ERROR };
    assert(logging_collect_snapshot(context, LOGGING_DIAGNOSTIC_WAITS, capture_snapshot, &capture)
           == RUNTIME_STATUS_IO_ERROR);
    assert(strcmp(capture.line, "waits=26") == 0);
    assert(logging_unregister_provider(context, LOGGING_DIAGNOSTIC_WAITS) == RUNTIME_STATUS_OK);
    assert(logging_collect_snapshot(context, LOGGING_DIAGNOSTIC_WAITS, NULL, NULL) == RUNTIME_STATUS_NOT_FOUND);

    assert(runtime_shutdown(context) == RUNTIME_STATUS_OK);
    check_file(runtime_path, "server_stalls=7\nguest_stalls=3\nwaits=14\nfex_compiled_blocks=91\nbench_samples=32\n");
    assert(runtime_initialize(context) == RUNTIME_STATUS_OK);
    assert(logging_collect_snapshot(context, LOGGING_DIAGNOSTIC_FEX, NULL, NULL) == RUNTIME_STATUS_NOT_FOUND);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
}

static void test_published_record_and_continued_logging(void)
{
    RuntimeContext *context = start_runtime(0);
    assert(logging_open_mirror(context, mirror_path) == RUNTIME_STATUS_OK);
    assert(logging_write(context, "startup") == RUNTIME_STATUS_OK);
    assert(logging_publish(context, "ready") == RUNTIME_STATUS_OK);
    check_file(runtime_path, "startup\nready\n");
    check_file(mirror_path, "startup\nready\n");
    assert(logging_write(context, "running") == RUNTIME_STATUS_OK);
    assert(logging_publish(context, "checkpoint") == RUNTIME_STATUS_OK);
    check_file(runtime_path, "startup\nready\nrunning\ncheckpoint\n");
    check_file(mirror_path, "startup\nready\nrunning\ncheckpoint\n");
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
}

static void test_suspend_and_resume(void)
{
    RuntimeContext *context = start_runtime(0);
    assert(logging_open_mirror(context, mirror_path) == RUNTIME_STATUS_OK);
    assert(logging_write(context, "before restart") == RUNTIME_STATUS_OK);
    assert(logging_feed_stream(context, LOGGING_STANDARD_OUTPUT, "partial", 7) == RUNTIME_STATUS_OK);
    assert(logging_suspend(context) == RUNTIME_STATUS_OK);
    check_file(runtime_path, "before restart\n[STDOUT] partial\n");
    check_file(mirror_path, "before restart\n[STDOUT] partial\n");
    assert(logging_write(context, "must not appear") == RUNTIME_STATUS_NOT_FOUND);
    assert(logging_resume(context) == RUNTIME_STATUS_OK);
    assert(logging_write(context, "after failed restart") == RUNTIME_STATUS_OK);
    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
    check_file(runtime_path, "before restart\n[STDOUT] partial\nafter failed restart\n");
    check_file(mirror_path, "before restart\n[STDOUT] partial\nafter failed restart\n");
}

static void test_trace_verbosity(void)
{
    static const char quiet_log[] =
        "[BOOT] guest 7\n"
        "[CARAFE] loading screen drawn at 0 s, 1280x720\n"
        "[CARAFE] loading screen hidden after 34 s: the game drew its picture\n"
        "[EXIT] NtTerminateProcess(self) exit_code=0x00000000\n";
    trace_runtime = start_runtime(0);
    assert(!wine_nx_runtime_verbose);
    errno = EAGAIN;
    horizon_trace("[VA] reservation %d", 7);
    carafe_runtime_tracef("[BOOT] guest %d", 7);
    horizon_trace("[CARAFE] loading screen drawn at %u s, %ux%u", 0u, 1280u, 720u);
    carafe_runtime_trace("[CARAFE] loading screen hidden after 34 s: the game drew its picture");
    carafe_runtime_trace("[EXIT] NtTerminateProcess(self) exit_code=0x00000000");
    assert(errno == EAGAIN);
    assert(logging_flush(trace_runtime) == RUNTIME_STATUS_OK);
    check_file(runtime_path, quiet_log);

    wine_nx_runtime_verbose = 1;
    horizon_trace("[VA] reservation %d", 8);
    assert(runtime_destroy(trace_runtime) == RUNTIME_STATUS_OK);
    trace_runtime = NULL;
    wine_nx_runtime_verbose = 0;
    check_file_range(runtime_path, 0, SEEK_SET, quiet_log);
    check_file_range(runtime_path, (long)strlen(quiet_log), SEEK_SET, "[VA] reservation 8\n");
    assert(file_size(runtime_path) == (long)(strlen(quiet_log) + sizeof("[VA] reservation 8\n") - 1));
}

static void sleep_ms(unsigned int milliseconds)
{
    struct timespec delay = {
        .tv_sec = (time_t)(milliseconds / 1000u),
        .tv_nsec = (long)(milliseconds % 1000u) * 1000000L
    };
    nanosleep(&delay, NULL);
}

static void test_periodic_flush(void)
{
    logging_set_flush_interval_for_test(20);
    RuntimeContext *context = start_runtime(0);
    assert(logging_open_mirror(context, mirror_path) == RUNTIME_STATUS_OK);
    uint64_t initial_flushes = logging_periodic_flush_count_for_test();
    assert(logging_write(context, "buffered line 1") == RUNTIME_STATUS_OK);
    assert(file_size(runtime_path) == 0);

    for (unsigned int attempt = 0; attempt < 50; ++attempt) {
        if ((uint64_t)file_size(runtime_path) == strlen("buffered line 1\n"))
            break;
        sleep_ms(10);
    }
    check_file(runtime_path, "buffered line 1\n");
    check_file(mirror_path, "buffered line 1\n");
    uint64_t after_first_flush = logging_periodic_flush_count_for_test();
    assert(after_first_flush == initial_flushes + 1);

    sleep_ms(100);
    assert(logging_periodic_flush_count_for_test() == after_first_flush);

    assert(logging_write(context, "buffered line 2") == RUNTIME_STATUS_OK);
    for (unsigned int attempt = 0; attempt < 50; ++attempt) {
        if ((uint64_t)file_size(runtime_path) == strlen("buffered line 1\nbuffered line 2\n"))
            break;
        sleep_ms(10);
    }
    check_file(runtime_path, "buffered line 1\nbuffered line 2\n");
    check_file(mirror_path, "buffered line 1\nbuffered line 2\n");
    assert(logging_periodic_flush_count_for_test() == after_first_flush + 1);

    assert(runtime_destroy(context) == RUNTIME_STATUS_OK);
    logging_set_flush_interval_for_test(0);
}

int main(void)
{
    test_budget_and_terminal_records();
    test_exact_sink_cap();
    test_mirror_rotation();
    test_runtime_log_rotation();
    test_mirror_startup_copy_budget();
    test_record_truncation();
    test_stream_splitting_and_lifecycle_flush();
    test_stream_length_and_line_cap();
    test_diagnostic_providers();
    test_published_record_and_continued_logging();
    test_suspend_and_resume();
    test_trace_verbosity();
    test_periodic_flush();
    assert(remove(runtime_path) == 0);
    assert(remove(mirror_path) == 0);
    assert(remove(second_mirror_path) == 0);
    return 0;
}
