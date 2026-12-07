#include "file_system_internal.h"

#ifdef __SWITCH__
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <switch.h>

static pthread_mutex_t save_mount_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t staging_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool owns_save_mount;

static Result create_title_save(uint64_t program_id)
{
    enum {
        DEVICE_SAVE_SIZE = 512 * 1024 * 1024,
        DEVICE_SAVE_JOURNAL_SIZE = 128 * 1024 * 1024,
        DEVICE_SAVE_AVAILABLE_SIZE = 0x4000
    };
    const FsSaveDataAttribute attribute = {.application_id = program_id, .save_data_type = FsSaveDataType_Device};
    const FsSaveDataCreationInfo creation = {
        .save_data_size = DEVICE_SAVE_SIZE,
        .journal_size = DEVICE_SAVE_JOURNAL_SIZE,
        .available_size = DEVICE_SAVE_AVAILABLE_SIZE,
        .owner_id = program_id,
        .save_data_space_id = FsSaveDataSpaceId_User
    };
    const FsSaveDataMetaInfo metadata = {0};
    return fsCreateSaveDataFileSystem(&attribute, &creation, &metadata);
}

static RuntimeStatus mount_save(bool create_if_missing)
{
    if (fsdevGetDeviceFileSystem("save"))
        return file_system_load_times();
    uint64_t program_id;
    if (R_FAILED(svcGetInfo(&program_id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0)))
        return RUNTIME_STATUS_NOT_SUPPORTED;
    Result result = fsdevMountDeviceSaveData("save", program_id);
    if (R_FAILED(result)) {
        if (!create_if_missing)
            return RUNTIME_STATUS_NOT_FOUND;
        if (R_FAILED(create_title_save(program_id)) ||
            R_FAILED(fsdevMountDeviceSaveData("save", program_id)))
            return RUNTIME_STATUS_IO_ERROR;
    }
    owns_save_mount = true;
    return file_system_load_times();
}

RuntimeStatus file_system_mount_title_save(bool create_if_missing)
{
    if (pthread_mutex_lock(&save_mount_mutex))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    RuntimeStatus status = mount_save(create_if_missing);
    if (pthread_mutex_unlock(&save_mount_mutex))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    return status;
}

static RuntimeStatus unmount_title_save(void)
{
    if (pthread_mutex_lock(&save_mount_mutex))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (owns_save_mount) {
        if (fsdevUnmountDevice("save") == 0)
            owns_save_mount = false;
        else
            status = RUNTIME_STATUS_IO_ERROR;
    }
    if (status == RUNTIME_STATUS_OK)
        file_system_release_times();
    if (pthread_mutex_unlock(&save_mount_mutex))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    return status;
}

RuntimeStatus file_system_unmount_title_save(void)
{
    if (pthread_mutex_lock(&staging_mutex))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    RuntimeStatus status = unmount_title_save();
    return pthread_mutex_unlock(&staging_mutex) ? RUNTIME_STATUS_INTERNAL_ERROR : status;
}

static RuntimeStatus commit_mounted_save(void *context)
{
    (void)context;
    return R_SUCCEEDED(fsdevCommitDevice("save")) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
}

RuntimeStatus file_system_commit_save_device(void *context)
{
    if (pthread_mutex_lock(&save_mount_mutex))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    RuntimeStatus status = file_system_commit_times(commit_mounted_save, context);
    if (pthread_mutex_unlock(&save_mount_mutex))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    return status;
}

RuntimeStatus file_system_commit_title_save(void)
{
    return file_system_run_title_save_action(file_system_commit_save_device, NULL);
}

static bool canonical_save_file(const char *path)
{
    static const char prefix[] = "save:/";
    if (!path || strncmp(path, prefix, sizeof(prefix) - 1))
        return false;
    for (const char *component = path + sizeof(prefix) - 1;;) {
        size_t length = strcspn(component, "/\\:");
        if (!length || (length == 1 && component[0] == '.') ||
            (length == 2 && component[0] == '.' && component[1] == '.'))
            return false;
        if (!component[length])
            return true;
        if (component[length] != '/')
            return false;
        component += length + 1;
    }
}

