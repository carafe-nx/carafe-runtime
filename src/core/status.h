#ifndef CARAFE_CORE_STATUS_H
#define CARAFE_CORE_STATUS_H

#ifdef __cplusplus
extern "C" {
#endif

typedef enum RuntimeStatus {
    RUNTIME_STATUS_OK = 0,
    RUNTIME_STATUS_INVALID_ARGUMENT = 1,
    RUNTIME_STATUS_OUT_OF_MEMORY = 2,
    RUNTIME_STATUS_NOT_FOUND = 3,
    RUNTIME_STATUS_ALREADY_EXISTS = 4,
    RUNTIME_STATUS_CYCLE_DETECTED = 5,
    RUNTIME_STATUS_MISSING_DEPENDENCY = 6,
    RUNTIME_STATUS_NOT_SUPPORTED = 7,
    RUNTIME_STATUS_BUSY = 8,
    RUNTIME_STATUS_IO_ERROR = 9,
    RUNTIME_STATUS_PERMISSION_DENIED = 10,
    RUNTIME_STATUS_LIMIT_REACHED = 11,
    RUNTIME_STATUS_INTERNAL_ERROR = 12
} RuntimeStatus;

/* Returns a read-only description with static lifetime. */
const char *runtime_status_to_string(RuntimeStatus status);

#ifdef __cplusplus
}
#endif

#endif
