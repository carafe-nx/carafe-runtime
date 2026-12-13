#include <stdlib.h>
#include <string.h>

#include "file_system_internal.h"
#include "logging.h"

static pthread_mutex_t state_mutex = PTHREAD_MUTEX_INITIALIZER;
static FileSystemState *states;

FileSystemState *file_system_lock_state(RuntimeContext *runtime)
{
    if (!runtime || pthread_mutex_lock(&state_mutex))
        return NULL;
    for (FileSystemState *state = states; state; state = state->next) {
        if (state->runtime == runtime)
            return state;
    }
    file_system_unlock_state();
    return NULL;
}

void file_system_unlock_state(void)
{
    if (pthread_mutex_unlock(&state_mutex))
        abort();
}

#ifdef __SWITCH__
FileSystemState *file_system_title_states_locked(void)
{
    return states;
}

RuntimeStatus file_system_run_title_save_action(FileSystemSaveCommit action, void *context)
{
    if (pthread_mutex_lock(&state_mutex))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    RuntimeStatus status = file_system_run_title_save_action_locked(states, action, context, true);
    file_system_unlock_state();
    return status;
}
#endif

static char *copy_root(const char *path)
{
    size_t length = strlen(path);
    while (length > 1 && path[length - 1] == '/' && path[length - 2] != ':')
        --length;
    return strndup(path, length);
}

FileSystemStatus file_system_set_roots(RuntimeContext *runtime, const char *drive_c, const char *drive_z)
{
    if (!file_system_path_absolute(drive_c) || !file_system_path_absolute(drive_z) ||
        strlen(drive_c) >= FILE_SYSTEM_PATH_CAPACITY || strlen(drive_z) >= FILE_SYSTEM_PATH_CAPACITY)
        return FILE_SYSTEM_INVALID_PARAMETER;
    struct stat info;
    if (stat(drive_c, &info) || !S_ISDIR(info.st_mode) || stat(drive_z, &info) || !S_ISDIR(info.st_mode))
        return FILE_SYSTEM_PATH_NOT_FOUND;
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        return FILE_SYSTEM_INVALID_PARAMETER;
    FileSystemStatus status = FILE_SYSTEM_SUCCESS;
    if (state->files || state->sections) {
        status = FILE_SYSTEM_SHARING_VIOLATION;
    } else {
        char *new_c = copy_root(drive_c);
        char *new_z = copy_root(drive_z);
        if (!new_c || !new_z) {
            free(new_c);
            free(new_z);
            status = FILE_SYSTEM_NO_MEMORY;
        } else {
            free(state->drive_c);
            free(state->drive_z);
            state->drive_c = new_c;
            state->drive_z = new_z;
        memset(state->drive_c_read_layers, 0, sizeof(state->drive_c_read_layers));
#ifdef __SWITCH__
        if (!strcmp(new_c, FILE_SYSTEM_SWITCH_DRIVE_C)) {
            state->drive_c_read_layers[0] = FILE_SYSTEM_SWITCH_SD_DRIVE_C;
            state->drive_c_read_layers[1] = FILE_SYSTEM_SWITCH_ROMFS_DRIVE_C;
        }
#endif
            file_system_release_game_pak_locked(state);
            file_system_invalidate_stats(state);
        }
    }
    file_system_unlock_state();
    return status;
}

FileSystemStatus file_system_register_overlay(RuntimeContext *runtime, const FileSystemOverlayProvider *provider,
                                              void *context)
{
    if (!provider || !provider->resolve)
        return FILE_SYSTEM_INVALID_PARAMETER;
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        return FILE_SYSTEM_INVALID_PARAMETER;
    FileSystemStatus status = FILE_SYSTEM_SUCCESS;
    if (state->overlay.resolve)
        status = FILE_SYSTEM_NAME_COLLISION;
    else if (state->files || state->sections)
        status = FILE_SYSTEM_SHARING_VIOLATION;
    else {
        state->overlay = *provider;
        state->overlay_context = context;
        file_system_invalidate_stats(state);
    }
    file_system_unlock_state();
    return status;
}

FileSystemStatus file_system_unregister_overlay(RuntimeContext *runtime, void *context)
{
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        return FILE_SYSTEM_INVALID_PARAMETER;
    FileSystemStatus status = FILE_SYSTEM_NAME_NOT_FOUND;
    if (state->overlay.resolve && state->overlay_context == context) {
        state->overlay = (FileSystemOverlayProvider){0};
        state->overlay_context = NULL;
        file_system_invalidate_stats(state);
        status = FILE_SYSTEM_SUCCESS;
    }
    file_system_unlock_state();
    return status;
}

