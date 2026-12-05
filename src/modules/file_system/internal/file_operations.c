#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "file_system_internal.h"

#define FILE_SYSTEM_GENERIC_READ UINT32_C(0x80000000)
#define FILE_SYSTEM_GENERIC_WRITE UINT32_C(0x40000000)
#define FILE_SYSTEM_GENERIC_EXECUTE UINT32_C(0x20000000)
#define FILE_SYSTEM_GENERIC_ALL UINT32_C(0x10000000)

enum {
    FILE_SYSTEM_FILE_GENERIC_READ = 0x00120089,
    FILE_SYSTEM_FILE_GENERIC_WRITE = 0x00120116,
    FILE_SYSTEM_FILE_GENERIC_EXECUTE = 0x001200a0,
    FILE_SYSTEM_FILE_ALL_ACCESS = 0x001f01ff,
    FILE_SYSTEM_FILE_PERMISSIONS = 0666,
    FILE_SYSTEM_DIRECTORY_PERMISSIONS = 0777
};

typedef struct FileSystemRenameUpdate {
    struct FileSystemRenameUpdate *next;
    char **slot;
    char *replacement;
} FileSystemRenameUpdate;

void file_system_make_info(const struct stat *info, FileSystemInfo *output)
{
    *output = (FileSystemInfo){
        .identity = file_system_identity(info), .size = S_ISDIR(info->st_mode) ? 0 : (uint64_t)info->st_size,
        .modified_seconds = (int64_t)info->st_mtime, .directory = S_ISDIR(info->st_mode)
    };
}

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

uint32_t file_system_map_access(uint32_t access)
{
    uint32_t mapped = access & ~(FILE_SYSTEM_GENERIC_READ | FILE_SYSTEM_GENERIC_WRITE |
                                 FILE_SYSTEM_GENERIC_EXECUTE | FILE_SYSTEM_GENERIC_ALL);
    if (access & FILE_SYSTEM_GENERIC_READ)
        mapped |= FILE_SYSTEM_FILE_GENERIC_READ;
    if (access & FILE_SYSTEM_GENERIC_WRITE)
        mapped |= FILE_SYSTEM_FILE_GENERIC_WRITE;
    if (access & FILE_SYSTEM_GENERIC_EXECUTE)
        mapped |= FILE_SYSTEM_FILE_GENERIC_EXECUTE;
    if (access & FILE_SYSTEM_GENERIC_ALL)
        mapped |= FILE_SYSTEM_FILE_ALL_ACCESS;
    return mapped;
}

static bool writable(uint32_t access)
{
    return (access & (FILE_SYSTEM_WRITE_DATA | FILE_SYSTEM_APPEND_DATA)) != 0;
}

static bool may_create(FileSystemDisposition disposition)
{
    return disposition == FILE_SYSTEM_CREATE_NEW || disposition == FILE_SYSTEM_OPEN_OR_CREATE ||
        disposition == FILE_SYSTEM_OVERWRITE_OR_CREATE || disposition == FILE_SYSTEM_SUPERSEDE;
}

static bool overwrites(FileSystemDisposition disposition)
{
    return disposition == FILE_SYSTEM_OVERWRITE_EXISTING || disposition == FILE_SYSTEM_OVERWRITE_OR_CREATE ||
        disposition == FILE_SYSTEM_SUPERSEDE;
}

static FileSystemStatus validate_open(const FileSystemOpenRequest *request, const FileSystemOpenFile *file)
{
    if (!request->path || !*request->path ||
        (unsigned)request->disposition > FILE_SYSTEM_OVERWRITE_OR_CREATE ||
        request->share & ~(FILE_SYSTEM_SHARE_READ | FILE_SYSTEM_SHARE_WRITE | FILE_SYSTEM_SHARE_DELETE) ||
        ((request->options & FILE_SYSTEM_OPEN_DIRECTORY) && (request->options & FILE_SYSTEM_OPEN_NON_DIRECTORY)))
        return FILE_SYSTEM_INVALID_PARAMETER;
    if (request->options & FILE_SYSTEM_OPEN_DELETE_ON_CLOSE && !(file->access & FILE_SYSTEM_DELETE_ACCESS))
        return FILE_SYSTEM_ACCESS_DENIED;
    return FILE_SYSTEM_SUCCESS;
}

static int host_open_mode(const FileSystemOpenFile *file, bool overwrite)
{
    bool reading = (file->access & (FILE_SYSTEM_READ_DATA | FILE_SYSTEM_EXECUTE)) != 0;
    if (writable(file->access) || overwrite)
        return reading ? O_RDWR : O_WRONLY;
    return O_RDONLY;
}

