#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "devoptab_cache_internal.h"
#include "logging.h"
#include "memory.h"

static CachedDevice devices[DEVICE_COUNT] = {
    [DEVICE_SDMC] = {.prefix = "sdmc:/", .prefix_length = sizeof("sdmc:/") - 1, .read_only = false},
    [DEVICE_ROMFS] = {.prefix = "romfs:/", .prefix_length = sizeof("romfs:/") - 1, .read_only = true},
    [DEVICE_SAVE] = {.prefix = "save:/", .prefix_length = sizeof("save:/") - 1, .read_only = false},
};

static pthread_once_t device_locks_once = PTHREAD_ONCE_INIT;

CachedDevice *devoptab_get_device(DeviceSlot slot)
{
    return &devices[slot];
}

static void format_device_summary(const CachedDevice *device, char *buffer, size_t capacity)
{
    snprintf(buffer, capacity,
             "[SDCACHE] %s read/stat cache: 128 KiB chunks, 8 per file, 32 to 192 MiB shared%s",
             device->prefix, device->read_only ? " (read-only)" : "");
}

static void initialize_device_locks(void)
{
    for (size_t index = 0; index < DEVICE_COUNT; ++index) {
        CachedDevice *device = &devices[index];
        if (pthread_mutex_init(&device->mutex, NULL))
            abort();
        for (size_t slot = 0; slot < DEVOPTAB_CURSOR_LOCKS; ++slot) {
            if (pthread_mutex_init(&device->cursor_mutex[slot], NULL) ||
                pthread_mutex_init(&device->write_stripes[slot].mutex, NULL))
                abort();
        }
    }
}

static int sdmc_open(struct _reent *reentrancy, void *descriptor, const char *path, int flags, int mode)
{
    DevoptabOpenRequest request = {reentrancy, descriptor, path, flags, mode};
    return devoptab_cache_open(&devices[DEVICE_SDMC], &request);
}

static int sdmc_close(struct _reent *reentrancy, void *descriptor)
{
    return devoptab_cache_close(&devices[DEVICE_SDMC], reentrancy, descriptor);
}

static ssize_t sdmc_read(struct _reent *reentrancy, void *descriptor, char *buffer, size_t length)
{
    return devoptab_cache_read(&devices[DEVICE_SDMC], reentrancy, descriptor, buffer, length);
}

static off_t sdmc_seek(struct _reent *reentrancy, void *descriptor, off_t offset, int origin)
{
    return devoptab_cache_seek(&devices[DEVICE_SDMC], reentrancy, descriptor, offset, origin);
}

static ssize_t sdmc_write(struct _reent *reentrancy, void *descriptor, const char *buffer, size_t length)
{
    return devoptab_cache_write(&devices[DEVICE_SDMC], reentrancy, descriptor, buffer, length);
}

static int sdmc_truncate(struct _reent *reentrancy, void *descriptor, off_t length)
{
    return devoptab_cache_truncate(&devices[DEVICE_SDMC], reentrancy, descriptor, length);
}

static int sdmc_fsync(struct _reent *reentrancy, void *descriptor)
{
    return devoptab_cache_fsync(&devices[DEVICE_SDMC], reentrancy, descriptor);
}

static int sdmc_fstat(struct _reent *reentrancy, void *descriptor, struct stat *info)
{
    return devoptab_cache_fstat(&devices[DEVICE_SDMC], reentrancy, descriptor, info);
}

static int sdmc_stat(struct _reent *reentrancy, const char *path, struct stat *info)
{
    return devoptab_cache_stat(&devices[DEVICE_SDMC], reentrancy, path, info);
}

static int sdmc_lstat(struct _reent *reentrancy, const char *path, struct stat *info)
{
    return devoptab_cache_lstat(&devices[DEVICE_SDMC], reentrancy, path, info);
}

static int sdmc_mkdir(struct _reent *reentrancy, const char *path, int mode)
{
    return devoptab_cache_mkdir(&devices[DEVICE_SDMC], reentrancy, path, mode);
}

static int sdmc_unlink(struct _reent *reentrancy, const char *path)
{
    return devoptab_cache_unlink(&devices[DEVICE_SDMC], reentrancy, path);
}

