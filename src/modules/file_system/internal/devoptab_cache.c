#include <fcntl.h>
#include <limits.h>
#include <malloc.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iosupport.h>
#include <switch/arm/counter.h>
#include <switch/runtime/devices/fs_dev.h>

#include "file_system_internal.h"
#include "sd_write_window.h"
#include "logging.h"
#include "memory.h"

enum {
    CHUNKS_PER_FILE = 8,
    MEBIBYTE = 1024 * 1024,
    POOL_MIN_CHUNKS = 32 * MEBIBYTE / FILE_SYSTEM_READ_BLOCK,
    POOL_MAX_CHUNKS = 192 * MEBIBYTE / FILE_SYSTEM_READ_BLOCK,
    POOL_FREE_FLOOR_MB = 512,
    POOL_FREE_SHARE = 3,
    POOL_RESIZE_STEP_CHUNKS = 16 * MEBIBYTE / FILE_SYSTEM_READ_BLOCK,
    HANDLE_SLOTS = 1024,
    HANDLE_BUCKETS = 256,
    CURSOR_LOCKS = 64,
    STAT_SLOTS = 512,
    PATH_BUCKETS = 1024,
};

static const uint64_t POOL_RESIZE_INTERVAL_NS = UINT64_C(5000000000);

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
    ReadChunk *chunks[CHUNKS_PER_FILE];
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

typedef struct CachedDevice {
    int index;
    _Atomic(const devoptab_t *) native;
    atomic_bool installed;
    devoptab_t hooks;
    pthread_mutex_t mutex;
    uint64_t tree;
    uint64_t generation;
    uint64_t rename_generation;
    uint64_t revision;
    uint64_t writes[PATH_BUCKETS];
    unsigned opens[PATH_BUCKETS + 1];
    bool holds_disabled;
    unsigned renames_in_progress;
    CachedHandle handles[HANDLE_SLOTS];
    CachedHandle *buckets[HANDLE_BUCKETS];
    CachedHandle *available;
    size_t handle_count;
    pthread_mutex_t cursor_mutex[CURSOR_LOCKS];
    DeviceStat stats[STAT_SLOTS];
} CachedDevice;

typedef struct WriteStripe {
    pthread_mutex_t mutex;
    atomic_bool active;
    CachedHandle *writers;
} WriteStripe;

static WriteStripe write_stripes[CURSOR_LOCKS];
static atomic_uint active_write_windows;
static CachedDevice sd_device;
static pthread_once_t device_locks_once = PTHREAD_ONCE_INIT;
static ReadChunk pool[POOL_MAX_CHUNKS];
static size_t pool_used;
static atomic_size_t pool_max = POOL_MIN_CHUNKS;
static atomic_uint_fast64_t pool_settled_at;
static uint64_t pool_epoch;
static ReadChunk *oldest_chunk, *newest_chunk, *free_chunks;
static size_t pool_slots;
static pthread_mutex_t pool_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t loading_bytes_read;
static const char cache_summary[] = "[SDCACHE] sdmc:/ read/stat cache: 128 KiB chunks, 8 per file, 32 to 192 MiB";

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
    if (pthread_mutex_init(&sd_device.mutex, NULL))
        abort();
    for (size_t slot = 0; slot < CURSOR_LOCKS; ++slot)
        if (pthread_mutex_init(&sd_device.cursor_mutex[slot], NULL) || pthread_mutex_init(&write_stripes[slot].mutex, NULL))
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

static void unlink_idle(ReadChunk *chunk)
{
    if (chunk->older)
        chunk->older->newer = chunk->newer;
    else
        oldest_chunk = chunk->newer;
    if (chunk->newer)
        chunk->newer->older = chunk->older;
    else
        newest_chunk = chunk->older;
}

static void detach_chunk(ReadChunk *chunk)
{
    if (chunk->slot) {
        *chunk->slot = NULL;
        chunk->slot = NULL;
    }
}

static void free_chunk(ReadChunk *chunk)
{
    detach_chunk(chunk);
    free(chunk->data);
    *chunk = (ReadChunk){.newer = free_chunks};
    free_chunks = chunk;
    --pool_used;
}