static FileSystemStatus check_existing(FileSystemState *state, FileSystemOpenFile *file,
                                       FileSystemDisposition disposition, const struct stat *info)
{
    if (disposition == FILE_SYSTEM_CREATE_NEW)
        return FILE_SYSTEM_NAME_COLLISION;
    if (S_ISDIR(info->st_mode)) {
        if (file->options & FILE_SYSTEM_OPEN_NON_DIRECTORY)
            return FILE_SYSTEM_FILE_IS_A_DIRECTORY;
        if (overwrites(disposition))
            return FILE_SYSTEM_NAME_COLLISION;
    } else {
        if (file->options & FILE_SYSTEM_OPEN_DIRECTORY)
            return FILE_SYSTEM_NOT_A_DIRECTORY;
        if (!S_ISREG(info->st_mode))
            return FILE_SYSTEM_INVALID_DEVICE_REQUEST;
        if (disposition == FILE_SYSTEM_SUPERSEDE && !(file->access & FILE_SYSTEM_DELETE_ACCESS))
            return FILE_SYSTEM_ACCESS_DENIED;
        if (overwrites(disposition) && disposition != FILE_SYSTEM_SUPERSEDE &&
            !(file->access & FILE_SYSTEM_WRITE_DATA))
            return FILE_SYSTEM_ACCESS_DENIED;
    }
    file->identity = file_system_identity(info);
    return file_system_check_sharing(state, file);
}

