#ifndef CARAFE_LOG_STREAM_LINES_H
#define CARAFE_LOG_STREAM_LINES_H

#include "log_sinks.h"

enum {
    STREAM_LINE_CAPACITY = 512,
    STREAM_COUNT = 2,
    STREAM_IDLE_TICKS = 5,
    STREAM_LOG_LINE_LIMIT = 2000
};

typedef struct LoggingStreamLines {
    char line[STREAM_LINE_CAPACITY];
    size_t length;
    size_t cursor;
    unsigned int idle_ticks;
    LoggingStreamStatistics statistics;
} LoggingStreamLines;

RuntimeStatus logging_stream_feed(LoggingStreamLines *lines, LoggingSinks *sinks, LoggingStream stream,
                                  const unsigned char *bytes, size_t size);
RuntimeStatus logging_stream_tick(LoggingStreamLines *lines, LoggingSinks *sinks, LoggingStream stream);
RuntimeStatus logging_stream_drain(LoggingStreamLines *lines, LoggingSinks *sinks, LoggingStream stream);

#endif