static void report_cleanup(RuntimeContext *runtime, FileSystemStatus status)
{
    if (status != FILE_SYSTEM_SUCCESS)
        (void)logging_write(runtime, "file_system: failed to flush or close a file");
}

void file_system_process_exited(RuntimeContext *runtime, GuestProcess *process)
{
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        return;
    for (FileSystemOpenFile **slot = &state->files; *slot;) {
        if ((*slot)->process == process)
            report_cleanup(runtime, file_system_close_file(state, slot, true));
        else
            slot = &(*slot)->next;
    }
    file_system_unlock_state();
}

void file_system_stop(RuntimeContext *runtime)
{
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        return;
#ifdef __SWITCH__
    file_system_unlock_state();
    file_system_stop_save_worker(&state->save_worker);
    state = file_system_lock_state(runtime);
    if (!state)
        return;
#endif
    FileSystemState **slot = &states;
    while (*slot != state)
        slot = &(*slot)->next;
    while (state->files)
        report_cleanup(runtime, file_system_close_file(state, &state->files, true));
    report_cleanup(runtime, file_system_commit_mutations(state));
    *slot = state->next;
    file_system_destroy_routes(state);
    file_system_release_game_pak_locked(state);
    file_system_destroy_cache(state);
    free(state->drive_c);
    free(state->drive_z);
    free(state);
    file_system_unlock_state();
#ifdef __SWITCH__
    if (file_system_unmount_title_save() != RUNTIME_STATUS_OK)
        report_cleanup(runtime, FILE_SYSTEM_IO_DEVICE_ERROR);
#endif
}

RuntimeStatus file_system_start(RuntimeContext *runtime)
{
#ifdef __SWITCH__
    static const char default_c[] = FILE_SYSTEM_SWITCH_DRIVE_C;
    static const char default_z[] = "sdmc:/";
#else
    static const char default_c[] = "/drive_c";
    static const char default_z[] = "/";
#endif
    FileSystemState *state = calloc(1, sizeof(*state));
    if (!state)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    state->drive_c = copy_root(default_c);
    state->drive_z = copy_root(default_z);
#ifdef __SWITCH__
    state->resource_root = FILE_SYSTEM_SWITCH_RESOURCE_ROOT;
    state->drive_c_read_layers[0] = FILE_SYSTEM_SWITCH_SD_DRIVE_C;
    state->drive_c_read_layers[1] = FILE_SYSTEM_SWITCH_ROMFS_DRIVE_C;
#endif
    if (!state->drive_c || !state->drive_z || pthread_mutex_lock(&state_mutex)) {
        RuntimeStatus status = state->drive_c && state->drive_z
            ? RUNTIME_STATUS_INTERNAL_ERROR : RUNTIME_STATUS_OUT_OF_MEMORY;
        free(state->drive_c);
        free(state->drive_z);
        free(state);
        return status;
    }
    state->runtime = runtime;
    state->next = states;
    states = state;
    file_system_unlock_state();
    RuntimeStatus status = file_system_status_to_runtime(file_system_register_builtin_devices(runtime));
    if (status == RUNTIME_STATUS_OK)
        status = file_system_register_backing(runtime);
#ifdef __SWITCH__
    if (status == RUNTIME_STATUS_OK)
        status = file_system_start_save_worker(&state->save_worker, runtime);
#endif
    if (status != RUNTIME_STATUS_OK)
        file_system_stop(runtime);
    return status;
}

static int initialize(RuntimeContext *runtime)
{
    return file_system_start(runtime);
}

static int register_handlers(ServerBus *bus, HotPath *hot_path)
{
    (void)hot_path;
    return file_system_register_handlers(bus);
}

static const char *const dependencies[] = {"processes", "async_io", "logging", NULL};

const RuntimeModule carafe_module_file_system = {
    .name = "file_system",
    .dependencies = dependencies,
    .initialize = initialize,
    .register_handlers = register_handlers,
    .on_process_exited = file_system_process_exited,
    .shutdown = file_system_stop
};

CARAFE_REGISTER_MODULE(carafe_module_file_system);