static FileSystemStatus open_existing(FileSystemState *state, FileSystemOpenFile *file,
                                      FileSystemDisposition disposition, struct stat *info, uint64_t *action)
{
    FileSystemStatus status = check_existing(state, file, disposition, info);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    *action = FILE_SYSTEM_OPENED;
    if (S_ISDIR(info->st_mode)) {
        file->directory = opendir(file->path);
        return file->directory ? FILE_SYSTEM_SUCCESS : file_system_status_from_errno(errno);
    }
    const uint32_t data_access = FILE_SYSTEM_READ_DATA | FILE_SYSTEM_WRITE_DATA |
                                 FILE_SYSTEM_APPEND_DATA | FILE_SYSTEM_EXECUTE;
    if (disposition == FILE_SYSTEM_OPEN_EXISTING && (file->access & FILE_SYSTEM_DELETE_ACCESS) &&
        !(file->access & data_access))
        return FILE_SYSTEM_SUCCESS;

    bool overwrite = overwrites(disposition);
    file->descriptor = open(file->path, host_open_mode(file, overwrite));
    if (file->descriptor < 0 || fstat(file->descriptor, info))
        return file_system_status_from_errno(errno);
    status = check_existing(state, file, disposition, info);
    if (status != FILE_SYSTEM_SUCCESS || !overwrite)
        return status;
    if (file_system_has_section(state, file))
        return FILE_SYSTEM_USER_MAPPED_FILE;
    if (file_system_range_conflict(state, file, 0, (uint64_t)info->st_size, 0, true, false))
        return FILE_SYSTEM_FILE_LOCK_CONFLICT;
    if (ftruncate(file->descriptor, 0))
        return file_system_status_from_errno(errno);
    file_system_invalidate_reads(state, file);
    file_system_note_mutation(state, file->path);
    *action = disposition == FILE_SYSTEM_SUPERSEDE ? FILE_SYSTEM_SUPERSEDED : FILE_SYSTEM_OVERWRITTEN;
    return FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus create_new(FileSystemState *state, FileSystemOpenFile *file, uint64_t *action)
{
    struct stat info;
    if (file->options & FILE_SYSTEM_OPEN_DIRECTORY) {
        if (mkdir(file->path, FILE_SYSTEM_DIRECTORY_PERMISSIONS))
            return file_system_status_from_errno(errno);
        file_system_note_mutation(state, file->path);
        file->directory = opendir(file->path);
        if (!file->directory || stat(file->path, &info))
            return file_system_status_from_errno(errno);
    } else {
        file->descriptor = open(file->path, host_open_mode(file, false) | O_CREAT | O_EXCL,
                                FILE_SYSTEM_FILE_PERMISSIONS);
        if (file->descriptor < 0)
            return file_system_status_from_errno(errno);
        file_system_note_mutation(state, file->path);
        if (fstat(file->descriptor, &info))
            return file_system_status_from_errno(errno);
    }
    file->identity = file_system_identity(&info);
    *action = FILE_SYSTEM_CREATED;
    return FILE_SYSTEM_SUCCESS;
}

#ifdef __SWITCH__
static FileSystemStatus copy_lower_file(const char *source, const char *destination)
{
    FILE *input = fopen(source, "rb");
    if (!input)
        return file_system_status_from_errno(errno);
    FILE *output = fopen(destination, "wbx");
    FileSystemStatus status = output ? FILE_SYSTEM_SUCCESS : file_system_status_from_errno(errno);
    enum { SAVE_COPY_BUFFER_SIZE = 32 * 1024 };
    unsigned char *buffer = output ? malloc(SAVE_COPY_BUFFER_SIZE) : NULL;
    if (output && !buffer)
        status = FILE_SYSTEM_NO_MEMORY;
    while (status == FILE_SYSTEM_SUCCESS) {
        size_t count = fread(buffer, 1, SAVE_COPY_BUFFER_SIZE, input);
        if (fwrite(buffer, 1, count, output) != count || ferror(input))
            status = FILE_SYSTEM_IO_DEVICE_ERROR;
        if (count < SAVE_COPY_BUFFER_SIZE)
            break;
    }
    free(buffer);
    if (fclose(input) && status == FILE_SYSTEM_SUCCESS)
        status = FILE_SYSTEM_IO_DEVICE_ERROR;
    if (output) {
        if (fclose(output) && status == FILE_SYSTEM_SUCCESS)
            status = FILE_SYSTEM_IO_DEVICE_ERROR;
        if (status != FILE_SYSTEM_SUCCESS && unlink(destination))
            status = FILE_SYSTEM_IO_DEVICE_ERROR;
    }
    return status;
}

static FileSystemStatus open_save_shadow(FileSystemState *state, FileSystemOpenFile *file,
                                         const FileSystemOpenRequest *request, uint64_t *action)
{
    char source[FILE_SYSTEM_PATH_CAPACITY];
    FileSystemStatus status = file_system_resolve_path(state, file->process, request->path, false,
                                                        source, sizeof(source));
    if (status == FILE_SYSTEM_NAME_NOT_FOUND || status == FILE_SYSTEM_PATH_NOT_FOUND)
        return may_create(request->disposition) ? create_new(state, file, action) : status;
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    struct stat info;
    if (stat(source, &info))
        return file_system_status_from_errno(errno);
    status = check_existing(state, file, request->disposition, &info);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    if (file->access & FILE_SYSTEM_DELETE_ACCESS || S_ISDIR(info.st_mode))
        return FILE_SYSTEM_ACCESS_DENIED;
    status = copy_lower_file(source, file->path);
    file_system_note_mutation(state, file->path);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    if (stat(file->path, &info))
        return file_system_status_from_errno(errno);
    return open_existing(state, file, request->disposition, &info, action);
}
#endif

static FileSystemStatus open_disk(FileSystemState *state, FileSystemOpenFile *file,
                                  const FileSystemOpenRequest *request, uint64_t *action)
{
    FileSystemStatus status = file_system_drain_writes(state);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    char path[FILE_SYSTEM_PATH_CAPACITY];
    bool modifying = writable(file->access) || (file->access & FILE_SYSTEM_DELETE_ACCESS) ||
        request->disposition != FILE_SYSTEM_OPEN_EXISTING;
    status = file_system_resolve_path(state, file->process, request->path, modifying, path, sizeof(path));
#ifdef __SWITCH__
    if (status == FILE_SYSTEM_PATH_NOT_FOUND && modifying) {
        status = file_system_prepare_save_parent(state, file->process, request->path);
        if (status == FILE_SYSTEM_SUCCESS)
            status = file_system_resolve_path(state, file->process, request->path, true, path, sizeof(path));
    }
#endif
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    const char *windows_path = file_system_nt_namespace(request->path);
    file->layered_directory = state->drive_c_read_layers[0] && !state->overlay.resolve &&
        file_system_uppercase((unsigned char)windows_path[0]) == 'C' && windows_path[1] == ':';
    file->path = strdup(path);
    if (!file->path)
        return FILE_SYSTEM_NO_MEMORY;
    if (file->options & FILE_SYSTEM_OPEN_DELETE_ON_CLOSE) {
        if (!strcmp(path, state->drive_c) || !strcmp(path, state->drive_z))
            return FILE_SYSTEM_CANNOT_DELETE;
        file->pending_delete = strdup(path);
        if (!file->pending_delete)
            return FILE_SYSTEM_NO_MEMORY;
    }
    struct stat info;
    if (stat(path, &info) == 0)
        return open_existing(state, file, request->disposition, &info, action);
#ifdef __SWITCH__
    if (errno == ENOENT && modifying && !strncmp(path, "save:/", sizeof("save:/") - 1))
        return open_save_shadow(state, file, request, action);
#endif
    if (errno != ENOENT || !may_create(request->disposition))
        return file_system_status_from_errno(errno);
    return create_new(state, file, action);
}

static FileSystemStatus destroy_file(FileSystemOpenFile *file)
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
    FileSystemOpenFile *file = calloc(1, sizeof(*file));
    if (!file)
        return FILE_SYSTEM_NO_MEMORY;
    file->process = process;
    file->access = file_system_map_access(request->access);
    file->share = request->share;
    file->options = request->options;
    file->descriptor = -1;
    uint64_t action = 0;
    FileSystemStatus status = validate_open(request, file);
    if (status == FILE_SYSTEM_SUCCESS) {
        const char *suffix = NULL;
        FileSystemDeviceRoute *route = file_system_route(state, request->path, &suffix);
        if (route) {
            status = route->operations.open(route->context, process, suffix, request,
                                             &file->device, &action);
            if (status == FILE_SYSTEM_SUCCESS)
                file->route = route;
        } else {
            status = open_disk(state, file, request, &action);
        }
    }
    if (status != FILE_SYSTEM_SUCCESS) {
        FileSystemStatus cleanup = destroy_file(file);
        return cleanup == FILE_SYSTEM_SUCCESS ? status : cleanup;
    }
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
        if (file->descriptor >= 0 && writable(file->access) &&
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
    FileSystemStatus cleanup = destroy_file(file);
    if (cleanup == FILE_SYSTEM_SUCCESS && state->save_dirty && !state->write_size && !save_writers_open(state))
        cleanup = file_system_commit_mutations(state);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    return deletion == FILE_SYSTEM_SUCCESS ? cleanup : deletion;
}

static FileSystemStatus current_info(FileSystemState *state, FileSystemOpenFile *file, struct stat *output)
{
    FileSystemStatus status = file_system_drain_writes(state);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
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
    else if (file->directory)
        status = FILE_SYSTEM_FILE_IS_A_DIRECTORY;
    else if (file->descriptor < 0 || file->route)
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
        out_descriptor->descriptor = fcntl(file->descriptor, F_DUPFD_CLOEXEC, 0);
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
            status = current_info(state, file, out_info);
            break;
        }
    }
    file_system_unlock_state();
    return status;
}

