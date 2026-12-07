#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iosupport.h>
#include <switch/runtime/devices/fs_dev.h>

#include "file_system_internal.h"
#include "romfs_index.h"

bool file_system_native_path_fits(const char *path)
{
    static const char sd_prefix[] = "sdmc:/";
    static const char save_prefix[] = "save:/";
    if (!strncmp(path, sd_prefix, sizeof(sd_prefix) - 1) ||
        !strncmp(path, save_prefix, sizeof(save_prefix) - 1))
        return strlen(strchr(path, ':') + 1) < FS_MAX_PATH;
    return true;
}

FileSystemNativeEntryType file_system_native_entry_type(const char *path)
{
    enum {
        HORIZON_FILE_SYSTEM_MODULE = 2,
        HORIZON_FILE_SYSTEM_PATH_NOT_FOUND = 1,
        HORIZON_FILE_SYSTEM_INVALID_CHARACTER = 6004
    };
    static const char sd_prefix[] = "sdmc:/";
    static const char save_prefix[] = "save:/";
    if (path && !strncmp(path, "romfs:/", sizeof("romfs:/") - 1))
        return file_system_romfs_entry_type(path);
    if (!path || !file_system_native_path_fits(path) || (strncmp(path, sd_prefix, sizeof(sd_prefix) - 1) &&
                  strncmp(path, save_prefix, sizeof(save_prefix) - 1)))
        return FILE_SYSTEM_NATIVE_ENTRY_UNKNOWN;

    char native_path[FS_MAX_PATH];
    FsFileSystem *file_system;
    int saved_error = errno;
    int translated = fsdevTranslatePath(path, &file_system, native_path);
    errno = saved_error;
    if (translated != 0)
        return FILE_SYSTEM_NATIVE_ENTRY_UNKNOWN;

    FsDirEntryType type;
    Result result = fsFsGetEntryType(file_system, native_path, &type);
    if (R_SUCCEEDED(result)) {
        if (type == FsDirEntryType_Dir)
            return FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY;
        if (type == FsDirEntryType_File)
            return FILE_SYSTEM_NATIVE_ENTRY_FILE;
    }
    if (result == MAKERESULT(HORIZON_FILE_SYSTEM_MODULE, HORIZON_FILE_SYSTEM_PATH_NOT_FOUND) ||
        result == MAKERESULT(HORIZON_FILE_SYSTEM_MODULE, HORIZON_FILE_SYSTEM_INVALID_CHARACTER))
        return FILE_SYSTEM_NATIVE_ENTRY_MISSING;
    return FILE_SYSTEM_NATIVE_ENTRY_UNKNOWN;
}

FileSystemNativeEntryType file_system_lookup_entry_type(RuntimeContext *runtime, const char *path)
{
    if (!path || (strncmp(path, "save:/", sizeof("save:/") - 1) &&
                  strncmp(path, "sdmc:/", sizeof("sdmc:/") - 1)))
        return file_system_native_entry_type(path);
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        return file_system_native_entry_type(path);
    FileSystemNativeEntryType type = file_system_cached_type(state, path, NULL);
    if (type == FILE_SYSTEM_NATIVE_ENTRY_UNKNOWN) {
        uint64_t generation = file_system_tree_generation(path);
        type = file_system_native_entry_type(path);
        if (type != FILE_SYSTEM_NATIVE_ENTRY_UNKNOWN)
            file_system_cache_type(state, path, type, false, generation);
    }
    file_system_unlock_state();
    return type;
}

enum { SAVE_HANDLE_BUCKETS = 256 };

typedef struct SaveTimeHandle {
    struct SaveTimeHandle *next;
    void *descriptor;
    char key[FS_MAX_PATH];
} SaveTimeHandle;

static devoptab_t timed_device;
static const devoptab_t *native_device;
static int save_device_index = -1;
static pthread_mutex_t handles_mutex = PTHREAD_MUTEX_INITIALIZER;
static SaveTimeHandle *time_handles[SAVE_HANDLE_BUCKETS];
static size_t file_handle_offset;
static size_t directory_handle_offset;

static void lock_handles(void)
{
    if (pthread_mutex_lock(&handles_mutex))
        abort();
}

static void unlock_handles(void)
{
    if (pthread_mutex_unlock(&handles_mutex))
        abort();
}

static SaveTimeHandle **find_handle(void *descriptor)
{
    size_t bucket = ((uintptr_t)descriptor / _Alignof(SaveTimeHandle)) % SAVE_HANDLE_BUCKETS;
    SaveTimeHandle **slot = &time_handles[bucket];
    while (*slot && (*slot)->descriptor != descriptor)
        slot = &(*slot)->next;
    return slot;
}

static void remember_handle(void *descriptor, size_t offset, const char *key)
{
    SaveTimeHandle *handle = (SaveTimeHandle *)((char *)descriptor + offset);
    handle->descriptor = descriptor;
    strcpy(handle->key, key);
    lock_handles();
    SaveTimeHandle **slot = find_handle(descriptor);
    handle->next = *slot;
    *slot = handle;
    unlock_handles();
}

