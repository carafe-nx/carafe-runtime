#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iosupport.h>
#include <switch/runtime/devices/fs_dev.h>
#ifdef __NEWLIB__
#include <malloc.h>
#endif

#include "file_system_internal.h"
#include "logging.h"

enum {
    CHUNKS_PER_FILE = 8,
    MEBIBYTE = 1024 * 1024,
    MIN_CHUNKS = 32 * MEBIBYTE / FILE_SYSTEM_READ_BLOCK,
    MAX_CHUNKS = 192 * MEBIBYTE / FILE_SYSTEM_READ_BLOCK,
    FREE_HEAP_FLOOR = 512 * MEBIBYTE,
    HEAP_SHARE = 3,
    RESIZE_INTERVAL_SECONDS = 5,
    HANDLE_SLOTS = 1024,
    HANDLE_BUCKETS = 256,
    CURSOR_LOCKS = 64,
    STAT_SLOTS = 512,
    PATH_BUCKETS = 1024,
};

typedef struct ReadChunk {
    char *data;
    uint64_t owner;
    uint64_t generation;
    off_t offset;
    size_t size;
    unsigned borrowers;
} ReadChunk;

typedef struct CachedHandle {
    struct CachedHandle *next;
    void *descriptor;
    uint64_t serial;
    uint64_t rename_generation;
    unsigned path_bucket;
    ReadChunk *chunks[CHUNKS_PER_FILE];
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

typedef struct CachedDevice {
    int index;
    _Atomic(const devoptab_t *) native;
    _Atomic(void *) device_data;
    atomic_bool installed;
    devoptab_t hooks;
    pthread_mutex_t mutex;
    uint64_t tree;
    uint64_t serial;
    uint64_t generation;
    uint64_t rename_generation;
    uint64_t revision;
    uint64_t writes[PATH_BUCKETS];
    CachedHandle handles[HANDLE_SLOTS];
    CachedHandle *buckets[HANDLE_BUCKETS];
    CachedHandle *available;
    size_t handle_count;
    pthread_mutex_t cursor_mutex[CURSOR_LOCKS];
    DeviceStat stats[STAT_SLOTS];
} CachedDevice;

enum { SD_DEVICE, ROM_DEVICE, SAVE_DEVICE, DEVICE_COUNT };
static const char *const device_paths[DEVICE_COUNT] = {"sdmc:/", "romfs:/", "save:/"};
static CachedDevice devices[DEVICE_COUNT];
static pthread_once_t device_locks_once = PTHREAD_ONCE_INIT;
static ReadChunk pool[MAX_CHUNKS];
static size_t pool_limit = MIN_CHUNKS;
static size_t next_chunk;
static pthread_mutex_t pool_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t loading_bytes_read;
static const char cache_summary[] = "[SDCACHE] %s read/stat cache: 128 KB chunks, 8 per file, 32 to 192 MB shared";

static void acquire(pthread_mutex_t *mutex)
{
    if (pthread_mutex_lock(mutex))
        abort();
}

static void release(pthread_mutex_t *mutex)
{
    if (pthread_mutex_unlock(mutex))
        abort();
}

static void initialize_device_locks(void)
{
    for (size_t index = 0; index < DEVICE_COUNT; ++index) {
        CachedDevice *device = &devices[index];
        if (pthread_mutex_init(&device->mutex, NULL))
            abort();
        for (size_t slot = 0; slot < CURSOR_LOCKS; ++slot)
            if (pthread_mutex_init(&device->cursor_mutex[slot], NULL))
                abort();
    }
}

static CachedDevice *calling_device(struct _reent *reentrancy)
{
    for (size_t index = 0; index < DEVICE_COUNT; ++index) {
        CachedDevice *device = &devices[index];
        if (atomic_load_explicit(&device->device_data, memory_order_relaxed) == reentrancy->deviceData && device->native)
            return device;
    }
    abort();
}

static size_t descriptor_hash(void *descriptor)
{
    uintptr_t hash = (uintptr_t)descriptor / sizeof(void *);
    return hash ^ (hash / HANDLE_SLOTS);
}

static CachedHandle **handle_slot(CachedDevice *device, void *descriptor)
{
    CachedHandle **slot = &device->buckets[descriptor_hash(descriptor) % HANDLE_BUCKETS];
    while (*slot && (*slot)->descriptor != descriptor)
        slot = &(*slot)->next;
    return slot;
}

static pthread_mutex_t *cursor_mutex(CachedDevice *device, void *descriptor)
{
    return &device->cursor_mutex[descriptor_hash(descriptor) % CURSOR_LOCKS];
}

static void resize_pool(void)
{
#ifdef __NEWLIB__
    static time_t next_check;
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) || now.tv_sec < next_check)
        return;
    next_check = now.tv_sec + RESIZE_INTERVAL_SECONDS;
    extern char *fake_heap_start, *fake_heap_end;
    struct mallinfo heap = mallinfo();
    size_t arena = (size_t)heap.arena;
    size_t total = (uintptr_t)fake_heap_end - (uintptr_t)fake_heap_start;
    size_t room = (size_t)heap.fordblks + (total > arena ? total - arena : 0);
    for (size_t index = 0; index < MAX_CHUNKS; ++index)
        if (pool[index].data)
            room += FILE_SYSTEM_READ_BLOCK;
    size_t target = room > FREE_HEAP_FLOOR ? (room - FREE_HEAP_FLOOR) / HEAP_SHARE / FILE_SYSTEM_READ_BLOCK : 0;
    pool_limit = target < MIN_CHUNKS ? MIN_CHUNKS : target > MAX_CHUNKS ? MAX_CHUNKS : target;
    for (size_t index = pool_limit; index < MAX_CHUNKS; ++index) {
        if (!pool[index].borrowers && pool[index].data) {
            free(pool[index].data);
            pool[index] = (ReadChunk){0};
        }
    }
