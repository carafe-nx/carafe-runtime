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
    DIRECT_READ_BYTES = 64 * 1024,
    HIT_STACK_BYTES = 4096,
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
    uint64_t chunk_used_at[CHUNKS_PER_FILE];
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

enum {
    DEVICE_SDMC,
    DEVICE_ROMFS,
    DEVICE_SAVE,
    DEVICE_COUNT
};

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
    uint64_t writes[PATH_BUCKETS];
    unsigned opens[PATH_BUCKETS + 1];
    bool holds_disabled;
    unsigned renames_in_progress;
    CachedHandle handles[HANDLE_SLOTS];
    CachedHandle *buckets[HANDLE_BUCKETS];
    CachedHandle *available;
    size_t handle_count;
    pthread_mutex_t cursor_mutex[CURSOR_LOCKS];
    WriteStripe write_stripes[CURSOR_LOCKS];
    atomic_uint active_write_windows;
    DeviceStat stats[STAT_SLOTS];
} CachedDevice;

static CachedDevice devices[DEVICE_COUNT] = {
    [DEVICE_SDMC] = { .prefix = "sdmc:/", .prefix_length = sizeof("sdmc:/") - 1, .read_only = false },
    [DEVICE_ROMFS] = { .prefix = "romfs:/", .prefix_length = sizeof("romfs:/") - 1, .read_only = true },
    [DEVICE_SAVE] = { .prefix = "save:/", .prefix_length = sizeof("save:/") - 1, .read_only = false },
};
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

static void format_device_summary(const CachedDevice *device, char *buffer, size_t capacity)
{
    snprintf(buffer, capacity,
             "[SDCACHE] %s read/stat cache: 128 KiB chunks, 8 per file, 32 to 192 MiB shared%s",
             device->prefix, device->read_only ? " (read-only)" : "");
}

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
            if (pthread_mutex_init(&device->cursor_mutex[slot], NULL) ||
                pthread_mutex_init(&device->write_stripes[slot].mutex, NULL))
                abort();
    }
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

static void touch_chunk(ReadChunk *chunk)
{
    if (chunk->borrowers || chunk == newest_chunk)
        return;
    unlink_idle(chunk);
    chunk->older = newest_chunk;
    chunk->newer = NULL;
    if (newest_chunk)
        newest_chunk->newer = chunk;
    else
        oldest_chunk = chunk;
    newest_chunk = chunk;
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
    uint64_t revision = __atomic_add_fetch(&device->revision, 1, __ATOMIC_RELEASE);
    if (bucket < PATH_BUCKETS)
        __atomic_store_n(&device->writes[bucket], revision, __ATOMIC_RELEASE);
    else
        __atomic_store_n(&device->generation, revision, __ATOMIC_RELEASE);
}

static void changed_tree(CachedDevice *device)
{
    __atomic_add_fetch(&device->tree, 1, __ATOMIC_RELEASE);
    changed_file(device, PATH_BUCKETS);
}

uint64_t file_system_sd_tree_generation(void)
{
    return __atomic_load_n(&devices[DEVICE_SDMC].tree, __ATOMIC_RELAXED);
}

uint64_t file_system_sd_data_generation(void)
{
    return __atomic_load_n(&devices[DEVICE_SDMC].revision, __ATOMIC_RELAXED);
}

uint64_t file_system_device_bytes_read(void)
{
    return __atomic_load_n(&loading_bytes_read, __ATOMIC_RELAXED);
}

static unsigned handle_bucket(CachedDevice *device, const CachedHandle *handle)
{
    uint64_t rename_generation = __atomic_load_n(&device->rename_generation, __ATOMIC_ACQUIRE);
    if (!handle || handle->rename_generation != rename_generation)
        return PATH_BUCKETS;
    return handle->path_bucket;
}