static bool write_snapshot(const char *candidate, const void *data, size_t size)
{
    FILE *file = fopen(candidate, "wb");
    if (!file)
        return false;
    bool written = !size || fwrite(data, 1, size, file) == size;
    return fclose(file) == 0 && written;
}

static bool publish_snapshot(const char *candidate, const char *path, const char *previous)
{
    if (rename(candidate, path) == 0)
        return true;
    struct stat destination;
    if (stat(path, &destination) != 0 || !S_ISREG(destination.st_mode))
        return false;
    if ((remove(previous) && errno != ENOENT) || rename(path, previous))
        return false;
    if (rename(candidate, path)) {
        if (rename(previous, path))
            (void)fputs("file_system: could not restore previous save snapshot\n", stderr);
        return false;
    }
    return remove(previous) == 0;
}

typedef struct TitleSaveSnapshot {
    const char *path;
    const void *data;
    size_t size;
} TitleSaveSnapshot;

static RuntimeStatus write_title_save_snapshot(const TitleSaveSnapshot *snapshot, bool commit)
{
    const char *path = snapshot->path;
    char candidate[FILE_SYSTEM_PATH_CAPACITY + sizeof(".carafe-new")];
    char previous[FILE_SYSTEM_PATH_CAPACITY + sizeof(".carafe-old")];
    snprintf(candidate, sizeof(candidate), "%s.carafe-new", path);
    snprintf(previous, sizeof(previous), "%s.carafe-old", path);
    if (pthread_mutex_lock(&save_mount_mutex))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    RuntimeStatus status = mount_save(true);
    if (status == RUNTIME_STATUS_OK) {
        if (!write_snapshot(candidate, snapshot->data, snapshot->size) || !publish_snapshot(candidate, path, previous)) {
            (void)remove(candidate);
            status = RUNTIME_STATUS_IO_ERROR;
        } else if (commit)
            status = file_system_commit_times(commit_mounted_save, NULL);
    }
    if (pthread_mutex_unlock(&save_mount_mutex))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    return status;
}

static RuntimeStatus replace_title_save_snapshot(void *context)
{
    return write_title_save_snapshot(context, true);
}

static RuntimeStatus stage_snapshot(RuntimeContext *runtime, const TitleSaveSnapshot *snapshot)
{
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    state->staging_title_save = true;
    file_system_unlock_state();
    RuntimeStatus status = write_title_save_snapshot(snapshot, false);
    state = file_system_lock_state(runtime);
    if (!state)
        return status == RUNTIME_STATUS_OK ? file_system_commit_title_save() : status;
    state->staging_title_save = false;
    if (status == RUNTIME_STATUS_OK) {
        file_system_invalidate_path_stats(state, snapshot->path);
        file_system_note_save_write(state, snapshot->path, snapshot->size);
    }
    file_system_unlock_state();
    return status;
}

RuntimeStatus file_system_stage_title_save(RuntimeContext *runtime, const char *path, const void *data, size_t size)
{
    if (!canonical_save_file(path) || (!data && size))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (strlen(path) >= FILE_SYSTEM_PATH_CAPACITY)
        return RUNTIME_STATUS_LIMIT_REACHED;
    if (pthread_mutex_lock(&staging_mutex))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    TitleSaveSnapshot snapshot = {path, data, size};
    RuntimeStatus status = stage_snapshot(runtime, &snapshot);
    return pthread_mutex_unlock(&staging_mutex) ? RUNTIME_STATUS_INTERNAL_ERROR : status;
}

RuntimeStatus file_system_replace_title_save(const char *path, const void *data, size_t size)
{
    if (!canonical_save_file(path) || (!data && size))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (strlen(path) >= FILE_SYSTEM_PATH_CAPACITY)
        return RUNTIME_STATUS_LIMIT_REACHED;
    TitleSaveSnapshot snapshot = {path, data, size};
    return file_system_run_title_save_action(replace_title_save_snapshot, &snapshot);
}
#endif