#endif
}

static ReadChunk *reserve_chunk(ReadChunk *previous, uint64_t owner)
{
    resize_pool();
    ReadChunk *chunk = previous;
    if (!chunk || chunk >= pool + pool_limit || chunk->borrowers || chunk->owner != owner) {
        size_t examined = 0;
        do {
            next_chunk %= pool_limit;
            chunk = &pool[next_chunk++];
            if (++examined == pool_limit && chunk->borrowers)
                return NULL;
        } while (chunk->borrowers);
    }
    if (!chunk->data)
        chunk->data = malloc(FILE_SYSTEM_READ_BLOCK);
    chunk->owner = 0;
    return chunk->data ? chunk : NULL;
}

static unsigned path_bucket(const char *path)
{
    const char *leaf = strrchr(path, '/');
    if (!leaf || !leaf[1] || strchr(leaf + 1, '~') || !strcmp(leaf + 1, ".") || !strcmp(leaf + 1, ".."))
        return PATH_BUCKETS;
    return file_system_utf8_case_hash(leaf + 1, UINT32_C(2166136261)) % PATH_BUCKETS;
}

static void discard_handle(CachedHandle *handle)
{
    if (!handle->descriptor)
        return;
    acquire(&pool_mutex);
    for (size_t index = 0; index < CHUNKS_PER_FILE; ++index) {
        ReadChunk *chunk = handle->chunks[index];
        if (chunk && chunk->owner == handle->serial) {
            chunk->owner = 0;
            if (!chunk->borrowers) {
                free(chunk->data);
                *chunk = (ReadChunk){0};
            }
        }
    }
    handle->descriptor = NULL;
    release(&pool_mutex);
}

static uint64_t data_generation(CachedDevice *device, unsigned bucket)
{
    if (bucket == PATH_BUCKETS)
        return device->revision;
    return device->writes[bucket] > device->generation ? device->writes[bucket] : device->generation;
}

