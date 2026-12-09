#include "log_sinks.h"

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/stat.h>
#endif

enum {
    MEBIBYTE = 1024 * 1024,
    URGENT_RESERVE_BYTES = 256 * 1024,
    TERMINAL_RESERVE_BYTES = 64 * 1024,
    LOG_RUNTIME_BUFFER_BYTES = 64 * 1024,
    LOG_RECORD_CAPACITY = 1024,
    LOG_STARTUP_COPY_CHUNK_BYTES = 4096,
    LOG_BUDGET_MARKER_CAPACITY = 128,
    LOG_CONTENTION_MARKER_CAPACITY = 96,
    LOG_ROTATION_HISTORY = 5
};

typedef enum LoggingPriority {
    LOGGING_NORMAL,
    LOGGING_URGENT,
    LOGGING_TERMINAL_EXIT,
    LOGGING_TERMINAL_FINAL,
    LOGGING_TERMINAL_VERDICT
} LoggingPriority;

static char runtime_file_buffer[LOG_RUNTIME_BUFFER_BYTES];
static const char runtime_basename[] = "carafe-runtime.log";
static const char runtime_stem[] = "carafe-runtime";
static const char runtime_extension[] = ".log";

RuntimeStatus logging_merge_status(RuntimeStatus first, RuntimeStatus second)
{
    if (first == RUNTIME_STATUS_OK || second == RUNTIME_STATUS_IO_ERROR ||
        (first == RUNTIME_STATUS_LIMIT_REACHED && second != RUNTIME_STATUS_OK)) {
        return second;
    }
    return first;
}

static bool starts_with(const char *line, const char *prefix)
{
    return strncmp(line, prefix, strlen(prefix)) == 0;
}

static LoggingPriority classify_line(const char *line)
{
    if (starts_with(line, "[EXIT]")) {
        return LOGGING_TERMINAL_EXIT;
    }
    if (starts_with(line, "[LIFECYCLE] final")) {
        return LOGGING_TERMINAL_FINAL;
    }
    if (starts_with(line, "[LIFECYCLE] verdict")) {
        return LOGGING_TERMINAL_VERDICT;
    }
    if (starts_with(line, "[EXC]") || starts_with(line, "[FAIL]") || starts_with(line, "[PE32 TEST]")) {
        return LOGGING_URGENT;
    }
    return LOGGING_NORMAL;
}

static uint64_t budget_after_reserve(uint64_t budget, uint64_t reserve)
{
    return budget > reserve ? budget - reserve : 0;
}

static bool record_fits(const LoggingSink *sink, uint64_t limit, size_t size)
{
    return sink->bytes_written <= limit && size <= limit - sink->bytes_written;
}

static RuntimeStatus flush_sink(const LoggingSink *sink)
{
    return sink->file && fflush(sink->file) != 0 ? RUNTIME_STATUS_IO_ERROR : RUNTIME_STATUS_OK;
}

static RuntimeStatus write_bytes(LoggingSink *sink, const char *bytes, size_t size)
{
    size_t written = fwrite(bytes, 1, size, sink->file);
    sink->bytes_written += written;
    return written == size ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
}

