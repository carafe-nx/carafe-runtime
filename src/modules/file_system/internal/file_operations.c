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
} FileSystemRenameUpdate;

static FileSystemOpenFile **open_slot(FileSystemState *state, GuestProcess *process, ServerHandle handle)
{
    FileSystemOpenFile **slot = &state->files;
    while (*slot && ((*slot)->handle != handle || (*slot)->process != process))
        slot = &(*slot)->next;
    return slot;
}

FileSystemOpenFile *file_system_find_open(FileSystemState *state, GuestProcess *process, ServerHandle handle)
{
    return *open_slot(state, process, handle);
}

FileSystemStatus file_system_destroy_open_file_locked(FileSystemOpenFile *file)
{
    FileSystemStatus status = file_system_close_lower_directory(file);
    if (file->route)
        file->route->operations.close(file->route->context, file->device);
    if (file->directory && closedir(file->directory))
        status = file_system_status_from_errno(errno);
    if (file->descriptor >= 0 && close(file->descriptor))
        status = file_system_status_from_errno(errno);
    file_system_release_locks(file);
    free(file->pending_delete);
    free(file->path);
    free(file->mask);
    free(file);
    return status;
}

static FileSystemStatus open_file(FileSystemState *state, GuestProcess *process,
                                  const FileSystemOpenRequest *request, FileSystemReply *reply)
{
    if (state->next_handle == UINT64_MAX)
        return FILE_SYSTEM_NO_MEMORY;
    FileSystemOpenFile *file;
    uint64_t action;
    FileSystemStatus status = file_system_prepare_open_locked(state, process, request, &file, &action);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    file->handle = ++state->next_handle;
    file->next = state->files;
    state->files = file;
    reply->io.information = action;
    reply->value.handle = file->handle;
    return FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus directory_is_empty(const char *path)
{
    DIR *directory = opendir(path);
    if (!directory)
        return file_system_status_from_errno(errno);
    FileSystemStatus status = FILE_SYSTEM_SUCCESS;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (!entry) {
            int error = file_system_directory_error(errno);
            if (error)
                status = file_system_status_from_errno(error);
            break;
        }
        if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..")) {
            status = FILE_SYSTEM_DIRECTORY_NOT_EMPTY;
            break;
        }
    }
    if (closedir(directory) && status == FILE_SYSTEM_SUCCESS)
        status = file_system_status_from_errno(errno);
    return status;
}

static FileSystemStatus set_delete(FileSystemState *state, FileSystemOpenFile *file, bool pending)
{
    if (!(file->access & FILE_SYSTEM_DELETE_ACCESS))
        return FILE_SYSTEM_ACCESS_DENIED;
    if (!pending) {
        free(file->pending_delete);
        file->pending_delete = NULL;
        return FILE_SYSTEM_SUCCESS;
    }
    if (file->pending_delete)
        return FILE_SYSTEM_SUCCESS;
    if (!strcmp(file->path, state->drive_c) || !strcmp(file->path, state->drive_z))
        return FILE_SYSTEM_CANNOT_DELETE;
    if (file->directory) {
        FileSystemStatus status = directory_is_empty(file->path);
        if (status != FILE_SYSTEM_SUCCESS)
            return status;
    }
    file->pending_delete = strdup(file->path);
    return file->pending_delete ? FILE_SYSTEM_SUCCESS : FILE_SYSTEM_NO_MEMORY;
}

static FileSystemStatus delete_on_close(FileSystemState *state, FileSystemOpenFile *file)
{
    if (!file->pending_delete)
        return FILE_SYSTEM_SUCCESS;
    for (FileSystemOpenFile *other = state->files; other; other = other->next) {
        if (other != file && file_system_same_file(other, file)) {
            if (!other->pending_delete) {
                other->pending_delete = file->pending_delete;
                file->pending_delete = NULL;
            }
            return FILE_SYSTEM_SUCCESS;
        }
    }
    struct stat info;
    if (stat(file->pending_delete, &info))
        return errno == ENOENT ? FILE_SYSTEM_SUCCESS : file_system_status_from_errno(errno);
    if (file->identity.valid && !file_system_identity_equal(file->identity, file_system_identity(&info)))
        return FILE_SYSTEM_SUCCESS;
    if (S_ISDIR(info.st_mode) ? rmdir(file->pending_delete) : unlink(file->pending_delete))
        return file_system_status_from_errno(errno);
    file_system_note_mutation(state, file->pending_delete);
    return FILE_SYSTEM_SUCCESS;
}