static void forget_handle(void *descriptor)
{
    lock_handles();
    SaveTimeHandle **slot = find_handle(descriptor);
    if (*slot) {
        SaveTimeHandle *handle = *slot;
        *slot = handle->next;
    }
    unlock_handles();
}

static int time_error(struct _reent *reentrancy, int error)
{
    if (!error)
        return 0;
    reentrancy->_errno = error;
    return -1;
}

static int save_key(struct _reent *reentrancy, const char *path, char key[FS_MAX_PATH])
{
    FsFileSystem *device;
    if (fsdevTranslatePath(path, &device, key))
        return time_error(reentrancy, errno);
    for (char *character = key; *character; ++character)
        *character = (char)tolower((unsigned char)*character);
    return 0;
}

static int open_save(struct _reent *reentrancy, void *descriptor, const char *path, int flags, int mode, bool *created)
{
    *created = (flags & O_CREAT) != 0;
    if (!*created || (flags & O_EXCL))
        return native_device->open_r(reentrancy, descriptor, path, flags, mode);
    for (;;) {
        int result = native_device->open_r(reentrancy, descriptor, path, flags & ~O_CREAT, mode);
        if (result >= 0 || reentrancy->_errno != ENOENT) {
            *created = false;
            return result;
        }
        result = native_device->open_r(reentrancy, descriptor, path, flags | O_EXCL, mode);
        if (result >= 0 || reentrancy->_errno != EEXIST)
            return result;
    }
}

static int timed_open(struct _reent *reentrancy, void *descriptor, const char *path, int flags, int mode)
{
    bool sidecar = file_system_sidecar_io();
    char key[FS_MAX_PATH];
    if (!sidecar && save_key(reentrancy, path, key))
        return -1;
    bool created;
    int result = open_save(reentrancy, descriptor, path, flags, mode, &created);
    if (created || (flags & O_TRUNC) || (result < 0 && (flags & O_CREAT)))
        file_system_note_save_tree_change();
    if (result < 0)
        return result;
    if (sidecar)
        return result;
    if (created || (flags & O_TRUNC)) {
        int error = file_system_set_time(key, NULL, created);
        if (error)
            return native_device->close_r(reentrancy, descriptor) < 0 ? -1 : time_error(reentrancy, error);
    }
    remember_handle(descriptor, file_handle_offset, key);
    return result;
}

static int timed_close(struct _reent *reentrancy, void *descriptor)
{
    if (!file_system_sidecar_io())
        forget_handle(descriptor);
    return native_device->close_r(reentrancy, descriptor);
}

static int touch_handle(struct _reent *reentrancy, void *descriptor)
{
    lock_handles();
    SaveTimeHandle *handle = *find_handle(descriptor);
    int error = handle ? file_system_set_time(handle->key, NULL, false) : 0;
    unlock_handles();
    return time_error(reentrancy, error);
}

static ssize_t timed_write(struct _reent *reentrancy, void *descriptor, const char *data, size_t length)
{
    ssize_t count = native_device->write_r(reentrancy, descriptor, data, length);
    if (count > 0 && !file_system_sidecar_io() && touch_handle(reentrancy, descriptor))
        return -1;
    return count;
}

static int timed_truncate(struct _reent *reentrancy, void *descriptor, off_t length)
{
    int result = native_device->ftruncate_r(reentrancy, descriptor, length);
    return !result && !file_system_sidecar_io() ? touch_handle(reentrancy, descriptor) : result;
}

static int timed_fstat(struct _reent *reentrancy, void *descriptor, struct stat *info)
{
    int result = native_device->fstat_r(reentrancy, descriptor, info);
    if (!result && !file_system_sidecar_io()) {
        lock_handles();
        SaveTimeHandle *handle = *find_handle(descriptor);
        file_system_apply_time(handle ? handle->key : NULL, info);
        unlock_handles();
    }
    return result;
}

static int timed_stat(struct _reent *reentrancy, const char *path, struct stat *info)
{
    int result = native_device->stat_r(reentrancy, path, info);
    if (!result && !file_system_sidecar_io()) {
        char key[FS_MAX_PATH];
        if (save_key(reentrancy, path, key))
            return -1;
        file_system_apply_time(key, info);
    }
    return result;
}

static int timed_utimes(struct _reent *reentrancy, const char *path, const struct timeval values[2])
{
    char key[FS_MAX_PATH];
    if (save_key(reentrancy, path, key))
        return -1;
    struct stat info;
    if (native_device->stat_r(reentrancy, path, &info))
        return -1;
    if (native_device->utimes_r && native_device->utimes_r(reentrancy, path, values) &&
        reentrancy->_errno != ENOSYS && reentrancy->_errno != ENOTSUP)
        return -1;
    time_t modified = values ? values[1].tv_sec : 0;
    return time_error(reentrancy, file_system_set_time(key, values ? &modified : NULL, false));
}

static int timed_mkdir(struct _reent *reentrancy, const char *path, int mode)
{
    bool sidecar = file_system_sidecar_io();
    char key[FS_MAX_PATH];
    if ((!sidecar && save_key(reentrancy, path, key)) || native_device->mkdir_r(reentrancy, path, mode))
        return -1;
    file_system_note_save_tree_change();
    return sidecar ? 0 : time_error(reentrancy, file_system_set_time(key, NULL, true));
}

