#include <malloc.h>
#include <stdlib.h>
#include <switch/arm/counter.h>

#include "devoptab_cache_internal.h"

static const uint64_t POOL_RESIZE_INTERVAL_NS = UINT64_C(5000000000);

static ReadChunk pool[DEVOPTAB_POOL_MAX_CHUNKS];
static size_t pool_used;
static atomic_size_t pool_max = DEVOPTAB_POOL_MIN_CHUNKS;
static atomic_uint_fast64_t pool_settled_at;
static uint64_t pool_epoch;
static ReadChunk *oldest_chunk;
static ReadChunk *newest_chunk;
static ReadChunk *free_chunks;
static size_t pool_slots;
static pthread_mutex_t pool_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t loading_bytes_read;

void devoptab_acquire_mutex(pthread_mutex_t *mutex)
{
    if (pthread_mutex_lock(mutex))
        abort();
}

void devoptab_release_mutex(pthread_mutex_t *mutex)
{
    if (pthread_mutex_unlock(mutex))
        abort();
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

static void free_chunk(ReadChunk *chunk)
{
    devoptab_pool_detach_chunk(chunk);
    free(chunk->data);
    *chunk = (ReadChunk){.newer = free_chunks};
    free_chunks = chunk;
    --pool_used;
}

static void discard_chunk(ReadChunk *chunk)
{
    devoptab_pool_detach_chunk(chunk);
    if (!chunk->borrowers) {
        unlink_idle(chunk);
        free_chunk(chunk);
    }
}

static void trim_pool(void)
{
    while (oldest_chunk && pool_used > pool_max)
        discard_chunk(oldest_chunk);
}

static size_t available_heap_mebibytes(void)
{
    extern char *fake_heap_start;
    extern char *fake_heap_end;
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
    struct mallinfo2 heap = mallinfo2();
#else
    struct mallinfo heap = mallinfo();
#endif
    uint64_t heap_size = fake_heap_end > fake_heap_start
        ? (uint64_t)(uintptr_t)(fake_heap_end - fake_heap_start)
        : 0;
    uint64_t arena = (uint64_t)(size_t)heap.arena;
    uint64_t fordblks = (uint64_t)(size_t)heap.fordblks;
    uint64_t free_bytes = fordblks + (heap_size > arena ? heap_size - arena : 0);
    return (size_t)(free_bytes >> 20);
}

static size_t compute_pool_target(size_t used)
{
    uint64_t free_mb = available_heap_mebibytes();
    uint64_t room = free_mb + (((uint64_t)used * FILE_SYSTEM_READ_BLOCK) >> 20);
    if (room <= DEVOPTAB_POOL_FREE_FLOOR_MB)
        return DEVOPTAB_POOL_MIN_CHUNKS;
    uint64_t chunks = (room - DEVOPTAB_POOL_FREE_FLOOR_MB) / DEVOPTAB_POOL_FREE_SHARE
        * (DEVOPTAB_MEBIBYTE / FILE_SYSTEM_READ_BLOCK);
    if (chunks < DEVOPTAB_POOL_MIN_CHUNKS)
        return DEVOPTAB_POOL_MIN_CHUNKS;
    if (chunks > DEVOPTAB_POOL_MAX_CHUNKS)
        return DEVOPTAB_POOL_MAX_CHUNKS;
    return (size_t)chunks;
}

uint64_t devoptab_pool_current_epoch(void)
{
    return pool_epoch;
}

size_t devoptab_pool_current_max(void)
{
    return atomic_load_explicit(&pool_max, memory_order_relaxed);
}

void devoptab_pool_lock(void)
{
    devoptab_acquire_mutex(&pool_mutex);
}

void devoptab_pool_unlock(void)
{
    devoptab_release_mutex(&pool_mutex);
}

void devoptab_pool_detach_chunk(ReadChunk *chunk)
{
    if (chunk->slot) {
        *chunk->slot = NULL;
        chunk->slot = NULL;
    }
}

void devoptab_pool_touch_chunk(ReadChunk *chunk)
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

void devoptab_pool_pin_chunk(ReadChunk *chunk)
{
    if (!chunk->borrowers++)
        unlink_idle(chunk);
}

void devoptab_pool_return_chunk(ReadChunk *chunk)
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

void devoptab_pool_resize(void)
{
    uint64_t now = armGetSystemTick();
    uint64_t settled_at = atomic_load_explicit(&pool_settled_at, memory_order_relaxed);
    if (settled_at && (now <= settled_at || armTicksToNs(now - settled_at) < POOL_RESIZE_INTERVAL_NS))
        return;
    devoptab_acquire_mutex(&pool_mutex);
    if (pool_settled_at != settled_at) {
        devoptab_release_mutex(&pool_mutex);
        return;
    }
    pool_settled_at = now;
    size_t used = pool_used;
    uint64_t epoch = pool_epoch;
    devoptab_release_mutex(&pool_mutex);
    size_t target = compute_pool_target(used);
    devoptab_acquire_mutex(&pool_mutex);
    if (pool_settled_at != now || epoch != pool_epoch) {
        devoptab_release_mutex(&pool_mutex);
        return;
    }
    size_t current = atomic_load_explicit(&pool_max, memory_order_relaxed);
    size_t delta = target > current ? target - current : current - target;
    if (delta >= DEVOPTAB_POOL_RESIZE_STEP_CHUNKS) {
        atomic_store_explicit(&pool_max, target, memory_order_relaxed);
        trim_pool();
    }
    devoptab_release_mutex(&pool_mutex);
}

static ReadChunk *acquire_chunk_storage(ReadChunk **slot)
{
    if (*slot && !(*slot)->borrowers) {
        ReadChunk *reused = *slot;
        unlink_idle(reused);
        return reused;
    }
    if (pool_used < pool_max) {
        char *data = malloc(FILE_SYSTEM_READ_BLOCK);
        if (!data)
            return NULL;
        ReadChunk *allocated = free_chunks;
        if (allocated)
            free_chunks = allocated->newer;
        else
            allocated = &pool[pool_slots++];
        allocated->data = data;
        ++pool_used;
        return allocated;
    }
    ReadChunk *evicted = oldest_chunk;
    if (evicted)
        unlink_idle(evicted);
    return evicted;
}

ReadChunk *devoptab_pool_reserve_chunk(ReadChunk **slot)
{
    if (!pool_max)
        return NULL;
    ReadChunk *chunk = acquire_chunk_storage(slot);
    if (!chunk)
        return NULL;
    if (*slot)
        devoptab_pool_detach_chunk(*slot);
    devoptab_pool_detach_chunk(chunk);
    *slot = chunk;
    chunk->slot = slot;
    chunk->epoch = pool_epoch;
    chunk->borrowers = 1;
    return chunk;
}

void devoptab_pool_discard_handle_chunks(CachedHandle *handle)
{
    devoptab_acquire_mutex(&pool_mutex);
    for (size_t index = 0; index < DEVOPTAB_CHUNKS_PER_FILE; ++index) {
        ReadChunk *chunk = handle->chunks[index];
        if (chunk)
            discard_chunk(chunk);
    }
    devoptab_release_mutex(&pool_mutex);
}

void devoptab_pool_record_bytes_read(uint64_t bytes)
{
    __atomic_add_fetch(&loading_bytes_read, bytes, __ATOMIC_RELAXED);
}

void devoptab_pool_reset(void)
{
    devoptab_acquire_mutex(&pool_mutex);
    atomic_store_explicit(&pool_max, DEVOPTAB_POOL_MIN_CHUNKS, memory_order_relaxed);
    atomic_store_explicit(&pool_settled_at, 0, memory_order_relaxed);
    devoptab_release_mutex(&pool_mutex);
}

size_t file_system_reclaim_cache(void)
{
    devoptab_acquire_mutex(&pool_mutex);
    ++pool_epoch;
    pool_max = 0;
    size_t before = pool_used;
    trim_pool();
    size_t freed = (before - pool_used) * FILE_SYSTEM_READ_BLOCK;
    atomic_store_explicit(&pool_settled_at, armGetSystemTick(), memory_order_relaxed);
    devoptab_release_mutex(&pool_mutex);
    return freed;
}

uint64_t file_system_device_bytes_read(void)
{
    return __atomic_load_n(&loading_bytes_read, __ATOMIC_RELAXED);
}
