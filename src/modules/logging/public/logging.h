#ifndef CARAFE_MODULE_LOGGING_H
#define CARAFE_MODULE_LOGGING_H

#include <stddef.h>
#include <stdint.h>

#include "module.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { LOGGING_DEFAULT_BUDGET_BYTES = 512 * 1024 * 1024 };

typedef enum LoggingStream {
    LOGGING_STANDARD_OUTPUT = 1,
    LOGGING_STANDARD_ERROR = 2
} LoggingStream;

typedef struct LoggingStreamStatistics {
    uint64_t bytes_received;
    uint64_t lines_emitted;
} LoggingStreamStatistics;

typedef enum LoggingDiagnosticKind {
    LOGGING_DIAGNOSTIC_SERVER_STALLS,
    LOGGING_DIAGNOSTIC_GUEST_STALLS,
    LOGGING_DIAGNOSTIC_WAITS,
    LOGGING_DIAGNOSTIC_FEX,
    LOGGING_DIAGNOSTIC_BENCHMARK,
    LOGGING_DIAGNOSTIC_KIND_COUNT
} LoggingDiagnosticKind;

/* A snapshot emits zero or more NUL-terminated lines, borrowed only during emit.
 * The provider owns its measurements and propagates emit failures.
 */
typedef RuntimeStatus (*LoggingDiagnosticEmit)(void *user_data, const char *line);
typedef RuntimeStatus (*LoggingDiagnosticProvider)(void *user_data, LoggingDiagnosticEmit emit,
                                                   void *emit_data);

/* Supports one active runtime. Logging owns its files until runtime shutdown. */
extern const RuntimeModule logging_module;

/* Starts a fresh live log for this runtime. Copies path. Zero uses the default budget.
 * Smaller budgets keep the same priority reserves. Each live file gets half the combined cap.
 * Returns ALREADY_EXISTS if open, INVALID_ARGUMENT for invalid inputs,
 * OUT_OF_MEMORY if the path cannot be copied, or IO_ERROR if opening fails.
 */
RuntimeStatus logging_open(RuntimeContext *context, const char *path, uint64_t budget_bytes);

/* Replaces the optional mirror, truncating its previous contents and copying the live log
 * within the mirror's budget. Path must name a different file and is borrowed for this call.
 * Returns NOT_FOUND without a live log, INVALID_ARGUMENT for a reserved name,
 * LIMIT_REACHED if the startup copy is cut short, or IO_ERROR on file failure.
 */
RuntimeStatus logging_open_mirror(RuntimeContext *context, const char *path);

/* Writes a borrowed text record with a newline. Long text is clipped at 1022 bytes.
 * Urgent and first terminal records use reserved space. LIMIT_REACHED signals clipping
 * or a rejected record. BUSY signals a dropped record under log-lock contention.
 * Returns NOT_FOUND without a live log or IO_ERROR on write or urgent flush failure.
 */
RuntimeStatus logging_write(RuntimeContext *context, const char *line);

/* Writes a borrowed record, flushes both sinks, and reopens the live log in append mode.
 * The budget stays in effect. Returns NOT_FOUND without a live log or IO_ERROR on file failure.
 */
RuntimeStatus logging_publish(RuntimeContext *context, const char *line);

/* Consumes bytes for a named standard stream. CR/LF delimit lines, backspace moves
 * the cursor left, and lines split after 511 bytes. Each stream has a 2000-line log cap.
 * Raw stdout.txt and stderr.txt beside the live log are owned by the caller.
 * Returns the same statuses as logging_write, or INVALID_ARGUMENT for invalid inputs.
 */
RuntimeStatus logging_feed_stream(RuntimeContext *context, LoggingStream stream,
                                  const void *bytes, size_t size);

/* Copies a stream's counts, including lines suppressed from the live log.
 * Returns INVALID_ARGUMENT for invalid inputs or NOT_FOUND without an active runtime.
 */
RuntimeStatus logging_stream_statistics(RuntimeContext *context, LoggingStream stream,
                                        LoggingStreamStatistics *out_statistics);

/* Call every 200 ms to flush buffered writes and emit partial lines after five idle ticks.
 * logging_flush also drains both partial lines without waiting. Both attempt both sinks.
 * Return LIMIT_REACHED for dropped partial lines or IO_ERROR for write/flush failures.
 */
RuntimeStatus logging_tick(RuntimeContext *context);
RuntimeStatus logging_flush(RuntimeContext *context);

/* Drains both streams and closes both sinks under the logging lock. Writes stop
 * until resumed. Resume reopens the existing files in append mode with the same budgets.
 * Returns IO_ERROR for a sink failure and NOT_FOUND for an inactive runtime.
 */
RuntimeStatus logging_suspend(RuntimeContext *context);
RuntimeStatus logging_resume(RuntimeContext *context);

/* Registers one provider per kind and borrows user_data until unregister or shutdown.
 * Serialize registration and removal with collection. An occupied kind returns ALREADY_EXISTS.
 * Removing or collecting a missing kind returns NOT_FOUND.
 */
RuntimeStatus logging_register_provider(RuntimeContext *context, LoggingDiagnosticKind kind,
                                        LoggingDiagnosticProvider provider, void *user_data);
RuntimeStatus logging_unregister_provider(RuntimeContext *context, LoggingDiagnosticKind kind);

/* Calls the provider synchronously without holding the logging lock. A NULL emit writes to
 * the live log. Returns the provider status. The provider may log but must not end the runtime.
 */
RuntimeStatus logging_collect_snapshot(RuntimeContext *context, LoggingDiagnosticKind kind,
                                       LoggingDiagnosticEmit emit, void *emit_data);

#ifdef __cplusplus
}
#endif

#endif
