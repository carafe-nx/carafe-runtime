#ifndef CARAFE_DEVOPTAB_CACHE_INTERNAL_H
#define CARAFE_DEVOPTAB_CACHE_INTERNAL_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <switch/runtime/devices/fs_dev.h>

#include "file_system_internal.h"
#include "sd_write_window.h"

enum {
    DEVOPTAB_CHUNKS_PER_FILE = 8,
    DEVOPTAB_DIRECT_READ_BYTES = 64 * 1024,
    DEVOPTAB_HIT_STACK_BYTES = 4096,
    DEVOPTAB_MEBIBYTE = 1024 * 1024,
    DEVOPTAB_POOL_MIN_CHUNKS = 32 * DEVOPTAB_MEBIBYTE / FILE_SYSTEM_READ_BLOCK,
    DEVOPTAB_POOL_MAX_CHUNKS = 192 * DEVOPTAB_MEBIBYTE / FILE_SYSTEM_READ_BLOCK,
    DEVOPTAB_POOL_FREE_FLOOR_MB = 512,
    DEVOPTAB_POOL_FREE_SHARE = 3,
    DEVOPTAB_POOL_RESIZE_STEP_CHUNKS = 16 * DEVOPTAB_MEBIBYTE / FILE_SYSTEM_READ_BLOCK,
    DEVOPTAB_HANDLE_SLOTS = 1024,
    DEVOPTAB_HANDLE_BUCKETS = 256,
    DEVOPTAB_CURSOR_LOCKS = 64,
    DEVOPTAB_STAT_SLOTS = 512,
    DEVOPTAB_PATH_BUCKETS = 1024,
    DEVOPTAB_FNV_OFFSET_BASIS = UINT32_C(2166136261),
};

typedef enum DeviceSlot {
    DEVICE_SDMC,
    DEVICE_ROMFS,
    DEVICE_SAVE,
    DEVICE_COUNT
} DeviceSlot;

typedef enum WriteFlushPolicy {
    WRITE_FLUSH_KEEP,
    WRITE_FLUSH_DROP,
    WRITE_FLUSH_WAIT_DROP,
} WriteFlushPolicy;

typedef struct ReadChunk {
    char *data;
    struct ReadChunk **slot;
    uint64_t generation;
    struct ReadChunk *newer;
    struct ReadChunk *older;
    uint64_t epoch;
    off_t offset;
    size_t size;
    unsigned borrowers;
} ReadChunk;

typedef struct CachedHandle {
    struct CachedHandle *next;
    void *descriptor;
    uint64_t rename_generation;
    unsigned path_bucket;
    ReadChunk *chunks[DEVOPTAB_CHUNKS_PER_FILE];
    uint64_t chunk_used_at[DEVOPTAB_CHUNKS_PER_FILE];
    uint64_t chunk_clock;
    off_t position;
    bool position_known;
    bool position_synced;
    SdWriteWindow window;
    struct CachedHandle *next_writer;
    bool bufferable;
    bool has_stat;
    uint64_t stat_generation;
    struct stat information;
} CachedHandle;

typedef struct DeviceStat {
    char path[FS_MAX_PATH];
    uint64_t generation;
    uint64_t tree;
    bool no_follow;
    int error;
    struct stat information;
} DeviceStat;

typedef struct WriteStripe {
    pthread_mutex_t mutex;
    atomic_bool active;
    CachedHandle *writers;
} WriteStripe;

typedef struct CachedDevice {
    const char *prefix;
    size_t prefix_length;
    bool read_only;
    int index;
    _Atomic(const devoptab_t *) native;
    atomic_bool installed;
    devoptab_t hooks;
    pthread_mutex_t mutex;
    uint64_t tree;
    uint64_t generation;
    uint64_t rename_generation;
    uint64_t revision;
    uint64_t writes[DEVOPTAB_PATH_BUCKETS];
    unsigned opens[DEVOPTAB_PATH_BUCKETS + 1];
    bool holds_disabled;
    unsigned renames_in_progress;
    CachedHandle handles[DEVOPTAB_HANDLE_SLOTS];
    CachedHandle *buckets[DEVOPTAB_HANDLE_BUCKETS];
    CachedHandle *available;
    size_t handle_count;
    pthread_mutex_t cursor_mutex[DEVOPTAB_CURSOR_LOCKS];
    WriteStripe write_stripes[DEVOPTAB_CURSOR_LOCKS];
    atomic_uint active_write_windows;
    DeviceStat stats[DEVOPTAB_STAT_SLOTS];
} CachedDevice;