static uint64_t data_generation_atomic(CachedDevice *device, unsigned bucket)
{
    uint64_t generation = __atomic_load_n(&device->generation, __ATOMIC_ACQUIRE);
    if (bucket == PATH_BUCKETS) {
        uint64_t revision = __atomic_load_n(&device->revision, __ATOMIC_ACQUIRE);
        return revision > generation ? revision : generation;
    }
    uint64_t writes = __atomic_load_n(&device->writes[bucket], __ATOMIC_ACQUIRE);
    return writes > generation ? writes : generation;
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

static void update_writers(CachedDevice *device, WriteStripe *stripe, CachedHandle *handle, bool was_active)
{
    if (was_active == (handle->window.data != NULL))
        return;
    if (was_active) {
        CachedHandle **slot = &stripe->writers;
        while (*slot != handle)
            slot = &(*slot)->next_writer;
        *slot = handle->next_writer;
        atomic_fetch_sub(&device->active_write_windows, 1);
    } else {
        handle->next_writer = stripe->writers;
        stripe->writers = handle;
        atomic_fetch_add(&device->active_write_windows, 1);
    }
    atomic_store(&stripe->active, stripe->writers != NULL);
}

static int send_window(CachedDevice *device, WriteStripe *stripe, CachedHandle *handle, struct _reent *call, bool drop)
{
    if (!handle->window.data)
        return 0;
    int result = file_system_send_window(&handle->window, device->native, call, drop);
    update_writers(device, stripe, handle, true);
    return result;
}

static int flush_writes(CachedDevice *device, struct _reent *call, unsigned bucket, bool drop, bool wait_for_writer)
{
    if (device->read_only || (!wait_for_writer && !atomic_load(&device->active_write_windows)))
        return 0;
    size_t first = bucket == PATH_BUCKETS ? 0 : bucket % CURSOR_LOCKS;
    size_t end = bucket == PATH_BUCKETS ? CURSOR_LOCKS : first + 1;
    int error = 0;
    for (size_t slot = first; slot < end; ++slot) {
        WriteStripe *stripe = &device->write_stripes[slot];
        if (!wait_for_writer && !atomic_load(&stripe->active))
            continue;
        acquire(&stripe->mutex);
        for (CachedHandle *writer = stripe->writers; writer;) {
            CachedHandle *next = writer->next_writer;
            if ((bucket == PATH_BUCKETS || writer->path_bucket == bucket) &&
                send_window(device, stripe, writer, call, drop))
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
    int error = 0;
    for (size_t index = 0; index < DEVICE_COUNT; ++index) {
        CachedDevice *device = &devices[index];
        if (!device->installed || device->read_only)
            continue;
        struct _reent call = {.deviceData = device->native->deviceData};
        if (flush_writes(device, &call, PATH_BUCKETS, false, false))
            error = -1;
    }
    return error;
}

static int cached_open(CachedDevice *device, struct _reent *reentrancy, void *descriptor, const char *path,
                       int flags, int mode)
{
    unsigned bucket = path_bucket(path);
    acquire(&device->mutex);
    bool shared = device->opens[bucket]++ != 0 || bucket == PATH_BUCKETS;
    uint64_t rename_generation = device->rename_generation;
    release(&device->mutex);
    int result = (!device->read_only && shared) ? flush_writes(device, reentrancy, bucket, true, true) : 0;
    if (!result)
        result = device->native->open_r(reentrancy, descriptor, path, flags, mode);
    if (result >= 0) {
        pthread_mutex_t *cursor = cursor_mutex(device, descriptor);
        acquire(cursor);
        acquire(&device->mutex);
        if (!device->read_only && (flags & (O_CREAT | O_TRUNC)))
            changed_tree(device);
        CachedHandle *handle = device->available;
        if (handle)
            device->available = handle->next;
        else if (device->handle_count < HANDLE_SLOTS)
            handle = &device->handles[device->handle_count++];
        if (handle) {
            CachedHandle **head = &device->buckets[descriptor_hash(descriptor) % HANDLE_BUCKETS];
            *handle = (CachedHandle){.next = *head, .descriptor = descriptor, .path_bucket = bucket,
                .rename_generation = rename_generation,
                .position = 0,
                .position_known = !(flags & O_APPEND),
                .position_synced = true,
                .bufferable = !device->read_only && (flags & O_ACCMODE) != O_RDONLY &&
                    !(flags & (O_APPEND | O_SYNC)) && device->native->fstat_r && device->native->stat_r};
            *head = handle;
        } else {
            device->holds_disabled = true;
            --device->opens[bucket];
        }
        release(&device->mutex);
        release(cursor);
    } else {
        acquire(&device->mutex);
        if (!device->read_only && (flags & (O_CREAT | O_TRUNC)))
            changed_tree(device);
        --device->opens[bucket];
        release(&device->mutex);
    }
    return result;
}

static int cached_close(CachedDevice *device, struct _reent *reentrancy, void *descriptor)
{
    pthread_mutex_t *cursor = cursor_mutex(device, descriptor);
    acquire(cursor);
    unsigned bucket;
    CachedHandle *closing = lookup_handle(device, descriptor, &bucket, NULL);
    int error = 0;
    if (!device->read_only && closing && closing->path_bucket < PATH_BUCKETS) {
        WriteStripe *stripe = &device->write_stripes[closing->path_bucket % CURSOR_LOCKS];
        acquire(&stripe->mutex);
        if (send_window(device, stripe, closing, reentrancy, true)) {
            error = reentrancy->_errno ? reentrancy->_errno : EIO;
            file_system_drop_window(&closing->window);
            update_writers(device, stripe, closing, true);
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

static ReadChunk *find_chunk_in_handle(CachedHandle *handle, off_t aligned, uint64_t generation)
{
    for (size_t index = 0; index < CHUNKS_PER_FILE; ++index) {
        ReadChunk *chunk = handle->chunks[index];
        if (chunk && chunk->epoch == pool_epoch && chunk->offset == aligned && chunk->generation == generation) {
            handle->chunk_used_at[index] = ++handle->chunk_clock;
            return chunk;
        }
    }
    return NULL;
}

static size_t select_handle_slot(CachedHandle *handle, uint64_t generation)
{
    size_t best = 0;
    uint64_t best_used = UINT64_MAX;
    bool found_stale = false;
    for (size_t index = 0; index < CHUNKS_PER_FILE; ++index) {
        ReadChunk *chunk = handle->chunks[index];
        if (!chunk) {
            handle->chunk_used_at[index] = ++handle->chunk_clock;
            return index;
        }
        if (chunk->borrowers)
            continue;
        bool stale = chunk->epoch != pool_epoch || chunk->generation != generation;
        if (stale) {
            best = index;
            found_stale = true;
            break;
        }
        if (!found_stale && handle->chunk_used_at[index] < best_used) {
            best_used = handle->chunk_used_at[index];
            best = index;
        }
    }
    handle->chunk_used_at[best] = ++handle->chunk_clock;
    return best;
}

static ReadChunk *borrow_chunk(CachedDevice *device, struct _reent *reentrancy, CachedHandle *handle,
                               off_t aligned, uint64_t generation)
{
    acquire(&pool_mutex);
    ReadChunk *chunk = find_chunk_in_handle(handle, aligned, generation);
    if (chunk) {
        pin_chunk(chunk);
        release(&pool_mutex);
        return chunk;
    }
    size_t slot = select_handle_slot(handle, generation);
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
    handle->position = start + (off_t)total;
    handle->position_known = true;
    handle->position_synced = false;
    return (ssize_t)total;
}

static bool try_read_hit(CachedHandle *handle, off_t start, size_t length, uint64_t generation,
                         char *destination, size_t *out_total)
{
    size_t total = 0;
    acquire(&pool_mutex);
    while (total < length) {
        off_t position = start + (off_t)total;
        off_t aligned = position - position % FILE_SYSTEM_READ_BLOCK;
        size_t offset = (size_t)(position - aligned);
        ReadChunk *chunk = find_chunk_in_handle(handle, aligned, generation);
        if (!chunk) {
            release(&pool_mutex);
            return false;
        }
        touch_chunk(chunk);
        if (offset && offset >= chunk->size)
            break;
        size_t count = chunk->size - offset;
        if (count > length - total)
            count = length - total;
        memcpy(destination + total, chunk->data + offset, count);
        total += count;
        if (chunk->size < FILE_SYSTEM_READ_BLOCK)
            break;
    }
    release(&pool_mutex);
    *out_total = total;
    return true;
}

static int sync_handle_position(CachedDevice *device, struct _reent *reentrancy, CachedHandle *handle)
{
    if (!handle || !handle->position_known || handle->position_synced)
        return 0;
    if (device->native->seek_r(reentrancy, handle->descriptor, handle->position, SEEK_SET) < 0)
        return -1;
    handle->position_synced = true;
    return 0;
}

static ssize_t cached_read(CachedDevice *device, struct _reent *reentrancy, void *descriptor, char *buffer,
                           size_t length)
{
    ReadSlice slices[2 + (DIRECT_READ_BYTES - 1) / FILE_SYSTEM_READ_BLOCK];
    size_t slice_count = 0;
    pthread_mutex_t *cursor = cursor_mutex(device, descriptor);
    if (length && length < DIRECT_READ_BYTES)
        resize_pool();
    acquire(cursor);
    CachedHandle *handle = *handle_slot(device, descriptor);
    unsigned bucket = handle_bucket(device, handle);
    uint64_t generation = data_generation_atomic(device, bucket);
    if (!device->read_only && flush_writes(device, reentrancy, bucket, true, false)) {
        release(cursor);
        return -1;
    }
    off_t start = -1;
    if (handle && length && length < DIRECT_READ_BYTES && atomic_load_explicit(&pool_max, memory_order_relaxed)) {
        if (handle->position_known) {
            start = handle->position;
        } else {
            start = device->native->seek_r(reentrancy, descriptor, 0, SEEK_CUR);
            if (start >= 0) {
                handle->position = start;
                handle->position_known = true;
                handle->position_synced = true;
            }
        }
    }
    if (start >= 0 && (uint64_t)start <= INT64_MAX - length) {
        char stack_buffer[HIT_STACK_BYTES];
        char *copy = length <= sizeof(stack_buffer) ? stack_buffer : malloc(length);
        if (copy) {
            size_t hit_total = 0;
            bool hit = try_read_hit(handle, start, length, generation, copy, &hit_total);
            if (hit) {
                handle->position = start + (off_t)hit_total;
                handle->position_known = true;
                handle->position_synced = false;
                release(cursor);
                if (hit_total > 0) {
                    memcpy(buffer, copy, hit_total);
                    __atomic_add_fetch(&loading_bytes_read, (uint64_t)hit_total, __ATOMIC_RELAXED);
                }
                if (copy != stack_buffer)
                    free(copy);
                return (ssize_t)hit_total;
            }
            if (copy != stack_buffer)
                free(copy);
        }
    }
    ssize_t count = 0;
    if (start >= 0 && (uint64_t)start <= INT64_MAX - length)
        count = collect_read(device, reentrancy, handle, start, length, generation, slices, &slice_count);
    if (!slice_count && !count) {
        if (sync_handle_position(device, reentrancy, handle)) {
            release(cursor);
            return -1;
        }
        count = device->native->read_r(reentrancy, descriptor, buffer, length);
        if (handle) {
            if (count >= 0 && handle->position_known)
                handle->position += count;
            else {
                handle->position_known = false;
                handle->position_synced = true;
            }
        }
    }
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

static off_t cached_seek(CachedDevice *device, struct _reent *reentrancy, void *descriptor, off_t offset, int origin)
{
    pthread_mutex_t *cursor = cursor_mutex(device, descriptor);
    acquire(cursor);
    CachedHandle *handle = *handle_slot(device, descriptor);
    if (device->read_only || !atomic_load(&device->active_write_windows)) {
        if (origin == SEEK_CUR && sync_handle_position(device, reentrancy, handle)) {
            release(cursor);
            return -1;
        }
        off_t result = device->native->seek_r(reentrancy, descriptor, offset, origin);
        if (handle && result >= 0) {
            handle->position = result;
            handle->position_known = true;
            handle->position_synced = true;
        }
        release(cursor);
        return result;
    }
    unsigned bucket = handle_bucket(device, handle);
    off_t result;
    if (bucket < PATH_BUCKETS) {
        WriteStripe *stripe = &device->write_stripes[bucket % CURSOR_LOCKS];
        if (atomic_load(&stripe->active)) {
            acquire(&stripe->mutex);
            if (handle->window.data) {
                if (file_system_seek_window(&handle->window, offset, origin)) {
                    result = handle->window.position;
                    handle->position = result;
                    handle->position_known = true;
                    handle->position_synced = false;
                    release(&stripe->mutex);
                    release(cursor);
                    return result;
                }
                if (send_window(device, stripe, handle, reentrancy, true)) {
                    release(&stripe->mutex);
                    release(cursor);
                    return -1;
                }
            }
            release(&stripe->mutex);
        }
    } else if (flush_writes(device, reentrancy, bucket, true, false)) {
        release(cursor);
        return -1;
    }
    if (origin == SEEK_CUR && sync_handle_position(device, reentrancy, handle)) {
        release(cursor);
        return -1;
    }
    result = device->native->seek_r(reentrancy, descriptor, offset, origin);
    if (handle && result >= 0) {
        handle->position = result;
        handle->position_known = true;
        handle->position_synced = true;
    }
    release(cursor);
    return result;
}

static ssize_t cached_write(CachedDevice *device, struct _reent *reentrancy, void *descriptor, const char *buffer,
                            size_t length)
{
    pthread_mutex_t *cursor = cursor_mutex(device, descriptor);
    acquire(cursor);
    CachedHandle *handle = *handle_slot(device, descriptor);
    if (sync_handle_position(device, reentrancy, handle)) {
        release(cursor);
        return -1;
    }
    if (handle) {
        handle->position_known = false;
        handle->position_synced = true;
    }
    unsigned bucket = handle_bucket(device, handle);
    ssize_t result = -1;
    if (bucket < PATH_BUCKETS) {
        WriteStripe *stripe = &device->write_stripes[bucket % CURSOR_LOCKS];
        acquire(&stripe->mutex);
        acquire(&device->mutex);
        bool bufferable = handle->bufferable && length < FILE_SYSTEM_DIRECT_WRITE &&
            device->opens[bucket] == 1 && !device->opens[PATH_BUCKETS] &&
            !device->holds_disabled && !device->renames_in_progress && handle->rename_generation == device->rename_generation;
        release(&device->mutex);
        if (!bufferable && send_window(device, stripe, handle, reentrancy, true)) {
            release(&stripe->mutex);
            release(cursor);
            return -1;
        }
        if (bufferable) {
            bool was_active = handle->window.data != NULL;
            result = file_system_write_window(&handle->window, device->native, reentrancy, descriptor, buffer, length);
            update_writers(device, stripe, handle, was_active);
        }
        release(&stripe->mutex);
        if (!bufferable)
            result = device->native->write_r(reentrancy, descriptor, buffer, length);
    } else if (!flush_writes(device, reentrancy, bucket, true, false)) {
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

static int cached_truncate(CachedDevice *device, struct _reent *reentrancy, void *descriptor, off_t length)
{
    pthread_mutex_t *cursor = cursor_mutex(device, descriptor);
    acquire(cursor);
    unsigned bucket;
    CachedHandle *handle = lookup_handle(device, descriptor, &bucket, NULL);
    int result = flush_writes(device, reentrancy, bucket, true, false);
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

static int cached_fsync(CachedDevice *device, struct _reent *reentrancy, void *descriptor)
{
    pthread_mutex_t *cursor = cursor_mutex(device, descriptor);
    acquire(cursor);
    unsigned bucket;
    lookup_handle(device, descriptor, &bucket, NULL);
    int result = flush_writes(device, reentrancy, bucket, true, false);
    if (!result)
        result = device->native->fsync_r(reentrancy, descriptor);
    release(cursor);
    return result;
}

static int cached_fstat(CachedDevice *device, struct _reent *reentrancy, void *descriptor, struct stat *info)
{
    pthread_mutex_t *cursor = cursor_mutex(device, descriptor);
    acquire(cursor);
    unsigned bucket;
    uint64_t generation;
    CachedHandle *handle = lookup_handle(device, descriptor, &bucket, &generation);
    int result = (!device->read_only && flush_writes(device, reentrancy, bucket, true, false)) ? -1 : 0;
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

static int query_stat(CachedDevice *device, struct _reent *reentrancy, const char *path, struct stat *info,
                      bool no_follow)
{
    int (*query)(struct _reent *, const char *, struct stat *) = no_follow ? device->native->lstat_r : device->native->stat_r;
    unsigned bucket = path_bucket(path);
    if (!device->read_only && flush_writes(device, reentrancy, bucket, true, false))
        return -1;
    size_t length = strlen(path);
    if (strncmp(path, device->prefix, device->prefix_length) || length >= FS_MAX_PATH)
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

static int finish_mutation(CachedDevice *device, int result)
{
    if (!result) {
        acquire(&device->mutex);
        changed_tree(device);
        release(&device->mutex);
    }
    return result;
}

static int cached_mkdir(CachedDevice *device, struct _reent *reentrancy, const char *path, int mode)
{
    return finish_mutation(device, device->native->mkdir_r(reentrancy, path, mode));
}

static int cached_unlink(CachedDevice *device, struct _reent *reentrancy, const char *path)
{
    if (flush_writes(device, reentrancy, path_bucket(path), true, false))
        return -1;
    return finish_mutation(device, device->native->unlink_r(reentrancy, path));
}

static int cached_rmdir(CachedDevice *device, struct _reent *reentrancy, const char *path)
{
    return finish_mutation(device, device->native->rmdir_r(reentrancy, path));
}

static int cached_rename(CachedDevice *device, struct _reent *reentrancy, const char *from, const char *to)
{
    acquire(&device->mutex);
    ++device->renames_in_progress;
    __atomic_add_fetch(&device->rename_generation, 1, __ATOMIC_RELEASE);
    release(&device->mutex);
    int result = flush_writes(device, reentrancy, PATH_BUCKETS, true, true);
    if (!result)
        result = device->native->rename_r(reentrancy, from, to);
    acquire(&device->mutex);
    --device->renames_in_progress;
    if (!result) {
        __atomic_add_fetch(&device->rename_generation, 1, __ATOMIC_RELEASE);
        changed_tree(device);
    }
    release(&device->mutex);
    return result;
}

static int cached_utimes(CachedDevice *device, struct _reent *reentrancy, const char *path,
                         const struct timeval values[2])
{
    if (flush_writes(device, reentrancy, path_bucket(path), true, false))
        return -1;
    int result = device->native->utimes_r(reentrancy, path, values);
    acquire(&device->mutex);
    if (!result)
        changed_file(device, path_bucket(path));
    release(&device->mutex);
    return result;
}

static DIR_ITER *cached_diropen(CachedDevice *device, struct _reent *reentrancy, DIR_ITER *iterator, const char *path)
{
    if (flush_writes(device, reentrancy, PATH_BUCKETS, false, false))
        return NULL;
    return device->native->diropen_r(reentrancy, iterator, path);
}

static int sdmc_open(struct _reent *r, void *d, const char *p, int f, int m) { return cached_open(&devices[DEVICE_SDMC], r, d, p, f, m); }
static int sdmc_close(struct _reent *r, void *d) { return cached_close(&devices[DEVICE_SDMC], r, d); }
static ssize_t sdmc_read(struct _reent *r, void *d, char *b, size_t l) { return cached_read(&devices[DEVICE_SDMC], r, d, b, l); }
static off_t sdmc_seek(struct _reent *r, void *d, off_t o, int w) { return cached_seek(&devices[DEVICE_SDMC], r, d, o, w); }
static ssize_t sdmc_write(struct _reent *r, void *d, const char *b, size_t l) { return cached_write(&devices[DEVICE_SDMC], r, d, b, l); }
static int sdmc_truncate(struct _reent *r, void *d, off_t l) { return cached_truncate(&devices[DEVICE_SDMC], r, d, l); }
static int sdmc_fsync(struct _reent *r, void *d) { return cached_fsync(&devices[DEVICE_SDMC], r, d); }
static int sdmc_fstat(struct _reent *r, void *d, struct stat *s) { return cached_fstat(&devices[DEVICE_SDMC], r, d, s); }
static int sdmc_stat(struct _reent *r, const char *p, struct stat *s) { return query_stat(&devices[DEVICE_SDMC], r, p, s, false); }
static int sdmc_lstat(struct _reent *r, const char *p, struct stat *s) { return query_stat(&devices[DEVICE_SDMC], r, p, s, true); }
static int sdmc_mkdir(struct _reent *r, const char *p, int m) { return cached_mkdir(&devices[DEVICE_SDMC], r, p, m); }
static int sdmc_unlink(struct _reent *r, const char *p) { return cached_unlink(&devices[DEVICE_SDMC], r, p); }
static int sdmc_rmdir(struct _reent *r, const char *p) { return cached_rmdir(&devices[DEVICE_SDMC], r, p); }
static int sdmc_rename(struct _reent *r, const char *f, const char *t) { return cached_rename(&devices[DEVICE_SDMC], r, f, t); }
static int sdmc_utimes(struct _reent *r, const char *p, const struct timeval v[2]) { return cached_utimes(&devices[DEVICE_SDMC], r, p, v); }
static DIR_ITER *sdmc_diropen(struct _reent *r, DIR_ITER *i, const char *p) { return cached_diropen(&devices[DEVICE_SDMC], r, i, p); }

static int romfs_open(struct _reent *r, void *d, const char *p, int f, int m) { return cached_open(&devices[DEVICE_ROMFS], r, d, p, f, m); }
static int romfs_close(struct _reent *r, void *d) { return cached_close(&devices[DEVICE_ROMFS], r, d); }
static ssize_t romfs_read(struct _reent *r, void *d, char *b, size_t l) { return cached_read(&devices[DEVICE_ROMFS], r, d, b, l); }
static off_t romfs_seek(struct _reent *r, void *d, off_t o, int w) { return cached_seek(&devices[DEVICE_ROMFS], r, d, o, w); }
static int romfs_fstat(struct _reent *r, void *d, struct stat *s) { return cached_fstat(&devices[DEVICE_ROMFS], r, d, s); }
static int romfs_stat(struct _reent *r, const char *p, struct stat *s) { return query_stat(&devices[DEVICE_ROMFS], r, p, s, false); }
static int romfs_lstat(struct _reent *r, const char *p, struct stat *s) { return query_stat(&devices[DEVICE_ROMFS], r, p, s, true); }

static int save_open(struct _reent *r, void *d, const char *p, int f, int m) { return cached_open(&devices[DEVICE_SAVE], r, d, p, f, m); }
static int save_close(struct _reent *r, void *d) { return cached_close(&devices[DEVICE_SAVE], r, d); }
static ssize_t save_read(struct _reent *r, void *d, char *b, size_t l) { return cached_read(&devices[DEVICE_SAVE], r, d, b, l); }
static off_t save_seek(struct _reent *r, void *d, off_t o, int w) { return cached_seek(&devices[DEVICE_SAVE], r, d, o, w); }
static ssize_t save_write(struct _reent *r, void *d, const char *b, size_t l) { return cached_write(&devices[DEVICE_SAVE], r, d, b, l); }
static int save_truncate(struct _reent *r, void *d, off_t l) { return cached_truncate(&devices[DEVICE_SAVE], r, d, l); }
static int save_fsync(struct _reent *r, void *d) { return cached_fsync(&devices[DEVICE_SAVE], r, d); }
static int save_fstat(struct _reent *r, void *d, struct stat *s) { return cached_fstat(&devices[DEVICE_SAVE], r, d, s); }
static int save_stat(struct _reent *r, const char *p, struct stat *s) { return query_stat(&devices[DEVICE_SAVE], r, p, s, false); }
static int save_lstat(struct _reent *r, const char *p, struct stat *s) { return query_stat(&devices[DEVICE_SAVE], r, p, s, true); }
static int save_mkdir(struct _reent *r, const char *p, int m) { return cached_mkdir(&devices[DEVICE_SAVE], r, p, m); }
static int save_unlink(struct _reent *r, const char *p) { return cached_unlink(&devices[DEVICE_SAVE], r, p); }
static int save_rmdir(struct _reent *r, const char *p) { return cached_rmdir(&devices[DEVICE_SAVE], r, p); }
static int save_rename(struct _reent *r, const char *f, const char *t) { return cached_rename(&devices[DEVICE_SAVE], r, f, t); }
static int save_utimes(struct _reent *r, const char *p, const struct timeval v[2]) { return cached_utimes(&devices[DEVICE_SAVE], r, p, v); }
static DIR_ITER *save_diropen(struct _reent *r, DIR_ITER *i, const char *p) { return cached_diropen(&devices[DEVICE_SAVE], r, i, p); }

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
    if (device_index == DEVICE_ROMFS) {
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
    } else if (device_index == DEVICE_SDMC) {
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
    } else {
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

static void restore_device(CachedDevice *device)
{
    if (!device->installed)
        return;
    if (!device->read_only) {
        struct _reent call = {.deviceData = device->native->deviceData};
        if (flush_writes(device, &call, PATH_BUCKETS, true, false)) {
            fprintf(stderr, "[SDCACHE] %s shutdown flush failed (%d)\n", device->prefix, call._errno);
            for (size_t index = 0; index < CURSOR_LOCKS; ++index) {
                WriteStripe *stripe = &device->write_stripes[index];
                acquire(&stripe->mutex);
                while (stripe->writers) {
                    CachedHandle *handle = stripe->writers;
                    file_system_drop_window(&handle->window);
                    update_writers(device, stripe, handle, true);
                }
                release(&stripe->mutex);
            }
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

void file_system_restore_device_caches(void)
{
    for (size_t index = 0; index < DEVICE_COUNT; ++index)
        restore_device(&devices[index]);
    memory_switch_set_cache_reclaimer(NULL);
    file_system_reclaim_cache();
    acquire(&pool_mutex);
    atomic_store_explicit(&pool_max, POOL_MIN_CHUNKS, memory_order_relaxed);
    atomic_store_explicit(&pool_settled_at, 0, memory_order_relaxed);
    release(&pool_mutex);
}