static bool save_writers_open(const FileSystemState *state)
{
    for (const FileSystemOpenFile *file = state->files; file; file = file->next)
        if (file->descriptor >= 0 && file_system_access_writable(file->access) &&
            !strncmp(file->path, "save:/", sizeof("save:/") - 1))
            return true;
    return false;
}

FileSystemStatus file_system_close_file(FileSystemState *state, FileSystemOpenFile **slot, bool force)
{
    FileSystemOpenFile *file = *slot;
    FileSystemStatus status = FILE_SYSTEM_SUCCESS;
    if (state->write_file == file) {
        status = file_system_drain_writes(state);
        if (status != FILE_SYSTEM_SUCCESS && !force)
            return status;
        if (status != FILE_SYSTEM_SUCCESS) {
            state->write_file = NULL;
            state->write_size = 0;
        }
    }
    FileSystemStatus deletion = delete_on_close(state, file);
    if (deletion != FILE_SYSTEM_SUCCESS && !force)
        return deletion;
    file_system_invalidate_reads(state, file);
    *slot = file->next;
    FileSystemStatus cleanup = file_system_destroy_open_file_locked(file);
    if (cleanup == FILE_SYSTEM_SUCCESS && state->save_dirty && !state->write_size && !save_writers_open(state))
        cleanup = file_system_commit_mutations(state);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    return deletion == FILE_SYSTEM_SUCCESS ? cleanup : deletion;
}

static bool is_path_under(const char *path, const char *parent, const char **out_suffix)
{
    size_t length = strlen(parent);
    if (strncmp(path, parent, length) || (path[length] && path[length] != '/'))
        return false;
    *out_suffix = path + length;
    return true;
}

static FileSystemStatus plan_path_update(FileSystemRenameUpdate **updates, char **slot, const char *old_path,
                                         const char *new_path)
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
        status = plan_path_update(&updates, &file->path, old_path, new_path);
        if (status == FILE_SYSTEM_SUCCESS)
            status = plan_path_update(&updates, &file->pending_delete, old_path, new_path);
    }
    bool moved = false;
    if (status == FILE_SYSTEM_SUCCESS)
        status = rename_host(old_path, new_path, replace, &moved);
    while (updates) {
        FileSystemRenameUpdate *update = updates;
        updates = update->next;
        if (moved) {
            free(*update->slot);
            *update->slot = update->replacement;
        } else {
            free(update->replacement);
        }
        free(update);
    }
    file_system_note_mutation(state, moved ? new_path : old_path);
    return status;
}

static FileSystemStatus rename_file(FileSystemState *state, FileSystemOpenFile *file, const FileSystemRequest *request)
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

