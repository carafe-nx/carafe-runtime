#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "file_system_internal.h"
#include "game_pak.h"

static FileSystemEntryTypeLookup entry_type_lookup_hook;

void file_system_set_entry_type_lookup(FileSystemEntryTypeLookup lookup)
{
    entry_type_lookup_hook = lookup;
}

static FileSystemNativeEntryType lookup_horizon_entry_type(RuntimeContext *runtime, const char *path)
{
#ifdef __SWITCH__
    return file_system_lookup_entry_type(runtime, path);
#else
    return entry_type_lookup_hook ? entry_type_lookup_hook(runtime, path) : FILE_SYSTEM_NATIVE_ENTRY_UNKNOWN;
#endif
}

int file_system_romfs_lookup_errno(char *path, size_t capacity, FileSystemNativeEntryType *out_type)
{
    switch (file_system_resolve_romfs_path(path, capacity, out_type)) {
    case FILE_SYSTEM_SUCCESS:
        return 0;
    case FILE_SYSTEM_NOT_SUPPORTED:
        return ENOSYS;
    case FILE_SYSTEM_NAME_NOT_FOUND:
    case FILE_SYSTEM_PATH_NOT_FOUND:
        return ENOENT;
    case FILE_SYSTEM_NOT_A_DIRECTORY:
        return ENOTDIR;
    case FILE_SYSTEM_NAME_TOO_LONG:
        return ENAMETOOLONG;
    default:
        return EIO;
    }
}

static int copy_resolved_path(const char *resolved, char *out_resolved, size_t capacity)
{
    if (!out_resolved)
        return 0;
    size_t length = strlen(resolved);
    if (length >= capacity) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(out_resolved, resolved, length + 1);
    return 0;
}

static int query_native_file(RuntimeContext *runtime, char *path, size_t capacity,
                             FileSystemNativeSymlinkMode symlink_mode, struct stat *out_info)
{
    FileSystemNativeEntryType type;
    int error = file_system_romfs_lookup_errno(path, capacity, &type);
    if (!error)
        return out_info ? stat(path, out_info) : 0;
    if (error != ENOSYS) {
        errno = error;
        return -1;
    }
    switch (lookup_horizon_entry_type(runtime, path)) {
    case FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY:
    case FILE_SYSTEM_NATIVE_ENTRY_FILE:
        if (!out_info)
            return 0;
        break;
    case FILE_SYSTEM_NATIVE_ENTRY_MISSING:
        errno = ENOENT;
        return -1;
    default:
        break;
    }
    struct stat scratch;
    struct stat *target = out_info ? out_info : &scratch;
    return symlink_mode == FILE_SYSTEM_NATIVE_NO_FOLLOW ? lstat(path, target) : stat(path, target);
}

static int native_virtual_stat(RuntimeContext *runtime, const char *path,
                               const FileSystemNativeStatOptions *options)
{
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state) {
        errno = ENOENT;
        return -1;
    }
    uint32_t entry_index = 0;
    bool found = file_system_native_pak_lookup_locked(state, path, &entry_index);
    if (found && options && options->out_info)
        game_pak_stat_entry(state->game_pak, entry_index, options->out_info);
    file_system_unlock_state();
    if (!found) {
        errno = ENOENT;
        return -1;
    }
    if (options)
        return copy_resolved_path(path, options->out_resolved, options->capacity);
    return 0;
}

int file_system_native_stat(RuntimeContext *runtime, const char *path,
                            const FileSystemNativeStatOptions *options)
{
    if (!path || (options && options->out_resolved && options->capacity == 0)) {
        errno = EINVAL;
        return -1;
    }
    bool from_read_layer = options && options->scope == FILE_SYSTEM_NATIVE_SCOPE_READ_LAYER;
    FileSystemNativeSymlinkMode symlink_mode = options ? options->symlink_mode : FILE_SYSTEM_NATIVE_FOLLOW_SYMLINKS;
    struct stat *out_info = options ? options->out_info : NULL;
    char *out_resolved = options ? options->out_resolved : NULL;
    size_t capacity = options ? options->capacity : 0;
    char resolved[FILE_SYSTEM_PATH_CAPACITY];
    if (from_read_layer) {
        if (copy_resolved_path(path, resolved, sizeof(resolved)) < 0)
            return -1;
        if (query_native_file(runtime, resolved, sizeof(resolved), symlink_mode, out_info) == 0)
            return copy_resolved_path(resolved, out_resolved, capacity);
        if (errno != ENOENT)
            return -1;
    }
    for (unsigned layer = 0;; ++layer) {
        int error = file_system_native_layer_path(runtime, path, from_read_layer, layer, resolved, sizeof(resolved));
        if (error == ENOENT)
            return native_virtual_stat(runtime, path, options);
        if (error) {
            errno = error;
            return -1;
        }
        if (query_native_file(runtime, resolved, sizeof(resolved), symlink_mode, out_info) == 0)
            return copy_resolved_path(resolved, out_resolved, capacity);
        if (errno != ENOENT)
            return -1;
    }
}

static int open_physical_read(RuntimeContext *runtime, char *path, size_t capacity)
{
    FileSystemNativeEntryType type = FILE_SYSTEM_NATIVE_ENTRY_UNKNOWN;
    int error = file_system_romfs_lookup_errno(path, capacity, &type);
    if (!error && type == FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY) {
        errno = EISDIR;
        return -1;
    }
    if (error && error != ENOSYS) {
        errno = error;
        return -1;
    }
    if (lookup_horizon_entry_type(runtime, path) == FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY) {
        errno = EISDIR;
        return -1;
    }
    int descriptor = open(path, O_RDONLY);
    if (descriptor < 0)
        return -1;
    struct stat info;
    if (fstat(descriptor, &info) == 0 && S_ISDIR(info.st_mode)) {
        close(descriptor);
        errno = EISDIR;
        return -1;
    }
    return descriptor;
}

static int open_virtual_read(RuntimeContext *runtime, const char *path)
{
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state) {
        errno = ENOENT;
        return -1;
    }
    uint32_t entry_index = 0;
    GamePak *pak = NULL;
    int open_errno = ENOENT;
    if (file_system_native_pak_lookup_locked(state, path, &entry_index)) {
        const GamePakEntry *entry = game_pak_entry(state->game_pak, entry_index);
        if (!entry)
            open_errno = ENOENT;
        else if (entry->kind == GAME_PAK_ENTRY_DIR)
            open_errno = EISDIR;
        else
            pak = game_pak_retain(state->game_pak);
    }
    file_system_unlock_state();
    if (!pak) {
        errno = open_errno;
        return -1;
    }
#ifdef __SWITCH__
    int descriptor = game_pak_open_fd(pak, entry_index);
#else
    int descriptor = game_pak_export_host_fd(pak, entry_index);
#endif
    int saved_errno = errno;
    game_pak_release(pak);
    if (descriptor < 0)
        errno = saved_errno;
    return descriptor;
}

int file_system_open_native_read(RuntimeContext *runtime, const char *path)
{
    if (!path) {
        errno = EINVAL;
        return -1;
    }
    char candidate[FILE_SYSTEM_PATH_CAPACITY];
    for (unsigned layer = 0;; ++layer) {
        int error = file_system_native_layer_path(runtime, path, false, layer, candidate, sizeof(candidate));
        if (error == ENOENT)
            return open_virtual_read(runtime, path);
        if (error) {
            errno = error;
            return -1;
        }
        int descriptor = open_physical_read(runtime, candidate, sizeof(candidate));
        if (descriptor >= 0 || errno != ENOENT)
            return descriptor;
    }
}