static void discard_chunk(ReadChunk *chunk)
{
    detach_chunk(chunk);
    if (!chunk->borrowers) {
        unlink_idle(chunk);
        free_chunk(chunk);
    }
}

static void pin_chunk(ReadChunk *chunk)
{
    if (!chunk->borrowers++)
        unlink_idle(chunk);
}

static void return_chunk(ReadChunk *chunk)
{
    if (--chunk->borrowers)
        return;
    if (!chunk->slot || chunk->epoch != pool_epoch || pool_used > pool_max) {
        free_chunk(chunk);
        return;
    }
    chunk->older = newest_chunk;
    chunk->newer = NULL;
    if (newest_chunk)
        newest_chunk->newer = chunk;
    else
        oldest_chunk = chunk;
    newest_chunk = chunk;
}

static void trim_pool(void)
{
    while (oldest_chunk && pool_used > pool_max)
        discard_chunk(oldest_chunk);
}

static size_t available_heap_mebibytes(void)
{
    extern char *fake_heap_start, *fake_heap_end;
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
    struct mallinfo2 heap = mallinfo2();
#else
    struct mallinfo heap = mallinfo();
#endif
    uint64_t heap_size = fake_heap_end > fake_heap_start ? (uint64_t)(uintptr_t)(fake_heap_end - fake_heap_start) : 0;
    uint64_t arena = (uint64_t)(size_t)heap.arena;
    uint64_t fordblks = (uint64_t)(size_t)heap.fordblks;
    uint64_t free_bytes = fordblks + (heap_size > arena ? heap_size - arena : 0);
    return (size_t)(free_bytes >> 20);
}

static size_t compute_pool_target(size_t used)
{
    uint64_t free_mb = available_heap_mebibytes();
    uint64_t room = free_mb + (((uint64_t)used * FILE_SYSTEM_READ_BLOCK) >> 20);
    if (room <= POOL_FREE_FLOOR_MB)
        return POOL_MIN_CHUNKS;
    uint64_t chunks = (room - POOL_FREE_FLOOR_MB) / POOL_FREE_SHARE * (MEBIBYTE / FILE_SYSTEM_READ_BLOCK);
    if (chunks < POOL_MIN_CHUNKS)
        return POOL_MIN_CHUNKS;
    if (chunks > POOL_MAX_CHUNKS)
        return POOL_MAX_CHUNKS;
    return (size_t)chunks;
}

static void resize_pool(void)
{
    uint64_t now = armGetSystemTick();
    uint64_t settled_at = atomic_load_explicit(&pool_settled_at, memory_order_relaxed);
    if (settled_at && (now <= settled_at || armTicksToNs(now - settled_at) < POOL_RESIZE_INTERVAL_NS))
        return;
    acquire(&pool_mutex);
    if (pool_settled_at != settled_at) {
        release(&pool_mutex);
        return;
    }
    pool_settled_at = now;
    size_t used = pool_used;
    uint64_t epoch = pool_epoch;
    release(&pool_mutex);
    size_t target = compute_pool_target(used);
    acquire(&pool_mutex);
    if (pool_settled_at != now || epoch != pool_epoch) {
        release(&pool_mutex);
        return;
    }
    size_t current = atomic_load_explicit(&pool_max, memory_order_relaxed);
    size_t delta = target > current ? target - current : current - target;
    if (delta >= POOL_RESIZE_STEP_CHUNKS) {
        atomic_store_explicit(&pool_max, target, memory_order_relaxed);
        trim_pool();
    }
    release(&pool_mutex);
}

size_t file_system_reclaim_cache(void)
{
    acquire(&pool_mutex);
    ++pool_epoch;
    pool_max = 0;
    size_t before = pool_used;
    trim_pool();
    size_t freed = (before - pool_used) * FILE_SYSTEM_READ_BLOCK;
    atomic_store_explicit(&pool_settled_at, armGetSystemTick(), memory_order_relaxed);
    release(&pool_mutex);
    return freed;
}