static int sdmc_rmdir(struct _reent *reentrancy, const char *path)
{
    return devoptab_cache_rmdir(&devices[DEVICE_SDMC], reentrancy, path);
}

static int sdmc_rename(struct _reent *reentrancy, const char *from, const char *to)
{
    return devoptab_cache_rename(&devices[DEVICE_SDMC], reentrancy, from, to);
}

static int sdmc_utimes(struct _reent *reentrancy, const char *path, const struct timeval values[2])
{
    return devoptab_cache_utimes(&devices[DEVICE_SDMC], reentrancy, path, values);
}

static DIR_ITER *sdmc_diropen(struct _reent *reentrancy, DIR_ITER *iterator, const char *path)
{
    return devoptab_cache_diropen(&devices[DEVICE_SDMC], reentrancy, iterator, path);
}

static int romfs_open(struct _reent *reentrancy, void *descriptor, const char *path, int flags, int mode)
{
    DevoptabOpenRequest request = {reentrancy, descriptor, path, flags, mode};
    return devoptab_cache_open(&devices[DEVICE_ROMFS], &request);
}

static int romfs_close(struct _reent *reentrancy, void *descriptor)
{
    return devoptab_cache_close(&devices[DEVICE_ROMFS], reentrancy, descriptor);
}

static ssize_t romfs_read(struct _reent *reentrancy, void *descriptor, char *buffer, size_t length)
{
    return devoptab_cache_read(&devices[DEVICE_ROMFS], reentrancy, descriptor, buffer, length);
}

static off_t romfs_seek(struct _reent *reentrancy, void *descriptor, off_t offset, int origin)
{
    return devoptab_cache_seek(&devices[DEVICE_ROMFS], reentrancy, descriptor, offset, origin);
}

static int romfs_fstat(struct _reent *reentrancy, void *descriptor, struct stat *info)
{
    return devoptab_cache_fstat(&devices[DEVICE_ROMFS], reentrancy, descriptor, info);
}

static int romfs_stat(struct _reent *reentrancy, const char *path, struct stat *info)
{
    return devoptab_cache_stat(&devices[DEVICE_ROMFS], reentrancy, path, info);
}

static int romfs_lstat(struct _reent *reentrancy, const char *path, struct stat *info)
{
    return devoptab_cache_lstat(&devices[DEVICE_ROMFS], reentrancy, path, info);
}

static int save_open(struct _reent *reentrancy, void *descriptor, const char *path, int flags, int mode)
{
    DevoptabOpenRequest request = {reentrancy, descriptor, path, flags, mode};
    return devoptab_cache_open(&devices[DEVICE_SAVE], &request);
}

static int save_close(struct _reent *reentrancy, void *descriptor)
{
    return devoptab_cache_close(&devices[DEVICE_SAVE], reentrancy, descriptor);
}

static ssize_t save_read(struct _reent *reentrancy, void *descriptor, char *buffer, size_t length)
{
    return devoptab_cache_read(&devices[DEVICE_SAVE], reentrancy, descriptor, buffer, length);
}

static off_t save_seek(struct _reent *reentrancy, void *descriptor, off_t offset, int origin)
{
    return devoptab_cache_seek(&devices[DEVICE_SAVE], reentrancy, descriptor, offset, origin);
}

static ssize_t save_write(struct _reent *reentrancy, void *descriptor, const char *buffer, size_t length)
{
    return devoptab_cache_write(&devices[DEVICE_SAVE], reentrancy, descriptor, buffer, length);
}

static int save_truncate(struct _reent *reentrancy, void *descriptor, off_t length)
{
    return devoptab_cache_truncate(&devices[DEVICE_SAVE], reentrancy, descriptor, length);
}

static int save_fsync(struct _reent *reentrancy, void *descriptor)
{
    return devoptab_cache_fsync(&devices[DEVICE_SAVE], reentrancy, descriptor);
}

static int save_fstat(struct _reent *reentrancy, void *descriptor, struct stat *info)
{
    return devoptab_cache_fstat(&devices[DEVICE_SAVE], reentrancy, descriptor, info);
}

