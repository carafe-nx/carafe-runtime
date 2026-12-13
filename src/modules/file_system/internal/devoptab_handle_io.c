#include <fcntl.h>
#include <string.h>

#include "devoptab_cache_internal.h"

static size_t descriptor_hash(void *descriptor)
{
    uintptr_t hash = (uintptr_t)descriptor / sizeof(void *);
    return hash ^ (hash / DEVOPTAB_HANDLE_SLOTS);
}

CachedHandle **devoptab_handle_slot(CachedDevice *device, void *descriptor)
{
    CachedHandle **slot = &device->buckets[descriptor_hash(descriptor) % DEVOPTAB_HANDLE_BUCKETS];
    while (*slot && (*slot)->descriptor != descriptor)
        slot = &(*slot)->next;
    return slot;
}

pthread_mutex_t *devoptab_cursor_mutex(CachedDevice *device, void *descriptor)
{
    return &device->cursor_mutex[descriptor_hash(descriptor) % DEVOPTAB_CURSOR_LOCKS];
}

unsigned devoptab_path_bucket(const char *path)
{
    const char *leaf = strrchr(path, '/');
    if (!leaf || !leaf[1] || strchr(leaf + 1, '~') || !strcmp(leaf + 1, ".") || !strcmp(leaf + 1, ".."))
        return DEVOPTAB_PATH_BUCKETS;
    return file_system_utf8_case_hash(leaf + 1, DEVOPTAB_FNV_OFFSET_BASIS) % DEVOPTAB_PATH_BUCKETS;
}

unsigned devoptab_handle_bucket(CachedDevice *device, const CachedHandle *handle)
{
    uint64_t rename_generation = __atomic_load_n(&device->rename_generation, __ATOMIC_ACQUIRE);
    if (!handle || handle->rename_generation != rename_generation)
        return DEVOPTAB_PATH_BUCKETS;
    return handle->path_bucket;
}

uint64_t devoptab_data_generation(CachedDevice *device, unsigned bucket)
{
    if (bucket == DEVOPTAB_PATH_BUCKETS)
        return device->revision;
    return device->writes[bucket] > device->generation ? device->writes[bucket] : device->generation;
}

uint64_t devoptab_data_generation_atomic(CachedDevice *device, unsigned bucket)
{
    uint64_t generation = __atomic_load_n(&device->generation, __ATOMIC_ACQUIRE);
    if (bucket == DEVOPTAB_PATH_BUCKETS) {
        uint64_t revision = __atomic_load_n(&device->revision, __ATOMIC_ACQUIRE);
        return revision > generation ? revision : generation;
    }
    uint64_t writes = __atomic_load_n(&device->writes[bucket], __ATOMIC_ACQUIRE);
    return writes > generation ? writes : generation;
}

void devoptab_changed_file(CachedDevice *device, unsigned bucket)
{
    uint64_t revision = __atomic_add_fetch(&device->revision, 1, __ATOMIC_RELEASE);
    if (bucket < DEVOPTAB_PATH_BUCKETS)
        __atomic_store_n(&device->writes[bucket], revision, __ATOMIC_RELEASE);
    else
        __atomic_store_n(&device->generation, revision, __ATOMIC_RELEASE);
}

void devoptab_changed_tree(CachedDevice *device)
{
    __atomic_add_fetch(&device->tree, 1, __ATOMIC_RELEASE);
    devoptab_changed_file(device, DEVOPTAB_PATH_BUCKETS);
}

uint64_t file_system_sd_tree_generation(void)
{
    return __atomic_load_n(&devoptab_get_device(DEVICE_SDMC)->tree, __ATOMIC_RELAXED);
}

uint64_t file_system_sd_data_generation(void)
{
    return __atomic_load_n(&devoptab_get_device(DEVICE_SDMC)->revision, __ATOMIC_RELAXED);
}

void devoptab_discard_handle(CachedHandle *handle)
{
    if (!handle->descriptor)
        return;
    devoptab_pool_discard_handle_chunks(handle);
    handle->descriptor = NULL;
}

