#include <string.h>

#include "devoptab_cache_internal.h"

typedef struct StatQuery {
    const char *path;
    struct stat *info;
    bool no_follow;
    int (*query)(struct _reent *, const char *, struct stat *);
} StatQuery;

static bool lookup_cached_stat(CachedDevice *device, struct _reent *reentrancy, const StatQuery *request,
                               DeviceStat *entry, unsigned bucket, uint64_t *out_tree, uint64_t *out_generation,
                               int *out_status)
{
    devoptab_acquire_mutex(&device->mutex);
    *out_tree = device->tree;
    *out_generation = devoptab_data_generation(device, bucket);
    if (entry->tree == *out_tree && entry->generation == *out_generation &&
        entry->no_follow == request->no_follow && !strcmp(entry->path, request->path)) {
        int error = entry->error;
        struct stat value = entry->information;
        devoptab_release_mutex(&device->mutex);
        if (error) {
            reentrancy->_errno = error;
            *out_status = -1;
        } else {
            *request->info = value;
            *out_status = 0;
        }
        return true;
    }
    devoptab_release_mutex(&device->mutex);
    return false;
}

static int run_stat_query(CachedDevice *device, struct _reent *reentrancy, const StatQuery *request)
{
    unsigned bucket = devoptab_path_bucket(request->path);
    if (!device->read_only && devoptab_flush_writes(device, reentrancy, bucket, WRITE_FLUSH_DROP))
        return -1;
    size_t length = strlen(request->path);
    if (strncmp(request->path, device->prefix, device->prefix_length) || length >= FS_MAX_PATH)
        return request->query(reentrancy, request->path, request->info);
    DeviceStat *entry = &device->stats[
        file_system_utf8_case_hash(request->path, DEVOPTAB_FNV_OFFSET_BASIS) % DEVOPTAB_STAT_SLOTS];
    uint64_t tree = 0;
    uint64_t generation = 0;
    int cached_status = 0;
    if (lookup_cached_stat(device, reentrancy, request, entry, bucket, &tree, &generation, &cached_status))
        return cached_status;
    struct stat value;
    int result = request->query(reentrancy, request->path, &value);
    if (result && reentrancy->_errno != ENOENT)
        return result;
    devoptab_acquire_mutex(&device->mutex);
    if (tree == device->tree && generation == devoptab_data_generation(device, bucket)) {
        memcpy(entry->path, request->path, length + 1);
        entry->generation = generation;
        entry->tree = tree;
        entry->no_follow = request->no_follow;
        entry->error = result ? reentrancy->_errno : 0;
        if (!result)
            entry->information = value;
    }
    devoptab_release_mutex(&device->mutex);
    if (!result)
        *request->info = value;
    return result;
}

int devoptab_cache_stat(CachedDevice *device, struct _reent *reentrancy, const char *path, struct stat *info)
{
    StatQuery request = {.path = path, .info = info, .no_follow = false, .query = device->native->stat_r};
    return run_stat_query(device, reentrancy, &request);
}

int devoptab_cache_lstat(CachedDevice *device, struct _reent *reentrancy, const char *path, struct stat *info)
{
    StatQuery request = {.path = path, .info = info, .no_follow = true, .query = device->native->lstat_r};
    return run_stat_query(device, reentrancy, &request);
}

static int finish_mutation(CachedDevice *device, int result)
{
    if (!result) {
        devoptab_acquire_mutex(&device->mutex);
        devoptab_changed_tree(device);
        devoptab_release_mutex(&device->mutex);
    }
    return result;
}

int devoptab_cache_mkdir(CachedDevice *device, struct _reent *reentrancy, const char *path, int mode)
{
    return finish_mutation(device, device->native->mkdir_r(reentrancy, path, mode));
}

int devoptab_cache_unlink(CachedDevice *device, struct _reent *reentrancy, const char *path)
{
    if (devoptab_flush_writes(device, reentrancy, devoptab_path_bucket(path), WRITE_FLUSH_DROP))
        return -1;
    return finish_mutation(device, device->native->unlink_r(reentrancy, path));
}

int devoptab_cache_rmdir(CachedDevice *device, struct _reent *reentrancy, const char *path)
{
    return finish_mutation(device, device->native->rmdir_r(reentrancy, path));
}

int devoptab_cache_rename(CachedDevice *device, struct _reent *reentrancy, const char *from, const char *to)
{
    devoptab_acquire_mutex(&device->mutex);
    ++device->renames_in_progress;
    __atomic_add_fetch(&device->rename_generation, 1, __ATOMIC_RELEASE);
    devoptab_release_mutex(&device->mutex);
    int result = devoptab_flush_writes(device, reentrancy, DEVOPTAB_PATH_BUCKETS, WRITE_FLUSH_WAIT_DROP);
    if (!result)
        result = device->native->rename_r(reentrancy, from, to);
    devoptab_acquire_mutex(&device->mutex);
    --device->renames_in_progress;
    if (!result) {
        __atomic_add_fetch(&device->rename_generation, 1, __ATOMIC_RELEASE);
        devoptab_changed_tree(device);
    }
    devoptab_release_mutex(&device->mutex);
    return result;
}

int devoptab_cache_utimes(CachedDevice *device, struct _reent *reentrancy, const char *path,
                          const struct timeval values[2])
{
    if (devoptab_flush_writes(device, reentrancy, devoptab_path_bucket(path), WRITE_FLUSH_DROP))
        return -1;
    int result = device->native->utimes_r(reentrancy, path, values);
    devoptab_acquire_mutex(&device->mutex);
    if (!result)
        devoptab_changed_file(device, devoptab_path_bucket(path));
    devoptab_release_mutex(&device->mutex);
    return result;
}

DIR_ITER *devoptab_cache_diropen(CachedDevice *device, struct _reent *reentrancy, DIR_ITER *iterator, const char *path)
{
    if (devoptab_flush_writes(device, reentrancy, DEVOPTAB_PATH_BUCKETS, WRITE_FLUSH_KEEP))
        return NULL;
    return device->native->diropen_r(reentrancy, iterator, path);
}