static ReadChunk *reserve_chunk(ReadChunk **slot)
{
    if (!pool_max)
        return NULL;
    ReadChunk *chunk;
    if (*slot && !(*slot)->borrowers) {
        chunk = *slot;
        unlink_idle(chunk);
    } else if (pool_used < pool_max) {
        char *data = malloc(FILE_SYSTEM_READ_BLOCK);
        if (!data)
            return NULL;
        chunk = free_chunks;
        if (chunk)
            free_chunks = chunk->newer;
        else
            chunk = &pool[pool_slots++];
        chunk->data = data;
        ++pool_used;
    } else {
        chunk = oldest_chunk;
        if (!chunk)
            return NULL;
        unlink_idle(chunk);
    }
    if (*slot)
        detach_chunk(*slot);
    detach_chunk(chunk);
    *slot = chunk;
    chunk->slot = slot;
    chunk->epoch = pool_epoch;
    chunk->borrowers = 1;
    return chunk;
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
        if (chunk)
            discard_chunk(chunk);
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
    return __atomic_load_n(&sd_device.tree, __ATOMIC_RELAXED);
}

uint64_t file_system_sd_data_generation(void)
{
    return __atomic_load_n(&sd_device.revision, __ATOMIC_RELAXED);
}

uint64_t file_system_device_bytes_read(void)
{
    return __atomic_load_n(&loading_bytes_read, __ATOMIC_RELAXED);
}

static unsigned handle_bucket(CachedDevice *device, const CachedHandle *handle)
{
    if (!handle || handle->rename_generation != device->rename_generation)
        return PATH_BUCKETS;
    return handle->path_bucket;
}

static CachedHandle *lookup_handle(CachedDevice *device, void *descriptor, unsigned *bucket, uint64_t *generation)
{
    acquire(&device->mutex);
    CachedHandle *handle = *handle_slot(device, descriptor);
    *bucket = handle_bucket(device, handle);
    if (generation)
        *generation = data_generation(device, *bucket);
    release(&device->mutex);
    return handle;
}

static void update_writers(WriteStripe *stripe, CachedHandle *handle, bool was_active)
{
    if (was_active == (handle->window.data != NULL))
        return;
    if (was_active) {
        CachedHandle **slot = &stripe->writers;
        while (*slot != handle)
            slot = &(*slot)->next_writer;
        *slot = handle->next_writer;
        atomic_fetch_sub(&active_write_windows, 1);
    } else {
        handle->next_writer = stripe->writers;
        stripe->writers = handle;
        atomic_fetch_add(&active_write_windows, 1);
    }
    atomic_store(&stripe->active, stripe->writers != NULL);
}

static int send_window(WriteStripe *stripe, CachedHandle *handle, struct _reent *call, bool drop)
{
    if (!handle->window.data)
        return 0;
    int result = file_system_send_window(&handle->window, sd_device.native, call, drop);
    update_writers(stripe, handle, true);
    return result;
}

static int flush_writes(struct _reent *call, unsigned bucket, bool drop, bool wait_for_writer)
{
    if (!wait_for_writer && !atomic_load(&active_write_windows))
        return 0;
    size_t first = bucket == PATH_BUCKETS ? 0 : bucket % CURSOR_LOCKS;
    size_t end = bucket == PATH_BUCKETS ? CURSOR_LOCKS : first + 1;
    int error = 0;
    for (size_t slot = first; slot < end; ++slot) {
        WriteStripe *stripe = &write_stripes[slot];
        if (!wait_for_writer && !atomic_load(&stripe->active))
            continue;
        acquire(&stripe->mutex);
        for (CachedHandle *writer = stripe->writers; writer;) {
            CachedHandle *next = writer->next_writer;
            if ((bucket == PATH_BUCKETS || writer->path_bucket == bucket) && send_window(stripe, writer, call, drop))
                error = call->_errno ? call->_errno : EIO;
            writer = next;
        }
        release(&stripe->mutex);
    }
    if (error)
        call->_errno = error;
    return error ? -1 : 0;
}

int file_system_flush_sd_writes(void)
{
    if (!sd_device.installed)
        return 0;
    struct _reent call = {.deviceData = sd_device.native->deviceData};
    return flush_writes(&call, PATH_BUCKETS, false, false);
}