static RuntimeStatus note_budget_reached(LoggingSink *sink, uint64_t budget, uint64_t urgent_limit)
{
    if (sink->budget_noted) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    sink->budget_noted = true;
    char marker[LOG_BUDGET_MARKER_CAPACITY];
    int marker_size = snprintf(marker, sizeof(marker),
                               "[LOG] the log reached its %" PRIu64 " MiB budget; only terminal lines follow\n",
                               budget / MEBIBYTE);
    if (marker_size < 0 || (size_t)marker_size >= sizeof(marker)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    if (!record_fits(sink, urgent_limit, (size_t)marker_size)) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    RuntimeStatus status = write_bytes(sink, marker, (size_t)marker_size);
    status = logging_merge_status(status, flush_sink(sink));
    return logging_merge_status(status, RUNTIME_STATUS_LIMIT_REACHED);
}

static RuntimeStatus write_terminal(LoggingSink *sink, uint64_t budget, LoggingPriority priority,
                                    const char *bytes, size_t size)
{
    unsigned int record = 1u << (priority - LOGGING_TERMINAL_EXIT);
    if ((sink->terminal_records & record) || !record_fits(sink, budget, size)) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    RuntimeStatus status = write_bytes(sink, bytes, size);
    if (status == RUNTIME_STATUS_OK) {
        sink->terminal_records |= record;
    }
    return status;
}

static RuntimeStatus write_budgeted(LoggingSink *sink, uint64_t budget, LoggingPriority priority,
                                    const char *bytes, size_t size)
{
    if (priority >= LOGGING_TERMINAL_EXIT) {
        return write_terminal(sink, budget, priority, bytes, size);
    }
    uint64_t urgent_limit = budget_after_reserve(budget, TERMINAL_RESERVE_BYTES);
    uint64_t limit = priority == LOGGING_URGENT ? urgent_limit
                                               : budget_after_reserve(urgent_limit, URGENT_RESERVE_BYTES);
    if (record_fits(sink, limit, size)) {
        return write_bytes(sink, bytes, size);
    }
    return priority == LOGGING_NORMAL ? note_budget_reached(sink, budget, urgent_limit)
                                       : RUNTIME_STATUS_LIMIT_REACHED;
}

static RuntimeStatus write_line(LoggingSink *sink, uint64_t budget, LoggingPriority priority,
                                const char *record, size_t size)
{
    if (!sink->file) {
        return RUNTIME_STATUS_OK;
    }
    RuntimeStatus status = write_budgeted(sink, budget, priority, record, size);
    return priority == LOGGING_NORMAL ? status : logging_merge_status(status, flush_sink(sink));
}

RuntimeStatus logging_sinks_write(LoggingSinks *sinks, const char *line)
{
    if (!sinks->runtime.file) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    char record[LOG_RECORD_CAPACITY];
    size_t size = 0;
    while (size < sizeof(record) - 2 && line[size]) {
        ++size;
    }
    bool clipped = line[size] != '\0';
    memcpy(record, line, size);
    record[size++] = '\n';
    LoggingPriority priority = classify_line(line);
    RuntimeStatus status = write_line(&sinks->runtime, sinks->sink_budget, priority, record, size);
    status = logging_merge_status(status, write_line(&sinks->mirror, sinks->sink_budget, priority, record, size));
    if (priority == LOGGING_NORMAL) {
        atomic_store_explicit(&sinks->pending_flush, true, memory_order_release);
    }
    return logging_merge_status(status, clipped ? RUNTIME_STATUS_LIMIT_REACHED : RUNTIME_STATUS_OK);
}

RuntimeStatus logging_sinks_report_dropped(LoggingSinks *sinks, unsigned int dropped_lines)
{
    if (!sinks->runtime.file || !dropped_lines) {
        return RUNTIME_STATUS_OK;
    }
    char marker[LOG_CONTENTION_MARKER_CAPACITY];
    int size = snprintf(marker, sizeof(marker), "[LOG] %u lines dropped while the card was busy\n", dropped_lines);
    if (size < 0 || (size_t)size >= sizeof(marker)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    RuntimeStatus status = write_budgeted(&sinks->runtime, sinks->sink_budget, LOGGING_URGENT, marker, (size_t)size);
    atomic_store_explicit(&sinks->pending_flush, true, memory_order_release);
    return status;
}

static const char *path_basename(const char *path)
{
    const char *basename = path;
    for (; *path; ++path) {
        if (*path == '/' || *path == '\\') {
            basename = path + 1;
        }
    }
    return basename;
}

static unsigned char fold_ascii(unsigned char character)
{
    return character >= 'A' && character <= 'Z' ? (unsigned char)(character + ('a' - 'A')) : character;
}

static bool same_basename(const char *left, const char *right)
{
    while (*left && fold_ascii((unsigned char)*left) == fold_ascii((unsigned char)*right)) {
        ++left;
        ++right;
    }
    return *left == *right;
}

static bool same_prefix(const char *left, const char *right, size_t length)
{
    for (size_t index = 0; index < length; ++index) {
        if (!left[index] || fold_ascii((unsigned char)left[index]) != fold_ascii((unsigned char)right[index])) {
            return false;
        }
    }
    return true;
}

static bool is_rotated_runtime_basename(const char *basename)
{
    size_t stem_length = sizeof(runtime_stem) - 1;
    size_t extension_length = sizeof(runtime_extension) - 1;
    if (!same_prefix(basename, runtime_stem, stem_length) || basename[stem_length] != '.') {
        return false;
    }
    char slot = basename[stem_length + 1];
    if (slot < '1' || slot > '0' + LOG_ROTATION_HISTORY) {
        return false;
    }
    return same_basename(basename + stem_length + 2, runtime_extension) &&
           strlen(basename) == stem_length + 2 + extension_length;
}

static RuntimeStatus rotate_single_log(const char *from, const char *to)
{
#ifdef _WIN32
    DWORD attributes = GetFileAttributesA(from);
    if (attributes == INVALID_FILE_ATTRIBUTES)
        return GetLastError() == ERROR_FILE_NOT_FOUND ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
    if (attributes & FILE_ATTRIBUTE_DIRECTORY)
        return RUNTIME_STATUS_IO_ERROR;
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
#else
    struct stat info;
    if (stat(from, &info) != 0)
        return errno == ENOENT ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
    if (!S_ISREG(info.st_mode))
        return RUNTIME_STATUS_IO_ERROR;
    if (rename(from, to) == 0)
        return RUNTIME_STATUS_OK;
    if (errno != EEXIST || stat(to, &info) != 0 || !S_ISREG(info.st_mode) ||
        remove(to) != 0 || rename(from, to) != 0)
        return RUNTIME_STATUS_IO_ERROR;
    return RUNTIME_STATUS_OK;
#endif
}

static RuntimeStatus rotate_runtime_log(const char *path, size_t path_size)
{
    size_t length = path_size - 1;
    size_t extension_length = sizeof(runtime_extension) - 1;
    if (length <= extension_length ||
        !same_basename(path + length - extension_length, runtime_extension)) {
        return RUNTIME_STATUS_OK;
    }
    int stem = (int)(length - extension_length);
    size_t scratch_size = path_size + 16;
    char *from = malloc(scratch_size);
    char *to = malloc(scratch_size);
    if (!from || !to) {
        free(from);
        free(to);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    RuntimeStatus status = RUNTIME_STATUS_OK;
    for (int index = LOG_ROTATION_HISTORY - 1; index >= 0 && status == RUNTIME_STATUS_OK; --index) {
        int from_size = index == 0
            ? snprintf(from, scratch_size, "%s", path)
            : snprintf(from, scratch_size, "%.*s.%d%s", stem, path, index, runtime_extension);
        int to_size = snprintf(to, scratch_size, "%.*s.%d%s", stem, path, index + 1, runtime_extension);
        if (from_size < 0 || (size_t)from_size >= scratch_size ||
            to_size < 0 || (size_t)to_size >= scratch_size) {
            status = RUNTIME_STATUS_INTERNAL_ERROR;
            break;
        }
        status = rotate_single_log(from, to);
    }
    free(from);
    free(to);
    return status;
}

RuntimeStatus logging_sinks_open(LoggingSinks *sinks, const char *path, uint64_t budget_bytes)
{
    if (sinks->runtime_path) {
        return RUNTIME_STATUS_ALREADY_EXISTS;
    }
    size_t path_size = strlen(path) + 1;
    const char *basename = path_basename(path);
    bool rotate = same_basename(basename, runtime_basename);
    char *saved_path = malloc(path_size);
    if (!saved_path) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    if (rotate) {
        RuntimeStatus status = rotate_runtime_log(path, path_size);
        if (status != RUNTIME_STATUS_OK) {
            free(saved_path);
            return status;
        }
    }
    memcpy(saved_path, path, path_size);
    FILE *file = fopen(path, "wb");
    if (!file) {
        free(saved_path);
        return RUNTIME_STATUS_IO_ERROR;
    }
    LoggingSink runtime = { .file = file };
    if (setvbuf(file, runtime_file_buffer, _IOFBF, sizeof(runtime_file_buffer)) != 0) {
        int close_result = fclose(file);
        free(saved_path);
        return close_result == 0 ? RUNTIME_STATUS_OUT_OF_MEMORY : RUNTIME_STATUS_IO_ERROR;
    }
    sinks->runtime = runtime;
    sinks->runtime_path = saved_path;
    sinks->sink_budget = budget_bytes / 2;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus logging_sinks_report_stream_limit(LoggingSinks *sinks, const char *tag, const char *file)
{
    const char *path = sinks->runtime_path;
    size_t directory_size = (size_t)(path_basename(path) - path);
    char marker[LOG_RECORD_CAPACITY];
    if (directory_size >= sizeof(marker)) {
        directory_size = sizeof(marker) - 1;
    }
    int size = snprintf(marker, sizeof(marker), "%s (further output only in %.*s%s)",
                        tag, (int)directory_size, path, file);
    if (size < 0) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    return logging_merge_status(logging_sinks_write(sinks, marker), RUNTIME_STATUS_LIMIT_REACHED);
}

static RuntimeStatus copy_startup_log(LoggingSink *sink, uint64_t budget, FILE *source)
{
    char chunk[LOG_STARTUP_COPY_CHUNK_BYTES];
    size_t size;
    while ((size = fread(chunk, 1, sizeof(chunk), source)) != 0) {
        RuntimeStatus status = write_budgeted(sink, budget, LOGGING_URGENT, chunk, size);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
    }
    return ferror(source) ? RUNTIME_STATUS_IO_ERROR : RUNTIME_STATUS_OK;
}

static RuntimeStatus suspend_sink(LoggingSink *sink)
{
    int result = sink->file ? fclose(sink->file) : 0;
    sink->file = NULL;
    return result == 0 ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
}

static RuntimeStatus close_mirror(LoggingSinks *sinks)
{
    RuntimeStatus status = suspend_sink(&sinks->mirror);
    sinks->mirror = (LoggingSink){0};
    free(sinks->mirror_path);
    sinks->mirror_path = NULL;
    return status;
}

static RuntimeStatus replace_mirror(LoggingSinks *sinks, const char *path, FILE *source)
{
    size_t path_size = strlen(path) + 1;
    char *saved_path = malloc(path_size);
    if (!saved_path)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    memcpy(saved_path, path, path_size);
    RuntimeStatus status = close_mirror(sinks);
    if (status != RUNTIME_STATUS_OK) {
        free(saved_path);
        return status;
    }
    sinks->mirror.file = fopen(path, "wb");
    if (!sinks->mirror.file) {
        free(saved_path);
        return RUNTIME_STATUS_IO_ERROR;
    }
    sinks->mirror_path = saved_path;
    status = copy_startup_log(&sinks->mirror, sinks->sink_budget, source);
    status = logging_merge_status(status, flush_sink(&sinks->mirror));
    if (status == RUNTIME_STATUS_IO_ERROR) {
        return logging_merge_status(status, close_mirror(sinks));
    }
    return status;
}

RuntimeStatus logging_sinks_open_mirror(LoggingSinks *sinks, const char *path)
{
    if (!sinks->runtime.file) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    const char *basename = path_basename(path);
    if (!*basename || same_basename(basename, runtime_basename) || is_rotated_runtime_basename(basename) ||
        same_basename(basename, path_basename(sinks->runtime_path))) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (flush_sink(&sinks->runtime) != RUNTIME_STATUS_OK) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    FILE *source = fopen(sinks->runtime_path, "rb");
    if (!source) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    RuntimeStatus status = replace_mirror(sinks, path, source);
    return logging_merge_status(status, fclose(source) == 0 ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR);
}

RuntimeStatus logging_sinks_flush(LoggingSinks *sinks)
{
    RuntimeStatus status = flush_sink(&sinks->runtime);
    status = logging_merge_status(status, flush_sink(&sinks->mirror));
    if (status == RUNTIME_STATUS_OK) {
        atomic_store_explicit(&sinks->pending_flush, false, memory_order_release);
    }
    return status;
}

RuntimeStatus logging_sinks_publish(LoggingSinks *sinks)
{
    if (!sinks->runtime.file)
        return RUNTIME_STATUS_NOT_FOUND;
    RuntimeStatus status = flush_sink(&sinks->mirror);
    if (fclose(sinks->runtime.file) != 0)
        status = RUNTIME_STATUS_IO_ERROR;
    atomic_store_explicit(&sinks->pending_flush, false, memory_order_release);
    sinks->runtime.file = fopen(sinks->runtime_path, "ab");
    if (!sinks->runtime.file ||
        setvbuf(sinks->runtime.file, runtime_file_buffer, _IOFBF, sizeof(runtime_file_buffer)) != 0)
        return RUNTIME_STATUS_IO_ERROR;
    return status;
}

RuntimeStatus logging_sinks_suspend(LoggingSinks *sinks)
{
    atomic_store_explicit(&sinks->pending_flush, false, memory_order_release);
    RuntimeStatus status = suspend_sink(&sinks->runtime);
    return logging_merge_status(status, suspend_sink(&sinks->mirror));
}

static RuntimeStatus resume_sink(LoggingSink *sink, const char *path, bool buffered)
{
    if (!path || sink->file)
        return RUNTIME_STATUS_OK;
    sink->file = fopen(path, "ab");
    if (!sink->file)
        return RUNTIME_STATUS_IO_ERROR;
    if (buffered && setvbuf(sink->file, runtime_file_buffer, _IOFBF, sizeof(runtime_file_buffer)) != 0) {
        (void)suspend_sink(sink);
        return RUNTIME_STATUS_IO_ERROR;
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus logging_sinks_resume(LoggingSinks *sinks)
{
    RuntimeStatus status = resume_sink(&sinks->runtime, sinks->runtime_path, true);
    if (status != RUNTIME_STATUS_OK)
        return status;
    return resume_sink(&sinks->mirror, sinks->mirror_path, false);
}

RuntimeStatus logging_sinks_close(LoggingSinks *sinks)
{
    RuntimeStatus status = logging_sinks_suspend(sinks);
    free(sinks->runtime_path);
    free(sinks->mirror_path);
    *sinks = (LoggingSinks){0};
    return status;
}