static CachedHandle *lookup_handle(CachedDevice *device, void *descriptor, unsigned *bucket, uint64_t *generation)
{
    devoptab_acquire_mutex(&device->mutex);
    CachedHandle *handle = *devoptab_handle_slot(device, descriptor);
    *bucket = devoptab_handle_bucket(device, handle);
    if (generation)
        *generation = devoptab_data_generation(device, *bucket);
    devoptab_release_mutex(&device->mutex);
    return handle;
}

static void register_writer(CachedDevice *device, WriteStripe *stripe, CachedHandle *handle)
{
    handle->next_writer = stripe->writers;
    stripe->writers = handle;
    atomic_fetch_add(&device->active_write_windows, 1);
    atomic_store(&stripe->active, true);
}

void devoptab_unregister_writer(CachedDevice *device, WriteStripe *stripe, CachedHandle *handle)
{
    CachedHandle **slot = &stripe->writers;
    while (*slot != handle)
        slot = &(*slot)->next_writer;
    *slot = handle->next_writer;
    atomic_fetch_sub(&device->active_write_windows, 1);
    atomic_store(&stripe->active, stripe->writers != NULL);
}

static int send_handle_window(CachedDevice *device, WriteStripe *stripe, CachedHandle *handle,
                              struct _reent *call, WriteFlushPolicy policy)
{
    if (!handle->window.data)
        return 0;
    bool drop = policy != WRITE_FLUSH_KEEP;
    int result = file_system_send_window(&handle->window, device->native, call, drop);
    if (!handle->window.data)
        devoptab_unregister_writer(device, stripe, handle);
    return result;
}

int devoptab_flush_writes(CachedDevice *device, struct _reent *call, unsigned bucket, WriteFlushPolicy policy)
{
    bool wait_for_writer = policy == WRITE_FLUSH_WAIT_DROP;
    if (device->read_only || (!wait_for_writer && !atomic_load(&device->active_write_windows)))
        return 0;
    size_t first = bucket == DEVOPTAB_PATH_BUCKETS ? 0 : bucket % DEVOPTAB_CURSOR_LOCKS;
    size_t end = bucket == DEVOPTAB_PATH_BUCKETS ? DEVOPTAB_CURSOR_LOCKS : first + 1;
    int error = 0;
    for (size_t slot = first; slot < end; ++slot) {
        WriteStripe *stripe = &device->write_stripes[slot];
        if (!wait_for_writer && !atomic_load(&stripe->active))
            continue;
        devoptab_acquire_mutex(&stripe->mutex);
        for (CachedHandle *writer = stripe->writers; writer;) {
            CachedHandle *next = writer->next_writer;
            if ((bucket == DEVOPTAB_PATH_BUCKETS || writer->path_bucket == bucket) &&
                send_handle_window(device, stripe, writer, call, policy))
                error = call->_errno ? call->_errno : EIO;
            writer = next;
        }
        devoptab_release_mutex(&stripe->mutex);
    }
    if (error)
        call->_errno = error;
    return error ? -1 : 0;
}

int file_system_flush_sd_writes(void)
{
    int error = 0;
    for (size_t index = 0; index < DEVICE_COUNT; ++index) {
        CachedDevice *device = devoptab_get_device((DeviceSlot)index);
        if (!device->installed || device->read_only)
            continue;
        struct _reent call = {.deviceData = device->native->deviceData};
        if (devoptab_flush_writes(device, &call, DEVOPTAB_PATH_BUCKETS, WRITE_FLUSH_KEEP))
            error = -1;
    }
    return error;
}

