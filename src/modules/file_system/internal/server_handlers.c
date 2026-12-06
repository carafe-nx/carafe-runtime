#include <errno.h>
#include <string.h>

#include "file_system_internal.h"

FileSystemStatus file_system_status_from_errno(int error)
{
    switch (error) {
    case EACCES:
    case EPERM:
    case EROFS:
        return FILE_SYSTEM_ACCESS_DENIED;
    case ENOENT:
        return FILE_SYSTEM_NAME_NOT_FOUND;
    case EEXIST:
        return FILE_SYSTEM_NAME_COLLISION;
    case ENOTDIR:
        return FILE_SYSTEM_NOT_A_DIRECTORY;
    case EISDIR:
        return FILE_SYSTEM_FILE_IS_A_DIRECTORY;
    case ENOTEMPTY:
        return FILE_SYSTEM_DIRECTORY_NOT_EMPTY;
    case ENOSPC:
        return FILE_SYSTEM_DISK_FULL;
    case EFBIG:
        return FILE_SYSTEM_FILE_TOO_LARGE;
    case ENOMEM:
        return FILE_SYSTEM_NO_MEMORY;
    case EBADF:
        return FILE_SYSTEM_INVALID_HANDLE;
    case EINVAL:
    case EOVERFLOW:
        return FILE_SYSTEM_INVALID_PARAMETER;
    case EXDEV:
        return FILE_SYSTEM_NOT_SAME_DEVICE;
    case ENAMETOOLONG:
        return FILE_SYSTEM_NAME_TOO_LONG;
    case ENOSYS:
    case ENOTSUP:
        return FILE_SYSTEM_NOT_SUPPORTED;
    default:
        return FILE_SYSTEM_IO_DEVICE_ERROR;
    }
}

RuntimeStatus file_system_status_to_runtime(FileSystemStatus status)
{
    switch (status) {
    case FILE_SYSTEM_SUCCESS:
        return RUNTIME_STATUS_OK;
    case FILE_SYSTEM_NO_MEMORY:
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    case FILE_SYSTEM_INVALID_HANDLE:
    case FILE_SYSTEM_PATH_NOT_FOUND:
    case FILE_SYSTEM_NAME_NOT_FOUND:
        return RUNTIME_STATUS_NOT_FOUND;
    case FILE_SYSTEM_INVALID_PARAMETER:
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    case FILE_SYSTEM_ACCESS_DENIED:
        return RUNTIME_STATUS_PERMISSION_DENIED;
    case FILE_SYSTEM_SHARING_VIOLATION:
    case FILE_SYSTEM_FILE_LOCK_CONFLICT:
        return RUNTIME_STATUS_BUSY;
    case FILE_SYSTEM_NOT_SUPPORTED:
        return RUNTIME_STATUS_NOT_SUPPORTED;
    default:
        return RUNTIME_STATUS_IO_ERROR;
    }
}

FileSystemStatus file_system_execute(RuntimeContext *runtime, GuestProcess *process, FileSystemOperation operation,
                                     const FileSystemRequest *request, FileSystemReply *reply)
{
    if (!request || !reply)
        return FILE_SYSTEM_INVALID_PARAMETER;
    *reply = (FileSystemReply){0};
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        reply->io.status = FILE_SYSTEM_INVALID_PARAMETER;
    else {
        if (operation < FILE_SYSTEM_OP_OPEN || operation > FILE_SYSTEM_OP_CONTROL)
            reply->io.status = FILE_SYSTEM_INVALID_PARAMETER;
        else
            reply->io.status = file_system_dispatch(state, process, operation, request, reply);
        file_system_unlock_state();
    }
    if (reply->io.status != FILE_SYSTEM_PENDING && request->immediate_result)
        *request->immediate_result = reply->io;
    return reply->io.status;
}

static RuntimeStatus dispatch_request(RuntimeContext *runtime, GuestProcess *process, const ServerRequest *request,
                                       ServerReply *reply)
{
    if (!request->data || request->size != sizeof(FileSystemRequest) ||
        !reply || !reply->data || reply->capacity < sizeof(FileSystemReply))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    FileSystemRequest input;
    FileSystemReply result;
    memcpy(&input, request->data, sizeof(input));
    file_system_execute(runtime, process, (FileSystemOperation)request->opcode, &input, &result);
    memcpy(reply->data, &result, sizeof(result));
    reply->size = sizeof(result);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus file_system_register_handlers(ServerBus *bus)
{
    for (uint32_t opcode = FILE_SYSTEM_OP_OPEN; opcode <= FILE_SYSTEM_OP_CONTROL; ++opcode) {
        RuntimeStatus status = server_bus_register_handler(bus, opcode, dispatch_request);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    return RUNTIME_STATUS_OK;
}