static FileSystemStatus query_path(FileSystemState *state, GuestProcess *process, const char *name,
                                   FileSystemInfo *output)
{
    FileSystemStatus status = file_system_drain_writes(state);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    char path[FILE_SYSTEM_PATH_CAPACITY];
    status = file_system_resolve_path(state, process, name, false, path, sizeof(path));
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

static FileSystemStatus read_file(FileSystemState *state, FileSystemOpenFile *file,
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
    FileSystemStatus status = file_system_cache_read(state, file, offset, buffer, size, &count);
    if (use_position)
        file->position += count;
    result->information = count;
    return status == FILE_SYSTEM_SUCCESS && size && !count ? FILE_SYSTEM_END_OF_FILE : status;
}

static FileSystemStatus write_file(FileSystemState *state, FileSystemOpenFile *file,
                                   const FileSystemRequest *request, FileSystemIoResult *result)
{
    if (!writable(file->access))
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

static FileSystemStatus seek_file(FileSystemState *state, FileSystemOpenFile *file,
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
        FileSystemStatus status = current_info(state, file, &info);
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

static FileSystemStatus truncate_file(FileSystemState *state, FileSystemOpenFile *file, uint64_t size)
{
    if (!(file->access & FILE_SYSTEM_WRITE_DATA))
        return FILE_SYSTEM_ACCESS_DENIED;
    off_t native_size = (off_t)size;
    if (native_size < 0 || (uint64_t)native_size != size)
        return FILE_SYSTEM_INVALID_PARAMETER;
    struct stat info;
    FileSystemStatus status = current_info(state, file, &info);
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
    file_system_note_mutation(state, file->path);
    return FILE_SYSTEM_SUCCESS;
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
        FileSystemStatus status = current_info(state, file, &info);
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
        return read_file(state, file, request, &reply->io);
    case FILE_SYSTEM_OP_WRITE:
        return write_file(state, file, request, &reply->io);
    case FILE_SYSTEM_OP_SEEK:
        return seek_file(state, file, request, &reply->value.position);
    case FILE_SYSTEM_OP_TRUNCATE:
        return truncate_file(state, file, request->arguments.truncate_size);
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
        return query_path(state, process, request->arguments.query_path, &reply->value.info);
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