typedef struct DevoptabOpenRequest {
    struct _reent *reentrancy;
    void *descriptor;
    const char *path;
    int flags;
    int mode;
} DevoptabOpenRequest;

void devoptab_acquire_mutex(pthread_mutex_t *mutex);
void devoptab_release_mutex(pthread_mutex_t *mutex);

uint64_t devoptab_pool_current_epoch(void);
size_t devoptab_pool_current_max(void);
void devoptab_pool_lock(void);
void devoptab_pool_unlock(void);
void devoptab_pool_resize(void);
ReadChunk *devoptab_pool_reserve_chunk(ReadChunk **slot);
void devoptab_pool_pin_chunk(ReadChunk *chunk);
void devoptab_pool_return_chunk(ReadChunk *chunk);
void devoptab_pool_touch_chunk(ReadChunk *chunk);
void devoptab_pool_detach_chunk(ReadChunk *chunk);
void devoptab_pool_discard_handle_chunks(CachedHandle *handle);
void devoptab_pool_record_bytes_read(uint64_t bytes);
void devoptab_pool_reset(void);

int devoptab_sync_handle_position(CachedDevice *device, struct _reent *reentrancy, CachedHandle *handle);
ssize_t devoptab_cache_read(CachedDevice *device, struct _reent *reentrancy, void *descriptor, char *buffer,
                            size_t length);

CachedHandle **devoptab_handle_slot(CachedDevice *device, void *descriptor);
pthread_mutex_t *devoptab_cursor_mutex(CachedDevice *device, void *descriptor);
unsigned devoptab_path_bucket(const char *path);
unsigned devoptab_handle_bucket(CachedDevice *device, const CachedHandle *handle);
uint64_t devoptab_data_generation(CachedDevice *device, unsigned bucket);
uint64_t devoptab_data_generation_atomic(CachedDevice *device, unsigned bucket);
void devoptab_changed_file(CachedDevice *device, unsigned bucket);
void devoptab_changed_tree(CachedDevice *device);
void devoptab_unregister_writer(CachedDevice *device, WriteStripe *stripe, CachedHandle *handle);
int devoptab_flush_writes(CachedDevice *device, struct _reent *call, unsigned bucket, WriteFlushPolicy policy);
void devoptab_discard_handle(CachedHandle *handle);

int devoptab_cache_open(CachedDevice *device, const DevoptabOpenRequest *request);
int devoptab_cache_close(CachedDevice *device, struct _reent *reentrancy, void *descriptor);
off_t devoptab_cache_seek(CachedDevice *device, struct _reent *reentrancy, void *descriptor, off_t offset, int origin);
ssize_t devoptab_cache_write(CachedDevice *device, struct _reent *reentrancy, void *descriptor, const char *buffer,
                             size_t length);
int devoptab_cache_truncate(CachedDevice *device, struct _reent *reentrancy, void *descriptor, off_t length);
int devoptab_cache_fsync(CachedDevice *device, struct _reent *reentrancy, void *descriptor);
int devoptab_cache_fstat(CachedDevice *device, struct _reent *reentrancy, void *descriptor, struct stat *info);

int devoptab_cache_stat(CachedDevice *device, struct _reent *reentrancy, const char *path, struct stat *info);
int devoptab_cache_lstat(CachedDevice *device, struct _reent *reentrancy, const char *path, struct stat *info);
int devoptab_cache_mkdir(CachedDevice *device, struct _reent *reentrancy, const char *path, int mode);
int devoptab_cache_unlink(CachedDevice *device, struct _reent *reentrancy, const char *path);
int devoptab_cache_rmdir(CachedDevice *device, struct _reent *reentrancy, const char *path);
int devoptab_cache_rename(CachedDevice *device, struct _reent *reentrancy, const char *from, const char *to);
int devoptab_cache_utimes(CachedDevice *device, struct _reent *reentrancy, const char *path,
                          const struct timeval values[2]);
DIR_ITER *devoptab_cache_diropen(CachedDevice *device, struct _reent *reentrancy, DIR_ITER *iterator,
                                  const char *path);

CachedDevice *devoptab_get_device(DeviceSlot slot);

#endif