static int cached_open(struct _reent *reentrancy, void *descriptor, const char *path, int flags, int mode)
{
    CachedDevice *device = &sd_device;
    unsigned bucket = path_bucket(path);
    acquire(&device->mutex);
    bool shared = device->opens[bucket]++ != 0 || bucket == PATH_BUCKETS;
    uint64_t rename_generation = device->rename_generation;
    release(&device->mutex);
    int result = shared ? flush_writes(reentrancy, bucket, true, true) : 0;
    if (!result)
        result = device->native->open_r(reentrancy, descriptor, path, flags, mode);
    acquire(&device->mutex);
    if (flags & (O_CREAT | O_TRUNC))
        changed_tree(device);
    if (result >= 0) {
        CachedHandle *handle = device->available;
        if (handle)
            device->available = handle->next;
        else if (device->handle_count < HANDLE_SLOTS)
            handle = &device->handles[device->handle_count++];
        if (handle) {
            CachedHandle **head = &device->buckets[descriptor_hash(descriptor) % HANDLE_BUCKETS];
            *handle = (CachedHandle){.next = *head, .descriptor = descriptor, .path_bucket = bucket,
                .rename_generation = rename_generation,
                .bufferable = (flags & O_ACCMODE) != O_RDONLY && !(flags & (O_APPEND | O_SYNC)) &&
                    device->native->fstat_r && device->native->stat_r};
            *head = handle;
        } else {
            device->holds_disabled = true;
            --device->opens[bucket];
        }
    } else {
        --device->opens[bucket];
    }
    release(&device->mutex);
    return result;
}

static int cached_close(struct _reent *reentrancy, void *descriptor)
{
    CachedDevice *device = &sd_device;
    pthread_mutex_t *cursor = cursor_mutex(device, descriptor);
    acquire(cursor);
    unsigned bucket;
    CachedHandle *closing = lookup_handle(device, descriptor, &bucket, NULL);
    int error = 0;
    if (closing && closing->path_bucket < PATH_BUCKETS) {
        WriteStripe *stripe = &write_stripes[closing->path_bucket % CURSOR_LOCKS];
        acquire(&stripe->mutex);
        if (send_window(stripe, closing, reentrancy, true)) {
            error = reentrancy->_errno ? reentrancy->_errno : EIO;
            file_system_drop_window(&closing->window);
            update_writers(stripe, closing, true);
        }
        release(&stripe->mutex);
    }
    acquire(&device->mutex);
    CachedHandle **slot = handle_slot(device, descriptor);
    if (*slot) {
        CachedHandle *handle = *slot;
        --device->opens[handle->path_bucket];
        *slot = handle->next;
        discard_handle(handle);
        handle->next = device->available;
        device->available = handle;
    }
    release(&device->mutex);
    int result = device->native->close_r(reentrancy, descriptor);
    release(cursor);
    if (error)
        reentrancy->_errno = error;
    return error ? -1 : result;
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
    acquire(&pool_mutex);
    ReadChunk *chunk = handle->chunks[slot];
    if (chunk && chunk->epoch == pool_epoch && chunk->offset == aligned && chunk->generation == generation) {
        pin_chunk(chunk);
        release(&pool_mutex);
        return chunk;
    }
    chunk = reserve_chunk(&handle->chunks[slot]);
    release(&pool_mutex);
    if (!chunk)
        return NULL;
    ssize_t count = -1;
    if (device->native->seek_r(reentrancy, handle->descriptor, aligned, SEEK_SET) >= 0)
        count = device->native->read_r(reentrancy, handle->descriptor, chunk->data, FILE_SYSTEM_READ_BLOCK);
    acquire(&pool_mutex);
    if (count < 0) {
        detach_chunk(chunk);
        return_chunk(chunk);
        release(&pool_mutex);
        return NULL;
    }
    chunk->offset = aligned;
    chunk->size = (size_t)count;
    chunk->generation = generation;
    release(&pool_mutex);
    return chunk;
}

