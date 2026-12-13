#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "file_operations_internal.h"
#include "game_pak.h"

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
    if (file_system_access_writable(file->access) || overwrite)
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
    file->descriptor_mode = host_open_mode(file, overwrite);
    file->descriptor = open(file->path, file->descriptor_mode);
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
    file_system_invalidate_file_stats(state, file->path, file->identity);
    file_system_note_save_write(state, file->path, 0);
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
        file->descriptor_mode = host_open_mode(file, false);
        file->descriptor = open(file->path, file->descriptor_mode | O_CREAT | O_EXCL,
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
static FileSystemStatus copy_pak_file(const GamePak *pak, uint32_t entry_index, const char *destination)
{
    FILE *output = fopen(destination, "wbx");
    if (!output)
        return file_system_status_from_errno(errno);
    enum { PAK_COPY_BUFFER_SIZE = 32 * 1024 };
    unsigned char *buffer = malloc(PAK_COPY_BUFFER_SIZE);
    FileSystemStatus status = buffer ? FILE_SYSTEM_SUCCESS : FILE_SYSTEM_NO_MEMORY;
    uint64_t offset = 0;
    while (status == FILE_SYSTEM_SUCCESS) {
        size_t count = 0;
        status = game_pak_read(pak, entry_index, offset, buffer, PAK_COPY_BUFFER_SIZE, &count);
        if (status != FILE_SYSTEM_SUCCESS || count == 0)
            break;
        if (fwrite(buffer, 1, count, output) != count) {
            status = FILE_SYSTEM_IO_DEVICE_ERROR;
            break;
        }
        offset += count;
    }
    free(buffer);
    if (fclose(output) && status == FILE_SYSTEM_SUCCESS)
        status = FILE_SYSTEM_IO_DEVICE_ERROR;
    if (status != FILE_SYSTEM_SUCCESS && unlink(destination))
        status = FILE_SYSTEM_IO_DEVICE_ERROR;
    return status;
}

static FileSystemStatus open_pak_readonly(FileSystemState *state, FileSystemOpenFile *file,
                                          const FileSystemOpenRequest *request, uint32_t pak_index,
                                          uint64_t *action)
{
    struct stat info;
    game_pak_stat_entry(state->game_pak, pak_index, &info);
    FileSystemStatus status = check_existing(state, file, request->disposition, &info);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    bool is_dir = S_ISDIR(info.st_mode) != 0;
#ifdef __SWITCH__
    if (!is_dir) {
        file->descriptor = game_pak_open_fd(state->game_pak, pak_index);
        if (file->descriptor < 0)
            return file_system_status_from_errno(errno);
        file->descriptor_mode = O_RDONLY;
    }
#endif
    file->pak = game_pak_retain(state->game_pak);
    file->pak_entry_index = pak_index;
    file->pak_is_dir = is_dir;
    *action = FILE_SYSTEM_OPENED;
    return FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus open_pak_modifying(FileSystemState *state, FileSystemOpenFile *file,
                                           const FileSystemOpenRequest *request, uint32_t pak_index,
                                           uint64_t *action)
{
    struct stat info;
    game_pak_stat_entry(state->game_pak, pak_index, &info);
    FileSystemStatus status = check_existing(state, file, request->disposition, &info);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    const uint32_t data_access = FILE_SYSTEM_READ_DATA | FILE_SYSTEM_WRITE_DATA |
                                 FILE_SYSTEM_APPEND_DATA | FILE_SYSTEM_EXECUTE;
    if (S_ISDIR(info.st_mode) ||
        (request->disposition == FILE_SYSTEM_OPEN_EXISTING &&
         (file->access & FILE_SYSTEM_DELETE_ACCESS) && !(file->access & data_access))) {
        file->pak = game_pak_retain(state->game_pak);
        file->pak_entry_index = pak_index;
        file->pak_is_dir = S_ISDIR(info.st_mode) != 0;
        *action = FILE_SYSTEM_OPENED;
        return FILE_SYSTEM_SUCCESS;
    }
    if (overwrites(request->disposition)) {
        file->descriptor_mode = host_open_mode(file, true);
        file->descriptor = open(file->path, file->descriptor_mode | O_CREAT | O_EXCL,
                                FILE_SYSTEM_FILE_PERMISSIONS);
        if (file->descriptor < 0)
            return file_system_status_from_errno(errno);
        file_system_note_mutation(state, file->path);
        if (fstat(file->descriptor, &info))
            return file_system_status_from_errno(errno);
        file->identity = file_system_identity(&info);
        *action = request->disposition == FILE_SYSTEM_SUPERSEDE ?
            FILE_SYSTEM_SUPERSEDED : FILE_SYSTEM_OVERWRITTEN;
        return FILE_SYSTEM_SUCCESS;
    }
    status = copy_pak_file(state->game_pak, pak_index, file->path);
    file_system_note_mutation(state, file->path);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    if (stat(file->path, &info))
        return file_system_status_from_errno(errno);
    return open_existing(state, file, request->disposition, &info, action);
}

static FileSystemStatus open_disk(FileSystemState *state, FileSystemOpenFile *file,
                                  const FileSystemOpenRequest *request, uint64_t *action)
{
    FileSystemStatus status = file_system_drain_writes(state);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    file_system_ensure_game_pak_locked(state);
    char path[FILE_SYSTEM_PATH_CAPACITY];
    bool modifying = file_system_access_writable(file->access) || (file->access & FILE_SYSTEM_DELETE_ACCESS) ||
        request->disposition != FILE_SYSTEM_OPEN_EXISTING;
    const char *windows_path = file_system_nt_namespace(request->path);
    bool is_drive_c = file_system_uppercase((unsigned char)windows_path[0]) == 'C' && windows_path[1] == ':';
    file->layered_directory = state->drive_c_read_layers[0] && !state->overlay.resolve && is_drive_c;
    char relative[FILE_SYSTEM_PATH_CAPACITY];
    bool has_relative = is_drive_c &&
        file_system_drive_c_relative(state, request->path, relative, sizeof(relative));
    bool whited_out = has_relative && file_system_is_whited_out(state, relative, NULL);
    uint32_t pak_index = 0;
    bool pak_found = has_relative && !whited_out && state->game_pak &&
        file_system_pak_lookup_relative(state, relative, &pak_index);

    if (file->layered_directory && request->disposition == FILE_SYSTEM_CREATE_NEW &&
        (file->options & FILE_SYSTEM_OPEN_DIRECTORY)) {
        if (pak_found)
            return FILE_SYSTEM_NAME_COLLISION;
        status = file_system_resolve_path(state, file->process, request->path, false, path, sizeof(path));
        if (status == FILE_SYSTEM_SUCCESS)
            return FILE_SYSTEM_NAME_COLLISION;
        if (status != FILE_SYSTEM_NAME_NOT_FOUND && status != FILE_SYSTEM_PATH_NOT_FOUND)
            return status;
    }
    status = file_system_resolve_path(state, file->process, request->path, modifying, path, sizeof(path));
    if ((status == FILE_SYSTEM_NAME_NOT_FOUND || status == FILE_SYSTEM_PATH_NOT_FOUND ||
         status == FILE_SYSTEM_NAME_TOO_LONG) &&
        !modifying && pak_found) {
        size_t root_len = strlen(state->drive_c);
        const char *sep = root_len && state->drive_c[root_len - 1] != '/' && *relative ? "/" : "";
        int written = snprintf(path, sizeof(path), "%s%s%s", state->drive_c, sep, relative);
        status = (written > 0 && (size_t)written < sizeof(path)) ? FILE_SYSTEM_SUCCESS : FILE_SYSTEM_NAME_TOO_LONG;
    }
    if (status == FILE_SYSTEM_PATH_NOT_FOUND && modifying &&
        (file->layered_directory || (is_drive_c && state->game_pak))) {
        status = file_system_prepare_save_parent(state, file->process, request->path);
        if (status == FILE_SYSTEM_SUCCESS)
            status = file_system_resolve_path(state, file->process, request->path, true, path, sizeof(path));
    }
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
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
    if (stat(path, &info) == 0) {
        if (S_ISDIR(info.st_mode) && pak_found && !file_system_pak_is_opaque_dir(state, path)) {
            file->pak = game_pak_retain(state->game_pak);
            file->pak_entry_index = pak_index;
            file->pak_is_dir = true;
        }
        return open_existing(state, file, request->disposition, &info, action);
    }
    if ((errno == ENOENT || (!modifying && errno == ENAMETOOLONG)) && pak_found) {
        return modifying ? open_pak_modifying(state, file, request, pak_index, action) :
                           open_pak_readonly(state, file, request, pak_index, action);
    }
    if (errno == ENOENT && modifying && file->layered_directory && !whited_out)
        return open_save_shadow(state, file, request, action);
    if (errno != ENOENT || !may_create(request->disposition))
        return file_system_status_from_errno(errno);
    status = create_new(state, file, action);
    if (status == FILE_SYSTEM_SUCCESS && whited_out)
        file_system_remove_whiteout(state, relative, (file->options & FILE_SYSTEM_OPEN_DIRECTORY) != 0);
    return status;
}

FileSystemStatus file_system_prepare_open_locked(FileSystemState *state, GuestProcess *process,
                                                 const FileSystemOpenRequest *request,
                                                 FileSystemOpenFile **out_file, uint64_t *out_action)
{
    FileSystemOpenFile *file = calloc(1, sizeof(*file));
    if (!file)
        return FILE_SYSTEM_NO_MEMORY;
    file->process = process;
    file->access = file_system_map_access(request->access);
    file->share = request->share;
    file->options = request->options;
    file->descriptor = -1;
    file->pak_current_child = UINT32_MAX;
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
        FileSystemStatus cleanup = file_system_destroy_open_file_locked(file);
        return cleanup == FILE_SYSTEM_SUCCESS ? status : cleanup;
    }
    *out_file = file;
    *out_action = action;
    return FILE_SYSTEM_SUCCESS;
}
