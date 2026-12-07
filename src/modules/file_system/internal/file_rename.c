#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "file_operations_internal.h"

typedef struct FileSystemRenameUpdate {
    struct FileSystemRenameUpdate *next;
    char **slot;
    char *replacement;
#ifdef __SWITCH__
    FileSystemOpenFile *save_file;
    bool directory_suspended;
#endif
} FileSystemRenameUpdate;

static bool is_path_under(const char *path, const char *parent, const char **out_suffix)
{
    size_t length = strlen(parent);
    if (strncmp(path, parent, length) || (path[length] && path[length] != '/'))
        return false;
    *out_suffix = path + length;
    return true;
}

static FileSystemStatus plan_path_update(FileSystemRenameUpdate **updates, FileSystemOpenFile *file, char **slot,
                                         const char *old_path, const char *new_path)
{
    const char *suffix;
    if (!*slot || !is_path_under(*slot, old_path, &suffix))
        return FILE_SYSTEM_SUCCESS;
    size_t length = strlen(new_path);
    size_t suffix_length = strlen(suffix);
    if (length + suffix_length >= FILE_SYSTEM_PATH_CAPACITY)
        return FILE_SYSTEM_NAME_TOO_LONG;
    FileSystemRenameUpdate *update = malloc(sizeof(*update));
    if (!update)
        return FILE_SYSTEM_NO_MEMORY;
    update->replacement = malloc(length + suffix_length + 1);
    if (!update->replacement) {
        free(update);
        return FILE_SYSTEM_NO_MEMORY;
    }
    memcpy(update->replacement, new_path, length);
    memcpy(update->replacement + length, suffix, suffix_length + 1);
#ifdef __SWITCH__
    if (!file_system_native_path_fits(update->replacement)) {
        free(update->replacement);
        free(update);
        return FILE_SYSTEM_NAME_TOO_LONG;
    }
    update->save_file = slot == &file->path && !strncmp(*slot, "save:/", sizeof("save:/") - 1) ? file : NULL;
    update->directory_suspended = false;
#else
    (void)file;
#endif
    update->slot = slot;
    update->next = *updates;
    *updates = update;
    return FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus replace_without_native_support(const char *old_path, const char *new_path, bool *moved)
{
    static const char backup_template[] = ".carafe-rename-XXXXXX";
    char backup[FILE_SYSTEM_PATH_CAPACITY];
    const char *separator = strrchr(new_path, '/');
    if (!separator)
        return FILE_SYSTEM_NAME_INVALID;
    size_t parent_length = (size_t)(separator - new_path) + 1;
    if (sizeof(backup_template) > sizeof(backup) - parent_length)
        return FILE_SYSTEM_NAME_TOO_LONG;
    memcpy(backup, new_path, parent_length);
    memcpy(backup + parent_length, backup_template, sizeof(backup_template));
#ifdef __SWITCH__
    if (!file_system_native_path_fits(backup))
        return FILE_SYSTEM_NAME_TOO_LONG;
#endif
    int temporary = mkstemp(backup);
    if (temporary < 0)
        return file_system_status_from_errno(errno);
    int close_error = close(temporary) ? errno : 0;
    if (unlink(backup))
        return file_system_status_from_errno(errno);
    if (close_error)
        return file_system_status_from_errno(close_error);
    if (rename(new_path, backup))
        return file_system_status_from_errno(errno);
    if (rename(old_path, new_path)) {
        int error = errno;
        if (rename(backup, new_path))
            return FILE_SYSTEM_IO_DEVICE_ERROR;
        return file_system_status_from_errno(error);
    }
    *moved = true;
    return unlink(backup) ? file_system_status_from_errno(errno) : FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus rename_host(const char *old_path, const char *new_path, bool replace, bool *moved)
{
#ifdef __SWITCH__
    size_t old_mount = strcspn(old_path, ":/");
    size_t new_mount = strcspn(new_path, ":/");
    const char *old_device = old_mount && old_path[old_mount] == ':' ? old_path : "sdmc";
    const char *new_device = new_mount && new_path[new_mount] == ':' ? new_path : "sdmc";
    if (old_device != old_path)
        old_mount = sizeof("sdmc") - 1;
    if (new_device != new_path)
        new_mount = sizeof("sdmc") - 1;
    if (old_mount != new_mount || strncmp(old_device, new_device, old_mount))
        return FILE_SYSTEM_NOT_SAME_DEVICE;
#endif
    if (!rename(old_path, new_path)) {
        *moved = true;
        return FILE_SYSTEM_SUCCESS;
    }
    if (errno == EEXIST && replace)
        return replace_without_native_support(old_path, new_path, moved);
    return file_system_status_from_errno(errno);
}

static FileSystemStatus rename_checked(FileSystemState *state, const char *old_path, const char *new_path,
                                       bool replace)
{
    FileSystemRenameUpdate *updates = NULL;
    FileSystemStatus status = FILE_SYSTEM_SUCCESS;
    for (FileSystemOpenFile *file = state->files; file && status == FILE_SYSTEM_SUCCESS; file = file->next) {
        status = plan_path_update(&updates, file, &file->path, old_path, new_path);
        if (status == FILE_SYSTEM_SUCCESS)
            status = plan_path_update(&updates, file, &file->pending_delete, old_path, new_path);
    }
#ifdef __SWITCH__
    for (FileSystemRenameUpdate *update = updates; update && status == FILE_SYSTEM_SUCCESS; update = update->next)
        if (update->save_file)
            status = file_system_suspend_save_file(update->save_file, &update->directory_suspended);
#endif
    bool moved = false;
    if (status == FILE_SYSTEM_SUCCESS)
        status = rename_host(old_path, new_path, replace, &moved);
    file_system_invalidate_path_stats(state, old_path);
    file_system_invalidate_path_stats(state, new_path);
    file_system_note_save_write(state, moved ? new_path : old_path, 0);
    while (updates) {
        FileSystemRenameUpdate *update = updates;
        updates = update->next;
        if (moved) {
            free(*update->slot);
            *update->slot = update->replacement;
        } else {
            free(update->replacement);
        }
#ifdef __SWITCH__
        if (update->save_file) {
            FileSystemStatus resumed = file_system_resume_save_file(update->save_file, update->directory_suspended);
            if (status == FILE_SYSTEM_SUCCESS)
                status = resumed;
        }
#endif
        free(update);
    }
    return status;
}

FileSystemStatus file_system_rename_file_locked(FileSystemState *state, FileSystemOpenFile *file,
                                                const FileSystemRequest *request)
{
    if (!(file->access & FILE_SYSTEM_DELETE_ACCESS))
        return FILE_SYSTEM_ACCESS_DENIED;
    if (file->pending_delete)
        return FILE_SYSTEM_DELETE_PENDING;
    if (!strcmp(file->path, state->drive_c) || !strcmp(file->path, state->drive_z))
        return FILE_SYSTEM_ACCESS_DENIED;
    FileSystemStatus status = file_system_drain_writes(state);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    char path[FILE_SYSTEM_PATH_CAPACITY];
    status = file_system_resolve_path(state, file->process, request->arguments.rename.path, true, path, sizeof(path));
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    struct stat info;
    bool replace = false;
    if (stat(path, &info) == 0) {
        FileSystemOpenFile target = {.path = path, .identity = file_system_identity(&info)};
        if (file_system_same_file(file, &target))
            return FILE_SYSTEM_SUCCESS;
        if (!request->arguments.rename.replace)
            return FILE_SYSTEM_NAME_COLLISION;
        if (S_ISDIR(info.st_mode) || file->directory)
            return FILE_SYSTEM_ACCESS_DENIED;
        for (FileSystemOpenFile *other = state->files; other; other = other->next) {
            if (file_system_same_file(other, &target))
                return FILE_SYSTEM_ACCESS_DENIED;
        }
        replace = true;
    } else if (errno != ENOENT) {
        return file_system_status_from_errno(errno);
    }
    return rename_checked(state, file->path, path, replace);
}