static FileSystemStatus compare_identity(FileSystemState *state, FileSystemOpenFile *file,
                                         ServerHandle handle, bool *same)
{
    FileSystemOpenFile *other = file_system_find_open(state, file->process, handle);
    if (!other)
        return FILE_SYSTEM_INVALID_HANDLE;
    *same = file_system_same_file(file, other);
    return FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus control_file(FileSystemState *state, FileSystemOpenFile *file,
                                     const FileSystemRequest *request, uint64_t *out_count)
{
    if (request->arguments.control.code != FILE_SYSTEM_COMPARE_FILE_IDENTITY)
        return FILE_SYSTEM_NOT_SUPPORTED;
    if (!request->arguments.control.input || !request->arguments.control.output ||
        request->arguments.control.input_size != sizeof(ServerHandle))
        return FILE_SYSTEM_INVALID_PARAMETER;
    if (request->arguments.control.output_size < sizeof(uint32_t))
        return FILE_SYSTEM_BUFFER_TOO_SMALL;
    ServerHandle other;
    memcpy(&other, request->arguments.control.input, sizeof(other));
    bool same;
    FileSystemStatus status = compare_identity(state, file, other, &same);
    if (status == FILE_SYSTEM_SUCCESS) {
        uint32_t result = same ? 1u : 0u;
        memcpy(request->arguments.control.output, &result, sizeof(result));
        *out_count = sizeof(result);
    }
    return status;
}

static FileSystemStatus dispatch_disk(FileSystemState *state, FileSystemOpenFile *file, FileSystemOperation operation,
                                       const FileSystemRequest *request, FileSystemReply *reply)
{
    switch (operation) {
    case FILE_SYSTEM_OP_QUERY: {
        struct stat info;
        FileSystemStatus status = file_system_current_info_locked(state, file, &info);
        if (status == FILE_SYSTEM_SUCCESS)
            file_system_make_info(&info, &reply->value.info);
        return status;
    }
    case FILE_SYSTEM_OP_RENAME:
        return rename_file(state, file, request);
    case FILE_SYSTEM_OP_SET_DELETE:
        return set_delete(state, file, request->arguments.delete_pending);
    case FILE_SYSTEM_OP_ENUMERATE:
        return file_system_enumerate(state, file, request, &reply->io.information);
    case FILE_SYSTEM_OP_COMPARE_IDENTITY:
        return compare_identity(state, file, request->arguments.compare_handle, &reply->value.same_file);
    case FILE_SYSTEM_OP_CONTROL:
        return control_file(state, file, request, &reply->io.information);
    default:
        break;
    }
    if (file->directory)
        return FILE_SYSTEM_FILE_IS_A_DIRECTORY;
    switch (operation) {
    case FILE_SYSTEM_OP_READ:
        return file_system_read_file_locked(state, file, request, &reply->io);
    case FILE_SYSTEM_OP_WRITE:
        return file_system_write_file_locked(state, file, request, &reply->io);
    case FILE_SYSTEM_OP_SEEK:
        return file_system_seek_file_locked(state, file, request, &reply->value.position);
    case FILE_SYSTEM_OP_TRUNCATE:
        return file_system_truncate_file_locked(state, file, request->arguments.truncate_size);
    case FILE_SYSTEM_OP_FLUSH: {
        FileSystemStatus status = file_system_drain_writes(state);
        if (status == FILE_SYSTEM_SUCCESS && fsync(file->descriptor))
            status = file_system_status_from_errno(errno);
        if (status == FILE_SYSTEM_SUCCESS)
            status = file_system_commit_mutations(state);
        return status;
    }
    case FILE_SYSTEM_OP_LOCK:
        return file_system_lock_range(state, file, request);
    case FILE_SYSTEM_OP_UNLOCK:
        return file_system_unlock_range(file, request);
    default:
        return FILE_SYSTEM_INVALID_PARAMETER;
    }
}

FileSystemStatus file_system_dispatch(FileSystemState *state, GuestProcess *process, FileSystemOperation operation,
                                      const FileSystemRequest *request, FileSystemReply *reply)
{
    if (operation == FILE_SYSTEM_OP_OPEN)
        return open_file(state, process, &request->arguments.open, reply);
    if (operation == FILE_SYSTEM_OP_QUERY_PATH)
        return file_system_query_path_locked(state, process, request->arguments.query_path, &reply->value.info);
    FileSystemOpenFile **slot = open_slot(state, process, request->handle);
    FileSystemOpenFile *file = *slot;
    if (!file)
        return FILE_SYSTEM_INVALID_HANDLE;
    if (operation == FILE_SYSTEM_OP_CLOSE)
        return file_system_close_file(state, slot, false);
    if (file->route)
        return file->route->operations.dispatch(file->route->context, file->device, operation, request, reply);
    return dispatch_disk(state, file, operation, request, reply);
}