static int timed_remove(struct _reent *reentrancy, const char *path, bool directory)
{
    char key[FS_MAX_PATH];
    if (save_key(reentrancy, path, key))
        return -1;
    int result = directory ? native_device->rmdir_r(reentrancy, path) : native_device->unlink_r(reentrancy, path);
    if (result)
        return result;
    file_system_note_save_tree_change();
    return file_system_sidecar_io() ? 0 : time_error(reentrancy, file_system_remove_time(key));
}

static int timed_unlink(struct _reent *reentrancy, const char *path)
{
    return timed_remove(reentrancy, path, false);
}

static int timed_rmdir(struct _reent *reentrancy, const char *path)
{
    return timed_remove(reentrancy, path, true);
}

static int timed_rename(struct _reent *reentrancy, const char *from, const char *to)
{
    char old_key[FS_MAX_PATH], new_key[FS_MAX_PATH];
    if (save_key(reentrancy, from, old_key) || save_key(reentrancy, to, new_key) ||
        native_device->rename_r(reentrancy, from, to))
        return -1;
    file_system_note_save_tree_change();
    return file_system_sidecar_io() ? 0 : time_error(reentrancy, file_system_move_times(old_key, new_key));
}

static DIR_ITER *timed_diropen(struct _reent *reentrancy, DIR_ITER *iterator, const char *path)
{
    char key[FS_MAX_PATH];
    if (save_key(reentrancy, path, key))
        return NULL;
    DIR_ITER *result = native_device->diropen_r(reentrancy, iterator, path);
    if (result)
        remember_handle(iterator->dirStruct, directory_handle_offset, key);
    return result;
}

static int timed_dirnext(struct _reent *reentrancy, DIR_ITER *iterator, char *name, struct stat *info)
{
    int result = native_device->dirnext_r(reentrancy, iterator, name, info);
    if (result || !info)
        return result;
    char key[FS_MAX_PATH];
    lock_handles();
    SaveTimeHandle *handle = *find_handle(iterator->dirStruct);
    size_t length = handle ? strlen(handle->key) : 0;
    if (length)
        memcpy(key, handle->key, length);
    unlock_handles();
    size_t name_length = strlen(name);
    if (!length || length + (key[length - 1] != '/') + name_length >= sizeof(key)) {
        file_system_apply_time(NULL, info);
        return 0;
    }
    if (key[length - 1] != '/')
        key[length++] = '/';
    for (size_t index = 0; index <= name_length; ++index)
        key[length + index] = (char)tolower((unsigned char)name[index]);
    file_system_apply_time(key, info);
    return 0;
}

static int timed_dirclose(struct _reent *reentrancy, DIR_ITER *iterator)
{
    forget_handle(iterator->dirStruct);
    return native_device->dirclose_r(reentrancy, iterator);
}

static size_t aligned_handle_offset(size_t native_size)
{
    size_t alignment = _Alignof(SaveTimeHandle);
    return (native_size + alignment - 1) / alignment * alignment;
}

RuntimeStatus file_system_install_time_device(void)
{
    int index = FindDevice("save:/");
    if (index < 0 || !devoptab_list[index])
        return RUNTIME_STATUS_NOT_FOUND;
    if (save_device_index >= 0)
        return RUNTIME_STATUS_OK;
    file_system_install_device_caches();
    native_device = devoptab_list[index];
    timed_device = *native_device;
    file_handle_offset = aligned_handle_offset(native_device->structSize);
    directory_handle_offset = aligned_handle_offset(native_device->dirStateSize);
    timed_device.structSize = file_handle_offset + sizeof(SaveTimeHandle);
    timed_device.dirStateSize = directory_handle_offset + sizeof(SaveTimeHandle);
    timed_device.open_r = timed_open;
    timed_device.close_r = timed_close;
    timed_device.write_r = timed_write;
    timed_device.ftruncate_r = timed_truncate;
    timed_device.fstat_r = timed_fstat;
    timed_device.stat_r = timed_stat;
    timed_device.lstat_r = timed_stat;
    timed_device.utimes_r = timed_utimes;
    timed_device.mkdir_r = timed_mkdir;
    timed_device.rmdir_r = timed_rmdir;
    timed_device.unlink_r = timed_unlink;
    timed_device.rename_r = timed_rename;
    timed_device.diropen_r = timed_diropen;
    timed_device.dirnext_r = timed_dirnext;
    timed_device.dirclose_r = timed_dirclose;
    save_device_index = index;
    devoptab_list[index] = &timed_device;
    return RUNTIME_STATUS_OK;
}

void file_system_restore_time_device(void)
{
    if (save_device_index >= 0 && devoptab_list[save_device_index] == &timed_device)
        devoptab_list[save_device_index] = native_device;
    file_system_restore_device_caches();
    save_device_index = -1;
    lock_handles();
    memset(time_handles, 0, sizeof(time_handles));
    unlock_handles();
}
