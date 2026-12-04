#include "status.h"

const char *runtime_status_to_string(RuntimeStatus status)
{
    switch (status) {
    case RUNTIME_STATUS_OK: return "ok";
    case RUNTIME_STATUS_INVALID_ARGUMENT: return "invalid argument";
    case RUNTIME_STATUS_OUT_OF_MEMORY: return "out of memory";
    case RUNTIME_STATUS_NOT_FOUND: return "not found";
    case RUNTIME_STATUS_ALREADY_EXISTS: return "already exists";
    case RUNTIME_STATUS_CYCLE_DETECTED: return "cycle detected";
    case RUNTIME_STATUS_MISSING_DEPENDENCY: return "missing dependency";
    case RUNTIME_STATUS_NOT_SUPPORTED: return "not supported";
    case RUNTIME_STATUS_BUSY: return "busy";
    case RUNTIME_STATUS_IO_ERROR: return "I/O error";
    case RUNTIME_STATUS_PERMISSION_DENIED: return "permission denied";
    case RUNTIME_STATUS_LIMIT_REACHED: return "limit reached";
    case RUNTIME_STATUS_INTERNAL_ERROR: return "internal error";
    }

    return "unknown status";
}