static void changed_file(CachedDevice *device, unsigned bucket)
{
    uint64_t revision = __atomic_add_fetch(&device->revision, 1, __ATOMIC_RELAXED);
    if (bucket < PATH_BUCKETS)
        device->writes[bucket] = revision;
    else
        device->generation = revision;
}

static void changed_tree(CachedDevice *device)
{
    __atomic_add_fetch(&device->tree, 1, __ATOMIC_RELAXED);
    changed_file(device, PATH_BUCKETS);
}

uint64_t file_system_sd_tree_generation(void)
{
    return __atomic_load_n(&devices[SD_DEVICE].tree, __ATOMIC_RELAXED);
}

uint64_t file_system_sd_data_generation(void)
{
    return __atomic_load_n(&devices[SD_DEVICE].revision, __ATOMIC_RELAXED);
}

uint64_t file_system_device_bytes_read(void)
{
    return __atomic_load_n(&loading_bytes_read, __ATOMIC_RELAXED);
}

static int cached_open(struct _reent *reentrancy, void *descriptor, const char *path, int flags, int mode)
{
    CachedDevice *device = calling_device(reentrancy);
    acquire(&device->mutex);
    int result = device->native->open_r(reentrancy, descriptor, path, flags, mode);
    if (result >= 0) {
        unsigned bucket = path_bucket(path);
        if (flags & O_CREAT)
            changed_tree(device);
        else if (flags & O_TRUNC)
            changed_file(device, bucket);
        CachedHandle *handle = device->available;
        if (handle)
            device->available = handle->next;
        else if (device->handle_count < HANDLE_SLOTS)
            handle = &device->handles[device->handle_count++];
        if (handle) {
            CachedHandle **head = &device->buckets[descriptor_hash(descriptor) % HANDLE_BUCKETS];
            *handle = (CachedHandle){.next = *head, .descriptor = descriptor, .path_bucket = bucket,
                .rename_generation = device->rename_generation,
                .serial = ++device->serial * DEVICE_COUNT + (size_t)(device - devices)};
            *head = handle;
        }
    }
    release(&device->mutex);
    return result;
}

static int cached_close(struct _reent *reentrancy, void *descriptor)
{
    CachedDevice *device = calling_device(reentrancy);
    pthread_mutex_t *cursor = cursor_mutex(device, descriptor);
    acquire(cursor);
    acquire(&device->mutex);
    CachedHandle **slot = handle_slot(device, descriptor);
    if (*slot) {
        CachedHandle *handle = *slot;
        *slot = handle->next;
        discard_handle(handle);
        handle->next = device->available;
        device->available = handle;
    }
    release(&device->mutex);
    int result = device->native->close_r(reentrancy, descriptor);
    release(cursor);
    return result;
}

typedef struct ReadSlice {
    ReadChunk *chunk;
    size_t offset;
    size_t size;
} ReadSlice;

static ReadChunk *borrow_chunk(CachedDevice *device, struct _reent *reentrancy, CachedHandle *handle,
                               off_t aligned, uint64_t generation)
{
    size_t slot = (size_t)(aligned / FILE_SYSTEM_READ_BLOCK) % CHUNKS_PER_FILE;
    ReadChunk *chunk = handle->chunks[slot];
    acquire(&pool_mutex);
    if (chunk && chunk->owner == handle->serial && chunk->offset == aligned && chunk->generation == generation) {
        ++chunk->borrowers;
        release(&pool_mutex);
        return chunk;
    }
    chunk = reserve_chunk(chunk, handle->serial);
    if (chunk)
        ++chunk->borrowers;
    release(&pool_mutex);
    if (!chunk)
        return NULL;
    ssize_t count = -1;
    if (device->native->seek_r(reentrancy, handle->descriptor, aligned, SEEK_SET) >= 0)
        count = device->native->read_r(reentrancy, handle->descriptor, chunk->data, FILE_SYSTEM_READ_BLOCK);
    acquire(&pool_mutex);
    if (count < 0) {
        --chunk->borrowers;
        release(&pool_mutex);
        return NULL;
    }
    handle->chunks[slot] = chunk;
    chunk->owner = handle->serial;
    chunk->offset = aligned;
    chunk->size = (size_t)count;
    chunk->generation = generation;
    release(&pool_mutex);
    return chunk;
}