static int save_stat(struct _reent *reentrancy, const char *path, struct stat *info)
{
    return devoptab_cache_stat(&devices[DEVICE_SAVE], reentrancy, path, info);
}

static int save_lstat(struct _reent *reentrancy, const char *path, struct stat *info)
{
    return devoptab_cache_lstat(&devices[DEVICE_SAVE], reentrancy, path, info);
}

static int save_mkdir(struct _reent *reentrancy, const char *path, int mode)
{
    return devoptab_cache_mkdir(&devices[DEVICE_SAVE], reentrancy, path, mode);
}

static int save_unlink(struct _reent *reentrancy, const char *path)
{
    return devoptab_cache_unlink(&devices[DEVICE_SAVE], reentrancy, path);
}

static int save_rmdir(struct _reent *reentrancy, const char *path)
{
    return devoptab_cache_rmdir(&devices[DEVICE_SAVE], reentrancy, path);
}

static int save_rename(struct _reent *reentrancy, const char *from, const char *to)
{
    return devoptab_cache_rename(&devices[DEVICE_SAVE], reentrancy, from, to);
}

static int save_utimes(struct _reent *reentrancy, const char *path, const struct timeval values[2])
{
    return devoptab_cache_utimes(&devices[DEVICE_SAVE], reentrancy, path, values);
}

static DIR_ITER *save_diropen(struct _reent *reentrancy, DIR_ITER *iterator, const char *path)
{
    return devoptab_cache_diropen(&devices[DEVICE_SAVE], reentrancy, iterator, path);
}

static void install_romfs_hooks(CachedDevice *device, const devoptab_t *native)
{
    device->hooks.open_r = romfs_open;
    device->hooks.close_r = romfs_close;
    device->hooks.read_r = romfs_read;
    device->hooks.seek_r = romfs_seek;
    device->hooks.write_r = NULL;
    device->hooks.fsync_r = NULL;
    device->hooks.ftruncate_r = NULL;
    device->hooks.utimes_r = NULL;
    device->hooks.unlink_r = NULL;
    device->hooks.mkdir_r = NULL;
    device->hooks.rmdir_r = NULL;
    device->hooks.rename_r = NULL;
    if (native->stat_r)
        device->hooks.stat_r = romfs_stat;
    if (native->lstat_r)
        device->hooks.lstat_r = romfs_lstat;
    if (native->fstat_r)
        device->hooks.fstat_r = romfs_fstat;
}

static void install_sdmc_hooks(CachedDevice *device, const devoptab_t *native)
{
    device->hooks.open_r = sdmc_open;
    device->hooks.close_r = sdmc_close;
    device->hooks.read_r = sdmc_read;
    device->hooks.seek_r = sdmc_seek;
    if (native->write_r)
        device->hooks.write_r = sdmc_write;
    if (native->diropen_r)
        device->hooks.diropen_r = sdmc_diropen;
    if (native->fsync_r)
        device->hooks.fsync_r = sdmc_fsync;
    if (native->ftruncate_r)
        device->hooks.ftruncate_r = sdmc_truncate;
    if (native->stat_r)
        device->hooks.stat_r = sdmc_stat;
    if (native->lstat_r)
        device->hooks.lstat_r = sdmc_lstat;
    if (native->fstat_r)
        device->hooks.fstat_r = sdmc_fstat;
    if (native->utimes_r)
        device->hooks.utimes_r = sdmc_utimes;
    if (native->unlink_r)
        device->hooks.unlink_r = sdmc_unlink;
    if (native->mkdir_r)
        device->hooks.mkdir_r = sdmc_mkdir;
    if (native->rmdir_r)
        device->hooks.rmdir_r = sdmc_rmdir;
    if (native->rename_r)
        device->hooks.rename_r = sdmc_rename;
}

