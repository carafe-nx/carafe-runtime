#ifndef CARAFE_LOG_SINKS_H
#define CARAFE_LOG_SINKS_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>

#include "logging.h"

typedef struct LoggingSink {
    FILE *file;
    uint64_t bytes_written;
    unsigned int terminal_records;
    bool budget_noted;
} LoggingSink;

typedef struct LoggingSinks {
    LoggingSink runtime;
    LoggingSink mirror;
    char *runtime_path;
    char *mirror_path;
    uint64_t sink_budget;
    atomic_bool pending_flush;
} LoggingSinks;

RuntimeStatus logging_sinks_open(LoggingSinks *sinks, const char *path, uint64_t budget_bytes);
RuntimeStatus logging_sinks_open_mirror(LoggingSinks *sinks, const char *path);
RuntimeStatus logging_sinks_write(LoggingSinks *sinks, const char *line);
RuntimeStatus logging_sinks_report_dropped(LoggingSinks *sinks, unsigned int dropped_lines);
RuntimeStatus logging_sinks_report_stream_limit(LoggingSinks *sinks, const char *tag, const char *file);
RuntimeStatus logging_sinks_flush(LoggingSinks *sinks);
RuntimeStatus logging_sinks_publish(LoggingSinks *sinks);
RuntimeStatus logging_sinks_suspend(LoggingSinks *sinks);
RuntimeStatus logging_sinks_resume(LoggingSinks *sinks);
RuntimeStatus logging_sinks_close(LoggingSinks *sinks);
RuntimeStatus logging_merge_status(RuntimeStatus first, RuntimeStatus second);
void logging_set_flush_interval_for_test(uint32_t milliseconds);
uint64_t logging_periodic_flush_count_for_test(void);

#endif