static ssize_t collect_read(CachedDevice *device, struct _reent *reentrancy, CachedHandle *handle,
                            off_t start, size_t length, ReadSlice *slices, size_t *slice_count)
{
    unsigned bucket = handle->rename_generation == device->rename_generation ? handle->path_bucket : PATH_BUCKETS;
    uint64_t generation = data_generation(device, bucket);
    size_t total = 0;
    while (total < length) {
        off_t position = start + (off_t)total;
        off_t aligned = position - position % FILE_SYSTEM_READ_BLOCK;
        size_t offset = (size_t)(position - aligned);
        ReadChunk *chunk = borrow_chunk(device, reentrancy, handle, aligned, generation);
        if (!chunk)
            break;
        if (offset && offset >= chunk->size) {
            acquire(&pool_mutex);
            --chunk->borrowers;
            release(&pool_mutex);
            break;
        }
        size_t count = chunk->size - offset;
        if (count > length - total)
            count = length - total;
        slices[(*slice_count)++] = (ReadSlice){chunk, offset, count};
        total += count;
        if (chunk->size < FILE_SYSTEM_READ_BLOCK)
            break;
    }
    if (device->native->seek_r(reentrancy, handle->descriptor, start + (off_t)total, SEEK_SET) < 0)
        return -1;
    return (ssize_t)total;
}

static ssize_t cached_read(struct _reent *reentrancy, void *descriptor, char *buffer, size_t length)
{
    CachedDevice *device = calling_device(reentrancy);
    ReadSlice slices[1 + FILE_SYSTEM_DIRECT_IO / FILE_SYSTEM_READ_BLOCK];
    size_t slice_count = 0;
    pthread_mutex_t *cursor = cursor_mutex(device, descriptor);
    acquire(cursor);
    acquire(&device->mutex);
    CachedHandle *handle = *handle_slot(device, descriptor);
    off_t start = -1;
    if (handle && length && length < FILE_SYSTEM_DIRECT_IO)
        start = device->native->seek_r(reentrancy, descriptor, 0, SEEK_CUR);
    ssize_t count = 0;
    if (start >= 0 && (uint64_t)start <= INT64_MAX - length)
        count = collect_read(device, reentrancy, handle, start, length, slices, &slice_count);
    release(&device->mutex);
    if (!slice_count && !count)
        count = device->native->read_r(reentrancy, descriptor, buffer, length);
    release(cursor);
    if (count > 0) {
        for (size_t index = 0; index < slice_count; ++index) {
            ReadSlice slice = slices[index];
            memcpy(buffer, slice.chunk->data + slice.offset, slice.size);
            buffer += slice.size;
        }
        __atomic_add_fetch(&loading_bytes_read, (uint64_t)count, __ATOMIC_RELAXED);
    }
    if (slice_count) {
        acquire(&pool_mutex);
        for (size_t index = 0; index < slice_count; ++index) {
            ReadChunk *chunk = slices[index].chunk;
            if (!--chunk->borrowers && !chunk->owner) {
                free(chunk->data);
                *chunk = (ReadChunk){0};
            }
        }
        release(&pool_mutex);
    }
    return count;
}

static off_t cached_seek(struct _reent *reentrancy, void *descriptor, off_t offset, int origin)
{
    CachedDevice *device = calling_device(reentrancy);
    pthread_mutex_t *cursor = cursor_mutex(device, descriptor);
    acquire(cursor);
    off_t result = device->native->seek_r(reentrancy, descriptor, offset, origin);
    release(cursor);
    return result;
}

static unsigned handle_bucket(CachedDevice *device, const CachedHandle *handle)
{
    if (!handle || handle->rename_generation != device->rename_generation)
        return PATH_BUCKETS;
    return handle->path_bucket;
}