static void record_opened_handle(CachedDevice *device, const DevoptabOpenRequest *request,
                                 unsigned bucket, uint64_t rename_generation)
{
    pthread_mutex_t *cursor = devoptab_cursor_mutex(device, request->descriptor);
    devoptab_acquire_mutex(cursor);
    devoptab_acquire_mutex(&device->mutex);
    if (!device->read_only && (request->flags & (O_CREAT | O_TRUNC)))
        devoptab_changed_tree(device);
    CachedHandle *handle = device->available;
    if (handle)
        device->available = handle->next;
    else if (device->handle_count < DEVOPTAB_HANDLE_SLOTS)
        handle = &device->handles[device->handle_count++];
    if (handle) {
        CachedHandle **head = &device->buckets[descriptor_hash(request->descriptor) % DEVOPTAB_HANDLE_BUCKETS];
        *handle = (CachedHandle){
            .next = *head,
            .descriptor = request->descriptor,
            .path_bucket = bucket,
            .rename_generation = rename_generation,
            .position = 0,
            .position_known = !(request->flags & O_APPEND),
            .position_synced = true,
            .bufferable = !device->read_only && (request->flags & O_ACCMODE) != O_RDONLY &&
                !(request->flags & (O_APPEND | O_SYNC)) && device->native->fstat_r && device->native->stat_r,
        };
        *head = handle;
    } else {
        device->holds_disabled = true;
        --device->opens[bucket];
    }
    devoptab_release_mutex(&device->mutex);
    devoptab_release_mutex(cursor);
}

int devoptab_cache_open(CachedDevice *device, const DevoptabOpenRequest *request)
{
    unsigned bucket = devoptab_path_bucket(request->path);
    devoptab_acquire_mutex(&device->mutex);
    bool shared = device->opens[bucket]++ != 0 || bucket == DEVOPTAB_PATH_BUCKETS;
    uint64_t rename_generation = device->rename_generation;
    devoptab_release_mutex(&device->mutex);
    int result = (!device->read_only && shared)
        ? devoptab_flush_writes(device, request->reentrancy, bucket, WRITE_FLUSH_WAIT_DROP)
        : 0;
    if (!result)
        result = device->native->open_r(
            request->reentrancy, request->descriptor, request->path, request->flags, request->mode);
    if (result >= 0) {
        record_opened_handle(device, request, bucket, rename_generation);
        return result;
    }
    devoptab_acquire_mutex(&device->mutex);
    if (!device->read_only && (request->flags & (O_CREAT | O_TRUNC)))
        devoptab_changed_tree(device);
    --device->opens[bucket];
    devoptab_release_mutex(&device->mutex);
    return result;
}

int devoptab_cache_close(CachedDevice *device, struct _reent *reentrancy, void *descriptor)
{
    pthread_mutex_t *cursor = devoptab_cursor_mutex(device, descriptor);
    devoptab_acquire_mutex(cursor);
    unsigned bucket;
    CachedHandle *closing = lookup_handle(device, descriptor, &bucket, NULL);
    int error = 0;
    if (!device->read_only && closing && closing->path_bucket < DEVOPTAB_PATH_BUCKETS) {
        WriteStripe *stripe = &device->write_stripes[closing->path_bucket % DEVOPTAB_CURSOR_LOCKS];
        devoptab_acquire_mutex(&stripe->mutex);
        if (send_handle_window(device, stripe, closing, reentrancy, WRITE_FLUSH_DROP)) {
            error = reentrancy->_errno ? reentrancy->_errno : EIO;
            file_system_drop_window(&closing->window);
            devoptab_unregister_writer(device, stripe, closing);
        }
        devoptab_release_mutex(&stripe->mutex);
    }
    devoptab_acquire_mutex(&device->mutex);
    CachedHandle **slot = devoptab_handle_slot(device, descriptor);
    if (*slot) {
        CachedHandle *handle = *slot;
        --device->opens[handle->path_bucket];
        *slot = handle->next;
        devoptab_discard_handle(handle);
        handle->next = device->available;
        device->available = handle;
    }
    devoptab_release_mutex(&device->mutex);
    int result = device->native->close_r(reentrancy, descriptor);
    devoptab_release_mutex(cursor);
    if (error)
        reentrancy->_errno = error;
    return error ? -1 : result;
}