static ssize_t collect_read(CachedDevice *device, struct _reent *reentrancy, CachedHandle *handle,
                            off_t start, size_t length, uint64_t generation, ReadSlice *slices, size_t *slice_count)
{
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
            return_chunk(chunk);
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
    CachedDevice *device = &sd_device;
    ReadSlice slices[1 + FILE_SYSTEM_DIRECT_IO / FILE_SYSTEM_READ_BLOCK];
    size_t slice_count = 0;
    pthread_mutex_t *cursor = cursor_mutex(device, descriptor);
    if (length && length < FILE_SYSTEM_DIRECT_IO)
        resize_pool();
    acquire(cursor);
    unsigned bucket;
    uint64_t generation;
    CachedHandle *handle = lookup_handle(device, descriptor, &bucket, &generation);
    if (flush_writes(reentrancy, bucket, true, false)) {
        release(cursor);
        return -1;
    }
    off_t start = -1;
    if (handle && length && length < FILE_SYSTEM_DIRECT_IO && pool_max)
        start = device->native->seek_r(reentrancy, descriptor, 0, SEEK_CUR);
    ssize_t count = 0;
    if (start >= 0 && (uint64_t)start <= INT64_MAX - length)
        count = collect_read(device, reentrancy, handle, start, length, generation, slices, &slice_count);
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
        for (size_t index = 0; index < slice_count; ++index)
            return_chunk(slices[index].chunk);
        release(&pool_mutex);
    }
    return count;
}

static off_t cached_seek(struct _reent *reentrancy, void *descriptor, off_t offset, int origin)
{
    CachedDevice *device = &sd_device;
    pthread_mutex_t *cursor = cursor_mutex(device, descriptor);
    acquire(cursor);
    if (!atomic_load(&active_write_windows)) {
        off_t result = device->native->seek_r(reentrancy, descriptor, offset, origin);
        release(cursor);
        return result;
    }
    unsigned bucket;
    CachedHandle *handle = lookup_handle(device, descriptor, &bucket, NULL);
    off_t result;
    if (bucket < PATH_BUCKETS) {
        WriteStripe *stripe = &write_stripes[bucket % CURSOR_LOCKS];
        if (atomic_load(&stripe->active)) {
            acquire(&stripe->mutex);
            if (handle->window.data) {
                if (file_system_seek_window(&handle->window, offset, origin)) {
                    result = handle->window.position;
                    release(&stripe->mutex);
                    release(cursor);
                    return result;
                }
                if (send_window(stripe, handle, reentrancy, true)) {
                    release(&stripe->mutex);
                    release(cursor);
                    return -1;
                }
            }
            release(&stripe->mutex);
        }
    } else if (flush_writes(reentrancy, bucket, true, false)) {
        release(cursor);
        return -1;
    }
    result = device->native->seek_r(reentrancy, descriptor, offset, origin);
    release(cursor);
    return result;
}

static ssize_t cached_write(struct _reent *reentrancy, void *descriptor, const char *buffer, size_t length)
{
    CachedDevice *device = &sd_device;
    pthread_mutex_t *cursor = cursor_mutex(device, descriptor);
    acquire(cursor);
    unsigned bucket;
    CachedHandle *handle = lookup_handle(device, descriptor, &bucket, NULL);
    ssize_t result = -1;
    if (bucket < PATH_BUCKETS) {
        WriteStripe *stripe = &write_stripes[bucket % CURSOR_LOCKS];
        acquire(&stripe->mutex);
        acquire(&device->mutex);
        bool bufferable = handle->bufferable && length < FILE_SYSTEM_DIRECT_WRITE &&
            device->opens[bucket] == 1 && !device->opens[PATH_BUCKETS] &&
            !device->holds_disabled && !device->renames_in_progress && handle->rename_generation == device->rename_generation;
        release(&device->mutex);
        if (!bufferable && send_window(stripe, handle, reentrancy, true)) {
            release(&stripe->mutex);
            release(cursor);
            return -1;
        }
        if (bufferable) {
            bool was_active = handle->window.data != NULL;
            result = file_system_write_window(&handle->window, device->native, reentrancy, descriptor, buffer, length);
            update_writers(stripe, handle, was_active);
        }
        release(&stripe->mutex);
        if (!bufferable)
            result = device->native->write_r(reentrancy, descriptor, buffer, length);
    } else if (!flush_writes(reentrancy, bucket, true, false)) {
        result = device->native->write_r(reentrancy, descriptor, buffer, length);
    }
    if (result > 0) {
        acquire(&device->mutex);
        changed_file(device, handle_bucket(device, handle));
        release(&device->mutex);
    }
    release(cursor);
    return result;
}

