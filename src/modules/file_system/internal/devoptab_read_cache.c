#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "devoptab_cache_internal.h"

typedef struct ReadSlice {
    ReadChunk *chunk;
    size_t offset;
    size_t size;
} ReadSlice;

typedef struct ReadCollection {
    ReadSlice *slices;
    size_t slice_count;
} ReadCollection;

static ReadChunk *find_chunk_in_handle(CachedHandle *handle, off_t aligned, uint64_t generation)
{
    uint64_t epoch = devoptab_pool_current_epoch();
    for (size_t index = 0; index < DEVOPTAB_CHUNKS_PER_FILE; ++index) {
        ReadChunk *chunk = handle->chunks[index];
        if (chunk && chunk->epoch == epoch && chunk->offset == aligned && chunk->generation == generation) {
            handle->chunk_used_at[index] = ++handle->chunk_clock;
            return chunk;
        }
    }
    return NULL;
}

static size_t select_handle_slot(CachedHandle *handle, uint64_t generation)
{
    uint64_t epoch = devoptab_pool_current_epoch();
    size_t best = 0;
    uint64_t best_used = UINT64_MAX;
    for (size_t index = 0; index < DEVOPTAB_CHUNKS_PER_FILE; ++index) {
        ReadChunk *chunk = handle->chunks[index];
        if (!chunk) {
            handle->chunk_used_at[index] = ++handle->chunk_clock;
            return index;
        }
        if (chunk->borrowers)
            continue;
        if (chunk->epoch != epoch || chunk->generation != generation) {
            best = index;
            break;
        }
        if (handle->chunk_used_at[index] < best_used) {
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
    devoptab_pool_lock();
    ReadChunk *chunk = find_chunk_in_handle(handle, aligned, generation);
    if (chunk) {
        devoptab_pool_pin_chunk(chunk);
        devoptab_pool_unlock();
        return chunk;
    }
    size_t slot = select_handle_slot(handle, generation);
    chunk = devoptab_pool_reserve_chunk(&handle->chunks[slot]);
    devoptab_pool_unlock();
    if (!chunk)
        return NULL;
    ssize_t count = -1;
    if (device->native->seek_r(reentrancy, handle->descriptor, aligned, SEEK_SET) >= 0)
        count = device->native->read_r(reentrancy, handle->descriptor, chunk->data, FILE_SYSTEM_READ_BLOCK);
    devoptab_pool_lock();
    if (count < 0) {
        devoptab_pool_detach_chunk(chunk);
        devoptab_pool_return_chunk(chunk);
        devoptab_pool_unlock();
        return NULL;
    }
    chunk->offset = aligned;
    chunk->size = (size_t)count;
    chunk->generation = generation;
    devoptab_pool_unlock();
    return chunk;
}

static ssize_t collect_read(CachedDevice *device, struct _reent *reentrancy, CachedHandle *handle,
                            off_t start, size_t length, uint64_t generation, ReadCollection *collection)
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
            devoptab_pool_lock();
            devoptab_pool_return_chunk(chunk);
            devoptab_pool_unlock();
            break;
        }
        size_t count = chunk->size - offset;
        if (count > length - total)
            count = length - total;
        collection->slices[collection->slice_count++] = (ReadSlice){chunk, offset, count};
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
    devoptab_pool_lock();
    while (total < length) {
        off_t position = start + (off_t)total;
        off_t aligned = position - position % FILE_SYSTEM_READ_BLOCK;
        size_t offset = (size_t)(position - aligned);
        ReadChunk *chunk = find_chunk_in_handle(handle, aligned, generation);
        if (!chunk) {
            devoptab_pool_unlock();
            return false;
        }
        devoptab_pool_touch_chunk(chunk);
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
    devoptab_pool_unlock();
    *out_total = total;
    return true;
}

static off_t resolve_read_start(CachedDevice *device, struct _reent *reentrancy, CachedHandle *handle,
                                void *descriptor, size_t length)
{
    if (!handle || !length || length >= DEVOPTAB_DIRECT_READ_BYTES || !devoptab_pool_current_max())
        return -1;
    if (handle->position_known)
        return handle->position;
    off_t start = device->native->seek_r(reentrancy, descriptor, 0, SEEK_CUR);
    if (start >= 0) {
        handle->position = start;
        handle->position_known = true;
        handle->position_synced = true;
    }
    return start;
}

static bool read_from_hit_cache(CachedHandle *handle, off_t start, size_t length, uint64_t generation,
                                char *buffer, pthread_mutex_t *cursor, ssize_t *out_count)
{
    char stack_buffer[DEVOPTAB_HIT_STACK_BYTES];
    char *copy = length <= sizeof(stack_buffer) ? stack_buffer : malloc(length);
    if (!copy)
        return false;
    size_t hit_total = 0;
    bool hit = try_read_hit(handle, start, length, generation, copy, &hit_total);
    if (!hit) {
        if (copy != stack_buffer)
            free(copy);
        return false;
    }
    handle->position = start + (off_t)hit_total;
    handle->position_known = true;
    handle->position_synced = false;
    devoptab_release_mutex(cursor);
    if (hit_total > 0) {
        memcpy(buffer, copy, hit_total);
        devoptab_pool_record_bytes_read((uint64_t)hit_total);
    }
    if (copy != stack_buffer)
        free(copy);
    *out_count = (ssize_t)hit_total;
    return true;
}

static ssize_t read_uncached(CachedDevice *device, struct _reent *reentrancy, CachedHandle *handle,
                             void *descriptor, char *buffer, size_t length)
{
    if (devoptab_sync_handle_position(device, reentrancy, handle))
        return -1;
    ssize_t count = device->native->read_r(reentrancy, descriptor, buffer, length);
    if (!handle)
        return count;
    if (count >= 0 && handle->position_known) {
        handle->position += count;
    } else {
        handle->position_known = false;
        handle->position_synced = true;
    }
    return count;
}

static void finish_collected_read(char *buffer, const ReadCollection *collection, ssize_t count)
{
    if (count > 0) {
        for (size_t index = 0; index < collection->slice_count; ++index) {
            ReadSlice slice = collection->slices[index];
            memcpy(buffer, slice.chunk->data + slice.offset, slice.size);
            buffer += slice.size;
        }
        devoptab_pool_record_bytes_read((uint64_t)count);
    }
    if (collection->slice_count) {
        devoptab_pool_lock();
        for (size_t index = 0; index < collection->slice_count; ++index)
            devoptab_pool_return_chunk(collection->slices[index].chunk);
        devoptab_pool_unlock();
    }
}

int devoptab_sync_handle_position(CachedDevice *device, struct _reent *reentrancy, CachedHandle *handle)
{
    if (!handle || !handle->position_known || handle->position_synced)
        return 0;
    if (device->native->seek_r(reentrancy, handle->descriptor, handle->position, SEEK_SET) < 0)
        return -1;
    handle->position_synced = true;
    return 0;
}

ssize_t devoptab_cache_read(CachedDevice *device, struct _reent *reentrancy, void *descriptor, char *buffer,
                            size_t length)
{
    ReadSlice slices[2 + (DEVOPTAB_DIRECT_READ_BYTES - 1) / FILE_SYSTEM_READ_BLOCK];
    ReadCollection collection = {.slices = slices, .slice_count = 0};
    pthread_mutex_t *cursor = devoptab_cursor_mutex(device, descriptor);
    if (length && length < DEVOPTAB_DIRECT_READ_BYTES)
        devoptab_pool_resize();
    devoptab_acquire_mutex(cursor);
    CachedHandle *handle = *devoptab_handle_slot(device, descriptor);
    unsigned bucket = devoptab_handle_bucket(device, handle);
    uint64_t generation = devoptab_data_generation_atomic(device, bucket);
    if (!device->read_only && devoptab_flush_writes(device, reentrancy, bucket, WRITE_FLUSH_DROP)) {
        devoptab_release_mutex(cursor);
        return -1;
    }
    off_t start = resolve_read_start(device, reentrancy, handle, descriptor, length);
    bool cacheable_range = start >= 0 && (uint64_t)start <= INT64_MAX - length;
    ssize_t hit_count = 0;
    if (cacheable_range && read_from_hit_cache(handle, start, length, generation, buffer, cursor, &hit_count))
        return hit_count;
    ssize_t count = cacheable_range
        ? collect_read(device, reentrancy, handle, start, length, generation, &collection)
        : 0;
    if (!collection.slice_count && !count) {
        count = read_uncached(device, reentrancy, handle, descriptor, buffer, length);
        devoptab_release_mutex(cursor);
        if (count > 0)
            devoptab_pool_record_bytes_read((uint64_t)count);
        return count;
    }
    devoptab_release_mutex(cursor);
    finish_collected_read(buffer, &collection, count);
    return count;
}
