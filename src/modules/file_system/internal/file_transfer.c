#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "file_operations_internal.h"
#include "game_pak.h"

void file_system_make_info(const struct stat *info, FileSystemInfo *output)
{
    *output = (FileSystemInfo){
        .identity = file_system_identity(info), .size = S_ISDIR(info->st_mode) ? 0 : (uint64_t)info->st_size,
        .modified_seconds = (int64_t)info->st_mtime, .directory = S_ISDIR(info->st_mode)
    };
}

FileSystemStatus file_system_current_info_locked(FileSystemState *state, FileSystemOpenFile *file, struct stat *output)
{
    FileSystemStatus status = file_system_drain_writes(state);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    if (file->pak && !file->directory) {
        game_pak_stat_entry(file->pak, file->pak_entry_index, output);
        return FILE_SYSTEM_SUCCESS;
    }
    int result = file->descriptor < 0 ? file_system_cached_stat(state, file->path, output) :
                                       fstat(file->descriptor, output);
    return result ? file_system_status_from_errno(errno) : FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus descriptor_name(FileSystemState *state, const FileSystemOpenFile *file,
                                        FileSystemDescriptor *descriptor)
{
    char name[FILE_SYSTEM_PATH_CAPACITY];
    FileSystemStatus status = file_system_reverse_path(state, file->path, name, sizeof(name));
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    size_t capacity = strlen(name) + 1;
    uint16_t *wide = malloc(capacity * sizeof(*wide));
    if (!wide)
        return FILE_SYSTEM_NO_MEMORY;
    if (!file_system_utf8_to_utf16(name, wide, capacity, &descriptor->name_length)) {
        free(wide);
        return FILE_SYSTEM_NAME_INVALID;
    }
    descriptor->name = wide;
    return FILE_SYSTEM_SUCCESS;
}

FileSystemStatus file_system_export_descriptor(RuntimeContext *runtime, GuestProcess *process, ServerHandle handle,
                                               uint32_t required_access, bool include_name,
                                               FileSystemDescriptor *out_descriptor)
{
    if (!runtime || !out_descriptor)
        return FILE_SYSTEM_INVALID_PARAMETER;
    *out_descriptor = (FileSystemDescriptor){.descriptor = -1};
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        return FILE_SYSTEM_INVALID_PARAMETER;
    FileSystemOpenFile *file = file_system_find_open(state, process, handle);
    FileSystemStatus status = FILE_SYSTEM_SUCCESS;
    if (!file)
        status = FILE_SYSTEM_INVALID_HANDLE;
    else if (file->directory || (file->pak && file->pak_is_dir))
        status = FILE_SYSTEM_FILE_IS_A_DIRECTORY;
    else if (file->route || (file->descriptor < 0 && !(file->pak && !file->pak_is_dir)))
        status = FILE_SYSTEM_INVALID_DEVICE_REQUEST;
    else if (required_access & ~file->access)
        status = FILE_SYSTEM_ACCESS_DENIED;
    else
        status = file_system_drain_writes(state);
    if (status == FILE_SYSTEM_SUCCESS && include_name)
        status = descriptor_name(state, file, out_descriptor);
    if (status == FILE_SYSTEM_SUCCESS) {
#ifdef __SWITCH__
        out_descriptor->descriptor = dup(file->descriptor);
#else
        out_descriptor->descriptor = file->descriptor >= 0
            ? fcntl(file->descriptor, F_DUPFD_CLOEXEC, 0)
            : game_pak_export_host_fd(file->pak, file->pak_entry_index);
#endif
        if (out_descriptor->descriptor < 0) {
            status = file_system_status_from_errno(errno);
            free(out_descriptor->name);
            *out_descriptor = (FileSystemDescriptor){.descriptor = -1};
        } else {
            out_descriptor->access = file->access;
            out_descriptor->options = file->options;
        }
    }
    file_system_unlock_state();
    return status;
}

FileSystemStatus file_system_copy_host_path(RuntimeContext *runtime, GuestProcess *process, ServerHandle handle,
                                            void *out_path, size_t capacity, size_t *out_length)
{
    if (!runtime || !out_length || (capacity && !out_path))
        return FILE_SYSTEM_INVALID_PARAMETER;
    *out_length = 0;
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        return FILE_SYSTEM_INVALID_PARAMETER;
    FileSystemOpenFile *file = file_system_find_open(state, process, handle);
    FileSystemStatus status = FILE_SYSTEM_INVALID_HANDLE;
    if (file && file->route)
        status = FILE_SYSTEM_NOT_SUPPORTED;
    else if (file) {
        *out_length = strlen(file->path);
        status = FILE_SYSTEM_BUFFER_TOO_SMALL;
        if (*out_length <= capacity) {
            if (*out_length)
                memcpy(out_path, file->path, *out_length);
            status = FILE_SYSTEM_SUCCESS;
        }
    }
    file_system_unlock_state();
    return status;
}

FileSystemStatus file_system_stat_open_file(RuntimeContext *runtime, GuestProcess *process,
                                            const char *path, struct stat *out_info)
{
    if (!runtime || !path || !out_info)
        return FILE_SYSTEM_INVALID_PARAMETER;
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        return FILE_SYSTEM_INVALID_PARAMETER;
    FileSystemStatus status = FILE_SYSTEM_NAME_NOT_FOUND;
    for (FileSystemOpenFile *file = state->files; file; file = file->next) {
        if (file->process == process && file->descriptor >= 0 && !strcmp(file->path, path)) {
            status = file_system_current_info_locked(state, file, out_info);
            break;
        }
    }
    file_system_unlock_state();
    return status;
}

FileSystemStatus file_system_query_path_locked(FileSystemState *state, GuestProcess *process, const char *name,
                                               FileSystemInfo *output)
{
    FileSystemStatus status = file_system_drain_writes(state);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    file_system_ensure_game_pak_locked(state);
    char path[FILE_SYSTEM_PATH_CAPACITY];
    status = file_system_resolve_path(state, process, name, false, path, sizeof(path));
    if (status == FILE_SYSTEM_NAME_NOT_FOUND || status == FILE_SYSTEM_PATH_NOT_FOUND ||
        status == FILE_SYSTEM_NAME_TOO_LONG) {
        char relative[FILE_SYSTEM_PATH_CAPACITY];
        uint32_t pak_index = 0;
        if (state->game_pak && file_system_drive_c_relative(state, name, relative, sizeof(relative)) &&
            file_system_pak_lookup_relative(state, relative, &pak_index)) {
            struct stat info;
            game_pak_stat_entry(state->game_pak, pak_index, &info);
            file_system_make_info(&info, output);
            return FILE_SYSTEM_SUCCESS;
        }
    }
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    struct stat info;
    if (file_system_cached_stat(state, path, &info))
        return file_system_status_from_errno(errno);
    file_system_make_info(&info, output);
    return FILE_SYSTEM_SUCCESS;
}

static bool valid_transfer(uint64_t offset, size_t size)
{
    return offset <= INT64_MAX && size <= PTRDIFF_MAX && size <= INT64_MAX - offset;
}

FileSystemStatus file_system_read_file_locked(FileSystemState *state, FileSystemOpenFile *file,
                                              const FileSystemRequest *request, FileSystemIoResult *result)
{
    if (!(file->access & FILE_SYSTEM_READ_DATA))
        return FILE_SYSTEM_ACCESS_DENIED;
    bool use_position = request->arguments.read.offset == FILE_SYSTEM_USE_FILE_POSITION;
    uint64_t offset = use_position ? file->position : request->arguments.read.offset;
    size_t size = request->arguments.read.size;
    void *buffer = request->arguments.read.buffer;
    if ((size && !buffer) || !valid_transfer(offset, size))
        return FILE_SYSTEM_INVALID_PARAMETER;
    if (file_system_range_conflict(state, file, offset, size, request->arguments.read.key, false, false))
        return FILE_SYSTEM_FILE_LOCK_CONFLICT;
    size_t count;
    FileSystemStatus status = (file->pak && !file->pak_is_dir)
        ? game_pak_read(file->pak, file->pak_entry_index, offset, buffer, size, &count)
        : file_system_cache_read(state, file, offset, buffer, size, &count);
    if (use_position)
        file->position += count;
    result->information = count;
    return status == FILE_SYSTEM_SUCCESS && size && !count ? FILE_SYSTEM_END_OF_FILE : status;
}

FileSystemStatus file_system_write_file_locked(FileSystemState *state, FileSystemOpenFile *file,
                                               const FileSystemRequest *request, FileSystemIoResult *result)
{
    if (!file_system_access_writable(file->access))
        return FILE_SYSTEM_ACCESS_DENIED;
    bool use_position = request->arguments.write.offset == FILE_SYSTEM_USE_FILE_POSITION;
    uint64_t offset = use_position ? file->position : request->arguments.write.offset;
    size_t size = request->arguments.write.size;
    const void *buffer = request->arguments.write.buffer;
    if (size && !buffer)
        return FILE_SYSTEM_INVALID_PARAMETER;
    if (offset == FILE_SYSTEM_WRITE_TO_END || !(file->access & FILE_SYSTEM_WRITE_DATA)) {
        struct stat info;
        if (fstat(file->descriptor, &info))
            return file_system_status_from_errno(errno);
        offset = (uint64_t)info.st_size;
        if (state->write_size && file_system_same_file(file, state->write_file)) {
            uint64_t pending_end = state->write_offset + state->write_size;
            if (pending_end > offset)
                offset = pending_end;
        }
    }
    if (!valid_transfer(offset, size))
        return FILE_SYSTEM_INVALID_PARAMETER;
    if (file_system_range_conflict(state, file, offset, size, request->arguments.write.key, true, false))
        return FILE_SYSTEM_FILE_LOCK_CONFLICT;
    size_t count;
    FileSystemStatus status = file_system_cache_write(state, file, offset, buffer, size, &count);
    if (use_position)
        file->position = offset + count;
    result->information = count;
    return status;
}

FileSystemStatus file_system_seek_file_locked(FileSystemState *state, FileSystemOpenFile *file,
                                              const FileSystemRequest *request, uint64_t *output)
{
    uint64_t base = 0;
    switch (request->arguments.seek.origin) {
    case FILE_SYSTEM_SEEK_START:
        break;
    case FILE_SYSTEM_SEEK_CURRENT:
        base = file->position;
        break;
    case FILE_SYSTEM_SEEK_END: {
        struct stat info;
        FileSystemStatus status = file_system_current_info_locked(state, file, &info);
        if (status != FILE_SYSTEM_SUCCESS)
            return status;
        base = (uint64_t)info.st_size;
        break;
    }
    default:
        return FILE_SYSTEM_INVALID_PARAMETER;
    }
    int64_t delta = request->arguments.seek.offset;
    uint64_t magnitude = delta < 0 ? (uint64_t)(-(delta + 1)) + 1 : (uint64_t)delta;
    if (delta < 0 ? magnitude > base : magnitude > INT64_MAX - base)
        return FILE_SYSTEM_INVALID_PARAMETER;
    file->position = delta < 0 ? base - magnitude : base + magnitude;
    *output = file->position;
    return FILE_SYSTEM_SUCCESS;
}

FileSystemStatus file_system_truncate_file_locked(FileSystemState *state, FileSystemOpenFile *file, uint64_t size)
{
    if (!(file->access & FILE_SYSTEM_WRITE_DATA))
        return FILE_SYSTEM_ACCESS_DENIED;
    off_t native_size = (off_t)size;
    if (native_size < 0 || (uint64_t)native_size != size)
        return FILE_SYSTEM_INVALID_PARAMETER;
    struct stat info;
    FileSystemStatus status = file_system_current_info_locked(state, file, &info);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    uint64_t previous_size = (uint64_t)info.st_size;
    uint64_t start = previous_size < size ? previous_size : size;
    uint64_t end = previous_size < size ? size : previous_size;
    if (file_system_range_conflict(state, file, start, end - start, 0, true, false))
        return FILE_SYSTEM_FILE_LOCK_CONFLICT;
    if (size < previous_size && file_system_has_section(state, file))
        return FILE_SYSTEM_USER_MAPPED_FILE;
    if (ftruncate(file->descriptor, native_size))
        return file_system_status_from_errno(errno);
    file_system_invalidate_reads(state, file);
    file_system_invalidate_file_stats(state, file->path, file->identity);
    file_system_note_save_write(state, file->path, 0);
    return FILE_SYSTEM_SUCCESS;
}
