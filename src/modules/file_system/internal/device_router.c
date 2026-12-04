#include <stdlib.h>
#include <string.h>

#include "file_system_internal.h"

static bool device_separator(char character)
{
    return !character || character == '\\' || character == '/';
}

FileSystemDeviceRoute *file_system_route(FileSystemState *state, const char *path, const char **out_suffix)
{
    const char *name = file_system_nt_namespace(path);
    FileSystemDeviceRoute *best = NULL;
    for (FileSystemDeviceRoute *route = state->routes; route; route = route->next) {
        const char *suffix;
        if ((!best || route->length > best->length) &&
            file_system_utf8_prefix(name, route->prefix, &suffix) && device_separator(*suffix)) {
            best = route;
            *out_suffix = suffix;
        }
    }
    return best;
}

FileSystemStatus file_system_register_device(RuntimeContext *runtime, const char *prefix,
                                             const FileSystemDeviceOps *operations, void *context)
{
    if (!prefix || !operations || !operations->open || !operations->dispatch || !operations->close)
        return FILE_SYSTEM_INVALID_PARAMETER;
    const char *name = file_system_nt_namespace(prefix);
    const char *device_name;
    bool device_namespace = file_system_utf8_prefix(name, "\\Device\\", &device_name) && *device_name;
    bool dos_namespace = name != prefix && *name && !strchr(name, ':');
    size_t length = strlen(name);
    if ((!device_namespace && !dos_namespace) || !length || device_separator(name[length - 1]) ||
        !file_system_valid_utf8(name))
        return FILE_SYSTEM_NAME_INVALID;

    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        return FILE_SYSTEM_INVALID_PARAMETER;
    FileSystemStatus status = FILE_SYSTEM_SUCCESS;
    for (FileSystemDeviceRoute *route = state->routes; route; route = route->next) {
        if (file_system_utf8_equal(name, route->prefix)) {
            status = FILE_SYSTEM_NAME_COLLISION;
            break;
        }
    }
    if (status == FILE_SYSTEM_SUCCESS) {
        char *copy = strdup(name);
        FileSystemDeviceRoute *route = malloc(sizeof(*route));
        if (copy && route) {
            *route = (FileSystemDeviceRoute){
                .next = state->routes, .prefix = copy, .length = length,
                .operations = *operations, .context = context
            };
            state->routes = route;
        } else {
            free(copy);
            free(route);
            status = FILE_SYSTEM_NO_MEMORY;
        }
    }
    file_system_unlock_state();
    return status;
}

FileSystemStatus file_system_unregister_device(RuntimeContext *runtime, const char *prefix)
{
    if (!prefix)
        return FILE_SYSTEM_INVALID_PARAMETER;
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        return FILE_SYSTEM_INVALID_PARAMETER;
    const char *name = file_system_nt_namespace(prefix);
    FileSystemDeviceRoute **route_slot = &state->routes;
    while (*route_slot && !file_system_utf8_equal(name, (*route_slot)->prefix))
        route_slot = &(*route_slot)->next;
    FileSystemStatus status = FILE_SYSTEM_NAME_NOT_FOUND;
    if (*route_slot) {
        FileSystemDeviceRoute *route = *route_slot;
        status = FILE_SYSTEM_SUCCESS;
        for (FileSystemOpenFile **slot = &state->files; *slot;) {
            if ((*slot)->route == route) {
                FileSystemStatus close_status = file_system_close_file(state, slot, true);
                if (close_status != FILE_SYSTEM_SUCCESS)
                    status = close_status;
            } else {
                slot = &(*slot)->next;
            }
        }
        *route_slot = route->next;
        free(route->prefix);
        free(route);
    }
    file_system_unlock_state();
    return status;
}

void file_system_destroy_routes(FileSystemState *state)
{
    while (state->routes) {
        FileSystemDeviceRoute *route = state->routes;
        state->routes = route->next;
        free(route->prefix);
        free(route);
    }
}

static FileSystemStatus open_null(void *context, GuestProcess *process, const char *suffix,
                                   const FileSystemOpenRequest *request, void **out_device, uint64_t *out_action)
{
    (void)context;
    (void)process;
    if (*suffix)
        return FILE_SYSTEM_PATH_NOT_FOUND;
    if (request->options & (FILE_SYSTEM_OPEN_DIRECTORY | FILE_SYSTEM_OPEN_DELETE_ON_CLOSE))
        return FILE_SYSTEM_INVALID_PARAMETER;
    if (request->disposition == FILE_SYSTEM_CREATE_NEW)
        return FILE_SYSTEM_NAME_COLLISION;
    uint32_t *access = malloc(sizeof(*access));
    if (!access)
        return FILE_SYSTEM_NO_MEMORY;
    *access = file_system_map_access(request->access);
    *out_device = access;
    *out_action = FILE_SYSTEM_OPENED;
    return FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus dispatch_null(void *context, void *device, FileSystemOperation operation,
                                       const FileSystemRequest *request, FileSystemReply *reply)
{
    (void)context;
    uint32_t access = *(const uint32_t *)device;
    switch (operation) {
    case FILE_SYSTEM_OP_READ:
        if (!(access & FILE_SYSTEM_READ_DATA))
            return FILE_SYSTEM_ACCESS_DENIED;
        if (request->arguments.read.size && !request->arguments.read.buffer)
            return FILE_SYSTEM_INVALID_PARAMETER;
        return request->arguments.read.size ? FILE_SYSTEM_END_OF_FILE : FILE_SYSTEM_SUCCESS;
    case FILE_SYSTEM_OP_WRITE:
        if (!(access & (FILE_SYSTEM_WRITE_DATA | FILE_SYSTEM_APPEND_DATA)))
            return FILE_SYSTEM_ACCESS_DENIED;
        if (request->arguments.write.size && !request->arguments.write.buffer)
            return FILE_SYSTEM_INVALID_PARAMETER;
        reply->io.information = request->arguments.write.size;
        return FILE_SYSTEM_SUCCESS;
    case FILE_SYSTEM_OP_FLUSH:
    case FILE_SYSTEM_OP_QUERY:
        return FILE_SYSTEM_SUCCESS;
    default:
        return FILE_SYSTEM_INVALID_DEVICE_REQUEST;
    }
}

static void close_null(void *context, void *device)
{
    (void)context;
    free(device);
}

FileSystemStatus file_system_register_builtin_devices(RuntimeContext *runtime)
{
    static const FileSystemDeviceOps operations = {.open = open_null, .dispatch = dispatch_null, .close = close_null};
    FileSystemStatus status = file_system_register_device(runtime, "\\Device\\Null", &operations, NULL);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    return file_system_register_device(runtime, "\\??\\NUL", &operations, NULL);
}