static int cached_truncate(struct _reent *reentrancy, void *descriptor, off_t length)
{
    CachedDevice *device = &sd_device;
    pthread_mutex_t *cursor = cursor_mutex(device, descriptor);
    acquire(cursor);
    unsigned bucket;
    CachedHandle *handle = lookup_handle(device, descriptor, &bucket, NULL);
    int result = flush_writes(reentrancy, bucket, true, false);
    if (!result)
        result = device->native->ftruncate_r(reentrancy, descriptor, length);
    if (!result) {
        acquire(&device->mutex);
        changed_file(device, handle_bucket(device, handle));
        release(&device->mutex);
    }
    release(cursor);
    return result;
}

static int cached_fsync(struct _reent *reentrancy, void *descriptor)
{
    pthread_mutex_t *cursor = cursor_mutex(&sd_device, descriptor);
    acquire(cursor);
    unsigned bucket;
    lookup_handle(&sd_device, descriptor, &bucket, NULL);
    int result = flush_writes(reentrancy, bucket, true, false);
    if (!result)
        result = sd_device.native->fsync_r(reentrancy, descriptor);
    release(cursor);
    return result;
}

static int cached_fstat(struct _reent *reentrancy, void *descriptor, struct stat *info)
{
    CachedDevice *device = &sd_device;
    pthread_mutex_t *cursor = cursor_mutex(device, descriptor);
    acquire(cursor);
    unsigned bucket;
    uint64_t generation;
    CachedHandle *handle = lookup_handle(device, descriptor, &bucket, &generation);
    int result = flush_writes(reentrancy, bucket, true, false);
    if (!result && handle && handle->has_stat && handle->stat_generation == generation) {
        *info = handle->information;
    } else if (!result) {
        result = device->native->fstat_r(reentrancy, descriptor, info);
        if (!result && handle) {
            handle->information = *info;
            handle->stat_generation = generation;
            handle->has_stat = true;
        }
    }
    release(cursor);
    return result;
}

static int query_stat(struct _reent *reentrancy, const char *path, struct stat *info, bool no_follow)
{
    CachedDevice *device = &sd_device;
    int (*query)(struct _reent *, const char *, struct stat *) = no_follow ? device->native->lstat_r : device->native->stat_r;
    unsigned bucket = path_bucket(path);
    if (flush_writes(reentrancy, bucket, true, false))
        return -1;
    size_t length = strlen(path);
    const char *root = "sdmc:/";
    if (strncmp(path, root, strlen(root)) || length >= FS_MAX_PATH)
        return query(reentrancy, path, info);
    DeviceStat *entry = &device->stats[file_system_utf8_case_hash(path, UINT32_C(2166136261)) % STAT_SLOTS];
    acquire(&device->mutex);
    uint64_t tree = device->tree;
    uint64_t generation = data_generation(device, bucket);
    struct stat value;
    if (entry->tree == tree && entry->generation == generation && entry->no_follow == no_follow &&
        !strcmp(entry->path, path)) {
        int error = entry->error;
        if (!error)
            value = entry->information;
        release(&device->mutex);
        if (error) {
            reentrancy->_errno = error;
            return -1;
        }
        *info = value;
        return 0;
    }
    release(&device->mutex);
    int result = query(reentrancy, path, &value);
    if (result && reentrancy->_errno != ENOENT)
        return result;
    acquire(&device->mutex);
    if (tree == device->tree && generation == data_generation(device, bucket)) {
        memcpy(entry->path, path, length + 1);
        entry->generation = generation;
        entry->tree = tree;
        entry->no_follow = no_follow;
        entry->error = result ? reentrancy->_errno : 0;
        if (!result)
            entry->information = value;
    }
    release(&device->mutex);
    if (!result)
        *info = value;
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
    CachedDevice *device = &sd_device;
    return finish_mutation(device, device->native->mkdir_r(reentrancy, path, mode));
}

static int cached_unlink(struct _reent *reentrancy, const char *path)
{
    CachedDevice *device = &sd_device;
    if (flush_writes(reentrancy, path_bucket(path), true, false))
        return -1;
    return finish_mutation(device, device->native->unlink_r(reentrancy, path));
}

static int cached_rmdir(struct _reent *reentrancy, const char *path)
{
    CachedDevice *device = &sd_device;
    return finish_mutation(device, device->native->rmdir_r(reentrancy, path));
}