static void install_save_hooks(CachedDevice *device, const devoptab_t *native)
{
    device->hooks.open_r = save_open;
    device->hooks.close_r = save_close;
    device->hooks.read_r = save_read;
    device->hooks.seek_r = save_seek;
    if (native->write_r)
        device->hooks.write_r = save_write;
    if (native->diropen_r)
        device->hooks.diropen_r = save_diropen;
    if (native->fsync_r)
        device->hooks.fsync_r = save_fsync;
    if (native->ftruncate_r)
        device->hooks.ftruncate_r = save_truncate;
    if (native->stat_r)
        device->hooks.stat_r = save_stat;
    if (native->lstat_r)
        device->hooks.lstat_r = save_lstat;
    if (native->fstat_r)
        device->hooks.fstat_r = save_fstat;
    if (native->utimes_r)
        device->hooks.utimes_r = save_utimes;
    if (native->unlink_r)
        device->hooks.unlink_r = save_unlink;
    if (native->mkdir_r)
        device->hooks.mkdir_r = save_mkdir;
    if (native->rmdir_r)
        device->hooks.rmdir_r = save_rmdir;
    if (native->rename_r)
        device->hooks.rename_r = save_rename;
}

static void install_device(size_t device_index)
{
    CachedDevice *device = &devices[device_index];
    int slot = FindDevice(device->prefix);
    if (device->installed || slot < 0)
        return;
    const devoptab_t *native = devoptab_list[slot];
    if (!native || !native->open_r || !native->close_r || !native->read_r || !native->seek_r)
        return;
    device->native = native;
    device->index = slot;
    device->hooks = *native;
    if (device_index == DEVICE_ROMFS)
        install_romfs_hooks(device, native);
    else if (device_index == DEVICE_SDMC)
        install_sdmc_hooks(device, native);
    else
        install_save_hooks(device, native);
    device->installed = true;
    devoptab_list[slot] = &device->hooks;
    char summary[160];
    format_device_summary(device, summary, sizeof(summary));
    fprintf(stderr, "%s\n", summary);
}

void file_system_install_device_caches(void)
{
    if (pthread_once(&device_locks_once, initialize_device_locks))
        abort();
    memory_switch_set_cache_reclaimer(file_system_reclaim_cache);
    for (size_t index = 0; index < DEVICE_COUNT; ++index)
        install_device(index);
}

void file_system_log_device_caches(RuntimeContext *runtime)
{
    for (size_t index = 0; index < DEVICE_COUNT; ++index) {
        if (!devices[index].installed)
            continue;
        char summary[160];
        format_device_summary(&devices[index], summary, sizeof(summary));
        (void)logging_write(runtime, summary);
    }
}

static void drop_device_write_windows(CachedDevice *device)
{
    for (size_t index = 0; index < DEVOPTAB_CURSOR_LOCKS; ++index) {
        WriteStripe *stripe = &device->write_stripes[index];
        devoptab_acquire_mutex(&stripe->mutex);
        while (stripe->writers) {
            CachedHandle *handle = stripe->writers;
            file_system_drop_window(&handle->window);
            devoptab_unregister_writer(device, stripe, handle);
        }
        devoptab_release_mutex(&stripe->mutex);
    }
}

static void restore_device(CachedDevice *device)
{
    if (!device->installed)
        return;
    if (!device->read_only) {
        struct _reent call = {.deviceData = device->native->deviceData};
        if (devoptab_flush_writes(device, &call, DEVOPTAB_PATH_BUCKETS, WRITE_FLUSH_DROP)) {
            fprintf(stderr, "[SDCACHE] %s shutdown flush failed (%d)\n", device->prefix, call._errno);
            drop_device_write_windows(device);
        }
    }
    if (devoptab_list[device->index] == &device->hooks)
        devoptab_list[device->index] = device->native;
    devoptab_acquire_mutex(&device->mutex);
    device->installed = false;
    for (size_t index = 0; index < device->handle_count; ++index)
        devoptab_discard_handle(&device->handles[index]);
    devoptab_changed_tree(device);
    memset(device->buckets, 0, sizeof(device->buckets));
    memset(device->opens, 0, sizeof(device->opens));
    device->holds_disabled = false;
    device->available = NULL;
    device->handle_count = 0;
    devoptab_release_mutex(&device->mutex);
}

void file_system_restore_device_caches(void)
{
    for (size_t index = 0; index < DEVICE_COUNT; ++index)
        restore_device(&devices[index]);
    memory_switch_set_cache_reclaimer(NULL);
    file_system_reclaim_cache();
    devoptab_pool_reset();
}