static ssize_t cached_write(struct _reent *reentrancy, void *descriptor, const char *buffer, size_t length)
{
    CachedDevice *device = calling_device(reentrancy);
    pthread_mutex_t *cursor = cursor_mutex(device, descriptor);
    acquire(cursor);
    ssize_t result = device->native->write_r(reentrancy, descriptor, buffer, length);
    if (result > 0) {
        acquire(&device->mutex);
        changed_file(device, handle_bucket(device, *handle_slot(device, descriptor)));
        release(&device->mutex);
    }
    release(cursor);
    return result;
}

static int cached_truncate(struct _reent *reentrancy, void *descriptor, off_t length)
{
    CachedDevice *device = calling_device(reentrancy);
    acquire(&device->mutex);
    int result = device->native->ftruncate_r(reentrancy, descriptor, length);
    if (!result)
        changed_file(device, handle_bucket(device, *handle_slot(device, descriptor)));
    release(&device->mutex);
    return result;
}

static int cached_fstat(struct _reent *reentrancy, void *descriptor, struct stat *info)
{
    CachedDevice *device = calling_device(reentrancy);
    acquire(&device->mutex);
    CachedHandle *handle = *handle_slot(device, descriptor);
    uint64_t generation = data_generation(device, handle_bucket(device, handle));
    int result = 0;
    if (handle && handle->has_stat && handle->stat_generation == generation) {
        *info = handle->information;
    } else {
        result = device->native->fstat_r(reentrancy, descriptor, info);
        if (!result && handle) {
            handle->information = *info;
            handle->stat_generation = generation;
            handle->has_stat = true;
        }
    }
    release(&device->mutex);
    return result;
}

static int query_stat(struct _reent *reentrancy, const char *path, struct stat *info, bool no_follow)
{
    CachedDevice *device = calling_device(reentrancy);
    int (*query)(struct _reent *, const char *, struct stat *) = no_follow ? device->native->lstat_r : device->native->stat_r;
    size_t length = strlen(path);
    const char *root = device_paths[device - devices];
    if (strncmp(path, root, strlen(root)) || length >= FS_MAX_PATH)
        return query(reentrancy, path, info);
    DeviceStat *entry = &device->stats[file_system_utf8_case_hash(path, UINT32_C(2166136261)) % STAT_SLOTS];
    acquire(&device->mutex);
    uint64_t generation = data_generation(device, path_bucket(path));
    int result = 0;
    if (entry->tree == device->tree && entry->generation == generation && entry->no_follow == no_follow &&
        !strcmp(entry->path, path)) {
        if (entry->error) {
            reentrancy->_errno = entry->error;
            result = -1;
        } else {
            *info = entry->information;
        }
    } else {
        result = query(reentrancy, path, info);
        if (!result || reentrancy->_errno == ENOENT) {
            memcpy(entry->path, path, length + 1);
            entry->generation = generation;
            entry->tree = device->tree;
            entry->no_follow = no_follow;
            entry->error = result ? reentrancy->_errno : 0;
            if (!result)
                entry->information = *info;
        }
    }
    release(&device->mutex);
    return result;
}

static int cached_stat(struct _reent *reentrancy, const char *path, struct stat *info)
{
    return query_stat(reentrancy, path, info, false);
}

static int cached_lstat(struct _reent *reentrancy, const char *path, struct stat *info)
{
    return query_stat(reentrancy, path, info, true);
}

static int finish_mutation(CachedDevice *device, int result)
{
    if (!result) {
        acquire(&device->mutex);
        changed_tree(device);
        release(&device->mutex);
    }
    return result;
}

static int cached_mkdir(struct _reent *reentrancy, const char *path, int mode)
{
    CachedDevice *device = calling_device(reentrancy);
    return finish_mutation(device, device->native->mkdir_r(reentrancy, path, mode));
}

static int cached_unlink(struct _reent *reentrancy, const char *path)
{
    CachedDevice *device = calling_device(reentrancy);
    return finish_mutation(device, device->native->unlink_r(reentrancy, path));
}