static off_t seek_native(CachedDevice *device, struct _reent *reentrancy, CachedHandle *handle,
                         void *descriptor, off_t offset, int origin)
{
    if (origin == SEEK_CUR && devoptab_sync_handle_position(device, reentrancy, handle))
        return -1;
    off_t result = device->native->seek_r(reentrancy, descriptor, offset, origin);
    if (handle && result >= 0) {
        handle->position = result;
        handle->position_known = true;
        handle->position_synced = true;
    }
    return result;
}

static int seek_stripe_window(CachedDevice *device, struct _reent *reentrancy, CachedHandle *handle,
                              unsigned bucket, off_t offset, int origin, off_t *out_position)
{
    WriteStripe *stripe = &device->write_stripes[bucket % DEVOPTAB_CURSOR_LOCKS];
    if (!atomic_load(&stripe->active))
        return 0;
    devoptab_acquire_mutex(&stripe->mutex);
    if (!handle->window.data) {
        devoptab_release_mutex(&stripe->mutex);
        return 0;
    }
    if (file_system_seek_window(&handle->window, offset, origin)) {
        *out_position = handle->window.position;
        handle->position = *out_position;
        handle->position_known = true;
        handle->position_synced = false;
        devoptab_release_mutex(&stripe->mutex);
        return 1;
    }
    int flush_error = send_handle_window(device, stripe, handle, reentrancy, WRITE_FLUSH_DROP);
    devoptab_release_mutex(&stripe->mutex);
    return flush_error ? -1 : 0;
}

off_t devoptab_cache_seek(CachedDevice *device, struct _reent *reentrancy, void *descriptor, off_t offset, int origin)
{
    pthread_mutex_t *cursor = devoptab_cursor_mutex(device, descriptor);
    devoptab_acquire_mutex(cursor);
    CachedHandle *handle = *devoptab_handle_slot(device, descriptor);
    if (device->read_only || !atomic_load(&device->active_write_windows)) {
        off_t result = seek_native(device, reentrancy, handle, descriptor, offset, origin);
        devoptab_release_mutex(cursor);
        return result;
    }
    unsigned bucket = devoptab_handle_bucket(device, handle);
    if (bucket < DEVOPTAB_PATH_BUCKETS) {
        off_t window_position = 0;
        int window_status = seek_stripe_window(device, reentrancy, handle, bucket, offset, origin, &window_position);
        if (window_status != 0) {
            devoptab_release_mutex(cursor);
            return window_status > 0 ? window_position : -1;
        }
    } else if (devoptab_flush_writes(device, reentrancy, bucket, WRITE_FLUSH_DROP)) {
        devoptab_release_mutex(cursor);
        return -1;
    }
    off_t result = seek_native(device, reentrancy, handle, descriptor, offset, origin);
    devoptab_release_mutex(cursor);
    return result;
}

static bool can_buffer_write(CachedDevice *device, const CachedHandle *handle, unsigned bucket, size_t length)
{
    return handle->bufferable && length < FILE_SYSTEM_DIRECT_WRITE &&
        device->opens[bucket] == 1 && !device->opens[DEVOPTAB_PATH_BUCKETS] &&
        !device->holds_disabled && !device->renames_in_progress &&
        handle->rename_generation == device->rename_generation;
}

static ssize_t write_bucketed(CachedDevice *device, struct _reent *reentrancy, CachedHandle *handle,
                              void *descriptor, const char *buffer, size_t length, unsigned bucket)
{
    WriteStripe *stripe = &device->write_stripes[bucket % DEVOPTAB_CURSOR_LOCKS];
    devoptab_acquire_mutex(&stripe->mutex);
    devoptab_acquire_mutex(&device->mutex);
    bool bufferable = can_buffer_write(device, handle, bucket, length);
    devoptab_release_mutex(&device->mutex);
    if (!bufferable && send_handle_window(device, stripe, handle, reentrancy, WRITE_FLUSH_DROP)) {
        devoptab_release_mutex(&stripe->mutex);
        return -1;
    }
    ssize_t result = -1;
    if (bufferable) {
        bool was_active = handle->window.data != NULL;
        result = file_system_write_window(&handle->window, device->native, reentrancy, descriptor, buffer, length);
        if (!was_active && handle->window.data != NULL)
            register_writer(device, stripe, handle);
        else if (was_active && !handle->window.data)
            devoptab_unregister_writer(device, stripe, handle);
    }
    devoptab_release_mutex(&stripe->mutex);
    if (!bufferable)
        result = device->native->write_r(reentrancy, descriptor, buffer, length);
    return result;
}

