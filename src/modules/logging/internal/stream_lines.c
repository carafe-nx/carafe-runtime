#include "stream_lines.h"

enum {
    STREAM_TAG_CAPACITY = sizeof("[STDERR] "),
    STREAM_RECORD_CAPACITY = STREAM_LINE_CAPACITY + STREAM_TAG_CAPACITY,
    FIRST_PRINTABLE_BYTE = 0x20,
    DELETE_BYTE = 0x7f
};

static RuntimeStatus write_stream_line(LoggingStreamLines *lines, LoggingSinks *sinks, LoggingStream stream)
{
    bool standard_output = stream == LOGGING_STANDARD_OUTPUT;
    const char *tag = standard_output ? "[STDOUT]" : "[STDERR]";
    uint64_t previous_line_count = lines->statistics.lines_emitted++;
    if (previous_line_count > STREAM_LOG_LINE_LIMIT) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }

    if (previous_line_count == STREAM_LOG_LINE_LIMIT) {
        const char *file = standard_output ? "stdout.txt" : "stderr.txt";
        return logging_sinks_report_stream_limit(sinks, tag, file);
    }
    char record[STREAM_RECORD_CAPACITY];
    int size = snprintf(record, sizeof(record), "%s %s", tag, lines->line);
    if (size < 0 || (size_t)size >= sizeof(record)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    return logging_sinks_write(sinks, record);
}

RuntimeStatus logging_stream_drain(LoggingStreamLines *lines, LoggingSinks *sinks, LoggingStream stream)
{
    while (lines->length && lines->line[lines->length - 1] == ' ') {
        --lines->length;
    }
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (lines->length) {
        lines->line[lines->length] = '\0';
        status = write_stream_line(lines, sinks, stream);
    }
    lines->length = 0;
    lines->cursor = 0;
    return status;
}

static RuntimeStatus feed_byte(LoggingStreamLines *lines, LoggingSinks *sinks, LoggingStream stream,
                               unsigned char byte)
{
    if (byte == '\r' || byte == '\n') {
        return logging_stream_drain(lines, sinks, stream);
    }
    if (byte == '\b') {
        if (lines->cursor) {
            --lines->cursor;
        }
        return RUNTIME_STATUS_OK;
    }
    if ((byte < FIRST_PRINTABLE_BYTE && byte != '\t') || byte == DELETE_BYTE) {
        return RUNTIME_STATUS_OK;
    }
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (lines->cursor == sizeof(lines->line) - 1) {
        status = logging_stream_drain(lines, sinks, stream);
    }
    lines->line[lines->cursor++] = (char)byte;
    if (lines->cursor > lines->length) {
        lines->length = lines->cursor;
    }
    return status;
}

RuntimeStatus logging_stream_feed(LoggingStreamLines *lines, LoggingSinks *sinks, LoggingStream stream,
                                  const unsigned char *bytes, size_t size)
{
    lines->statistics.bytes_received += size;
    lines->idle_ticks = 0;
    RuntimeStatus status = RUNTIME_STATUS_OK;
    for (size_t index = 0; index < size; ++index) {
        RuntimeStatus byte_status = feed_byte(lines, sinks, stream, bytes[index]);
        if (byte_status != RUNTIME_STATUS_OK) {
            status = logging_merge_status(status, byte_status);
        }
    }
    return status;
}

RuntimeStatus logging_stream_tick(LoggingStreamLines *lines, LoggingSinks *sinks, LoggingStream stream)
{
    if (lines->length && ++lines->idle_ticks >= STREAM_IDLE_TICKS) {
        return logging_stream_drain(lines, sinks, stream);
    }
    return RUNTIME_STATUS_OK;
}