static int cached_rename(struct _reent *reentrancy, const char *from, const char *to)
{
    CachedDevice *device = &sd_device;
    acquire(&device->mutex);
    ++device->renames_in_progress;
    ++device->rename_generation;
    release(&device->mutex);
    int result = flush_writes(reentrancy, PATH_BUCKETS, true, true);
    if (!result)
        result = device->native->rename_r(reentrancy, from, to);
    acquire(&device->mutex);
    --device->renames_in_progress;
    if (!result) {
        ++device->rename_generation;
        changed_tree(device);
    }
    release(&device->mutex);
    return result;
}

static int cached_utimes(struct _reent *reentrancy, const char *path, const struct timeval values[2])
{
    CachedDevice *device = &sd_device;
    if (flush_writes(reentrancy, path_bucket(path), true, false))
        return -1;
    int result = device->native->utimes_r(reentrancy, path, values);
    acquire(&device->mutex);
    if (!result)
        changed_file(device, path_bucket(path));
    release(&device->mutex);
    return result;
}

static DIR_ITER *cached_diropen(struct _reent *reentrancy, DIR_ITER *iterator, const char *path)
{
    if (flush_writes(reentrancy, PATH_BUCKETS, false, false))
        return NULL;
    return sd_device.native->diropen_r(reentrancy, iterator, path);
}

void file_system_install_device_caches(void)
{
    if (pthread_once(&device_locks_once, initialize_device_locks))
        abort();
    memory_switch_set_cache_reclaimer(file_system_reclaim_cache);
    CachedDevice *device = &sd_device;
    int slot = FindDevice("sdmc:/");
    if (device->installed || slot < 0)
        return;
    const devoptab_t *native = devoptab_list[slot];
    if (!native || !native->open_r || !native->close_r || !native->read_r || !native->seek_r)
        return;
    device->native = native;
    device->index = slot;
    device->hooks = *native;
    device->hooks.open_r = cached_open;
    device->hooks.close_r = cached_close;
    device->hooks.read_r = cached_read;
    device->hooks.seek_r = cached_seek;
    if (native->write_r)
        device->hooks.write_r = cached_write;
    if (native->diropen_r)
        device->hooks.diropen_r = cached_diropen;
    if (native->fsync_r)
        device->hooks.fsync_r = cached_fsync;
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
    fprintf(stderr, "%s\n", cache_summary);
}

void file_system_log_device_caches(RuntimeContext *runtime)
{
    if (sd_device.installed)
        (void)logging_write(runtime, cache_summary);
}

void file_system_restore_device_caches(void)
{
    CachedDevice *device = &sd_device;
    if (device->installed) {
        struct _reent call = {.deviceData = device->native->deviceData};
        if (flush_writes(&call, PATH_BUCKETS, true, false)) {
            fprintf(stderr, "[SDCACHE] shutdown flush failed (%d)\n", call._errno);
            for (size_t index = 0; index < CURSOR_LOCKS; ++index) {
                WriteStripe *stripe = &write_stripes[index];
                acquire(&stripe->mutex);
                while (stripe->writers) {
                    CachedHandle *handle = stripe->writers;
                    file_system_drop_window(&handle->window);
                    update_writers(stripe, handle, true);
                }
                release(&stripe->mutex);
            }
        }
        if (devoptab_list[device->index] == &device->hooks)
            devoptab_list[device->index] = device->native;
        acquire(&device->mutex);
        device->installed = false;
        for (size_t index = 0; index < device->handle_count; ++index)
            discard_handle(&device->handles[index]);
        changed_tree(device);
        memset(device->buckets, 0, sizeof(device->buckets));
        memset(device->opens, 0, sizeof(device->opens));
        device->holds_disabled = false;
        device->available = NULL;
        device->handle_count = 0;
        release(&device->mutex);
    }
    memory_switch_set_cache_reclaimer(NULL);
    file_system_reclaim_cache();
    acquire(&pool_mutex);
    atomic_store_explicit(&pool_max, POOL_MIN_CHUNKS, memory_order_relaxed);
    atomic_store_explicit(&pool_settled_at, 0, memory_order_relaxed);
    release(&pool_mutex);
}
