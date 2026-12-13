#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "file_operations_internal.h"
#include "game_pak.h"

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
    game_pak_release(file->pak);
    file->pak = NULL;
    file_system_release_locks(file);
    free(file->pending_delete);
    free(file->path);
    free(file->mask);
    free(file);
    return status;
}

#ifdef __SWITCH__
FileSystemStatus file_system_suspend_save_file(FileSystemOpenFile *file, bool *directory_suspended)
{
    FileSystemStatus status = file_system_suspend_descriptor(file);
    if (status != FILE_SYSTEM_SUCCESS || !file->directory)
        return status;
    DIR *directory = file->directory;
    file->directory = NULL;
    *directory_suspended = true;
    return closedir(directory) ? file_system_status_from_errno(errno) : FILE_SYSTEM_SUCCESS;
}

FileSystemStatus file_system_resume_save_file(FileSystemOpenFile *file, bool directory_suspended)
{
    if (!directory_suspended)
        return file_system_resume_descriptor(file);
    FileSystemStatus status = file_system_close_lower_directory(file);
    file->directory = opendir(file->path);
    if (!file->directory)
        return file_system_status_from_errno(errno);
    file->enumeration_started = file->directory_exhausted = false;
    file->directory_dots = 0;
    return status;
}
#endif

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

static FileSystemStatus directory_is_empty(FileSystemState *state, const FileSystemOpenFile *file)
{
    FileSystemStatus status = FILE_SYSTEM_SUCCESS;
    if (file->directory) {
        DIR *directory = opendir(file->path);
        if (!directory)
            return file_system_status_from_errno(errno);
        for (;;) {
            errno = 0;
            struct dirent *entry = readdir(directory);
            if (!entry) {
                int error = file_system_directory_error(errno);
                if (error)
                    status = file_system_status_from_errno(error);
                break;
            }
            if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..") &&
                strncmp(entry->d_name, ".wh.", 4)) {
                status = FILE_SYSTEM_DIRECTORY_NOT_EMPTY;
                break;
            }
        }
        if (closedir(directory) && status == FILE_SYSTEM_SUCCESS)
            status = file_system_status_from_errno(errno);
        if (status != FILE_SYSTEM_SUCCESS)
            return status;
    }
    if (file->pak && file->pak_is_dir && !file_system_pak_is_opaque_dir(state, file->path)) {
        const GamePakEntry *dir_entry = game_pak_entry(file->pak, file->pak_entry_index);
        if (dir_entry && dir_entry->kind == GAME_PAK_ENTRY_DIR) {
            for (uint32_t i = 0; i < dir_entry->child_count; ++i) {
                const char *child_name = game_pak_entry_name(file->pak, dir_entry->first_child + i, NULL);
                if (!child_name)
                    continue;
                if (file->directory &&
                    (file_system_pak_entry_whited_out(state, file->path, child_name) ||
                     file_system_pak_entry_shadowed(state, file->path, child_name)))
                    continue;
                return FILE_SYSTEM_DIRECTORY_NOT_EMPTY;
            }
        }
    }
    return FILE_SYSTEM_SUCCESS;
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
    if (file->directory || (file->pak && file->pak_is_dir)) {
        FileSystemStatus status = directory_is_empty(state, file);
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
    char relative[FILE_SYSTEM_PATH_CAPACITY];
    bool has_relative = file_system_drive_c_relative(state, file->pending_delete, relative, sizeof(relative));
    uint32_t pak_index = 0;
    bool in_pak = file->pak != NULL ||
        (has_relative && state->game_pak && file_system_pak_lookup_relative(state, relative, &pak_index));
    struct stat info;
    if (stat(file->pending_delete, &info)) {
        if (errno != ENOENT)
            return file_system_status_from_errno(errno);
        return in_pak ? file_system_create_whiteout(state, relative) : FILE_SYSTEM_SUCCESS;
    }
    if (file->identity.valid && !file_system_identity_equal(file->identity, file_system_identity(&info)))
        return FILE_SYSTEM_SUCCESS;
    FileSystemStatus status = FILE_SYSTEM_SUCCESS;
#ifdef __SWITCH__
    bool save = !strncmp(file->pending_delete, "save:/", sizeof("save:/") - 1);
    bool directory_suspended = false;
    if (save)
        status = file_system_suspend_save_file(file, &directory_suspended);
#endif
    if (status == FILE_SYSTEM_SUCCESS && (S_ISDIR(info.st_mode) ? rmdir(file->pending_delete) : unlink(file->pending_delete)))
        status = file_system_status_from_errno(errno);
    if (status != FILE_SYSTEM_SUCCESS) {
#ifdef __SWITCH__
        if (save && file_system_resume_save_file(file, directory_suspended) != FILE_SYSTEM_SUCCESS)
            return FILE_SYSTEM_IO_DEVICE_ERROR;
#endif
        return status;
    }
    file_system_note_mutation(state, file->pending_delete);
    if (in_pak)
        status = file_system_create_whiteout(state, relative);
    return status;
}

static bool save_writers_open(const FileSystemState *state)
{
    for (const FileSystemOpenFile *file = state->files; file; file = file->next)
        if (file->descriptor >= 0 && file->descriptor_mode != O_RDONLY &&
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
        return file_system_rename_file_locked(state, file, request);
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
    if (file->directory || (file->pak && file->pak_is_dir))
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