static int cached_rmdir(struct _reent *reentrancy, const char *path)
{
    CachedDevice *device = calling_device(reentrancy);
    return finish_mutation(device, device->native->rmdir_r(reentrancy, path));
}

static int cached_rename(struct _reent *reentrancy, const char *from, const char *to)
{
    CachedDevice *device = calling_device(reentrancy);
    int result = device->native->rename_r(reentrancy, from, to);
    if (!result) {
        acquire(&device->mutex);
        ++device->rename_generation;
        changed_tree(device);
        release(&device->mutex);
    }
    return result;
}

static int cached_utimes(struct _reent *reentrancy, const char *path, const struct timeval values[2])
{
    CachedDevice *device = calling_device(reentrancy);
    acquire(&device->mutex);
    int result = device->native->utimes_r(reentrancy, path, values);
    if (!result)
        changed_file(device, path_bucket(path));
    release(&device->mutex);
    return result;
}

void file_system_install_device_caches(void)
{
    if (pthread_once(&device_locks_once, initialize_device_locks))
        abort();
    for (size_t index = 0; index < DEVICE_COUNT; ++index) {
        CachedDevice *device = &devices[index];
        int slot = FindDevice(device_paths[index]);
        if (device->installed || slot < 0)
            continue;
        const devoptab_t *native = devoptab_list[slot];
        if (!native || !native->open_r || !native->close_r || !native->read_r || !native->seek_r)
            continue;
        device->device_data = native->deviceData;
        device->native = native;
        device->index = slot;
        device->hooks = *native;
        device->hooks.open_r = cached_open;
        device->hooks.close_r = cached_close;
        device->hooks.read_r = cached_read;
        device->hooks.seek_r = cached_seek;
        if (native->write_r)
            device->hooks.write_r = cached_write;
        if (native->ftruncate_r)
            device->hooks.ftruncate_r = cached_truncate;
        if (native->stat_r)
            device->hooks.stat_r = cached_stat;
        if (native->lstat_r)
            device->hooks.lstat_r = cached_lstat;
        if (native->fstat_r)
            device->hooks.fstat_r = cached_fstat;
        if (native->utimes_r)
            device->hooks.utimes_r = cached_utimes;
        if (native->unlink_r)
            device->hooks.unlink_r = cached_unlink;
        if (native->mkdir_r)
            device->hooks.mkdir_r = cached_mkdir;
        if (native->rmdir_r)
            device->hooks.rmdir_r = cached_rmdir;
        if (native->rename_r)
            device->hooks.rename_r = cached_rename;
        device->installed = true;
        devoptab_list[slot] = &device->hooks;
        fprintf(stderr, cache_summary, device_paths[index]);
        fputc('\n', stderr);
    }
}

void file_system_log_device_caches(RuntimeContext *runtime)
{
    for (size_t index = 0; index < DEVICE_COUNT; ++index) {
        if (devices[index].installed) {
            char line[sizeof(cache_summary) + sizeof("romfs:/")];
            snprintf(line, sizeof(line), cache_summary, device_paths[index]);
            (void)logging_write(runtime, line);
        }
    }
}

void file_system_restore_device_caches(void)
{
    for (size_t index = 0; index < DEVICE_COUNT; ++index) {
        CachedDevice *device = &devices[index];
        if (!device->installed)
            continue;
        if (devoptab_list[device->index] == &device->hooks)
            devoptab_list[device->index] = device->native;
        acquire(&device->mutex);
        device->installed = false;
        changed_tree(device);
        memset(device->buckets, 0, sizeof(device->buckets));
        device->available = NULL;
        device->handle_count = 0;
        release(&device->mutex);
    }
    acquire(&pool_mutex);
    for (size_t index = 0; index < MAX_CHUNKS; ++index) {
        pool[index].owner = 0;
        if (!pool[index].borrowers) {
            free(pool[index].data);
            pool[index] = (ReadChunk){0};
        }
    }
    release(&pool_mutex);
}