ssize_t devoptab_cache_write(CachedDevice *device, struct _reent *reentrancy, void *descriptor, const char *buffer,
                             size_t length)
{
    pthread_mutex_t *cursor = devoptab_cursor_mutex(device, descriptor);
    devoptab_acquire_mutex(cursor);
    CachedHandle *handle = *devoptab_handle_slot(device, descriptor);
    if (devoptab_sync_handle_position(device, reentrancy, handle)) {
        devoptab_release_mutex(cursor);
        return -1;
    }
    if (handle) {
        handle->position_known = false;
        handle->position_synced = true;
    }
    unsigned bucket = devoptab_handle_bucket(device, handle);
    ssize_t result = -1;
    if (bucket < DEVOPTAB_PATH_BUCKETS)
        result = write_bucketed(device, reentrancy, handle, descriptor, buffer, length, bucket);
    else if (!devoptab_flush_writes(device, reentrancy, bucket, WRITE_FLUSH_DROP))
        result = device->native->write_r(reentrancy, descriptor, buffer, length);
    if (result > 0) {
        devoptab_acquire_mutex(&device->mutex);
        devoptab_changed_file(device, devoptab_handle_bucket(device, handle));
        devoptab_release_mutex(&device->mutex);
    }
    devoptab_release_mutex(cursor);
    return result;
}

int devoptab_cache_truncate(CachedDevice *device, struct _reent *reentrancy, void *descriptor, off_t length)
{
    pthread_mutex_t *cursor = devoptab_cursor_mutex(device, descriptor);
    devoptab_acquire_mutex(cursor);
    unsigned bucket;
    CachedHandle *handle = lookup_handle(device, descriptor, &bucket, NULL);
    int result = devoptab_flush_writes(device, reentrancy, bucket, WRITE_FLUSH_DROP);
    if (!result)
        result = device->native->ftruncate_r(reentrancy, descriptor, length);
    if (!result) {
        devoptab_acquire_mutex(&device->mutex);
        devoptab_changed_file(device, devoptab_handle_bucket(device, handle));
        devoptab_release_mutex(&device->mutex);
    }
    devoptab_release_mutex(cursor);
    return result;
}

int devoptab_cache_fsync(CachedDevice *device, struct _reent *reentrancy, void *descriptor)
{
    pthread_mutex_t *cursor = devoptab_cursor_mutex(device, descriptor);
    devoptab_acquire_mutex(cursor);
    unsigned bucket;
    lookup_handle(device, descriptor, &bucket, NULL);
    int result = devoptab_flush_writes(device, reentrancy, bucket, WRITE_FLUSH_DROP);
    if (!result)
        result = device->native->fsync_r(reentrancy, descriptor);
    devoptab_release_mutex(cursor);
    return result;
}

int devoptab_cache_fstat(CachedDevice *device, struct _reent *reentrancy, void *descriptor, struct stat *info)
{
    pthread_mutex_t *cursor = devoptab_cursor_mutex(device, descriptor);
    devoptab_acquire_mutex(cursor);
    unsigned bucket;
    uint64_t generation;
    CachedHandle *handle = lookup_handle(device, descriptor, &bucket, &generation);
    int result = (!device->read_only && devoptab_flush_writes(device, reentrancy, bucket, WRITE_FLUSH_DROP)) ? -1 : 0;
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
    devoptab_release_mutex(cursor);
    return result;
}
