#include <stdlib.h>

#include "overlay_storage.h"

enum { OVERLAY_COPY_CHUNK_SIZE = 64 * 1024 };

static RuntimeStatus finish_save(Overlay *overlay, void *candidate, RuntimeStatus status)
{
    if (status == RUNTIME_STATUS_OK) {
        status = overlay->operations.publish_save(overlay->storage, candidate);
    }
    if (status != RUNTIME_STATUS_OK) {
        overlay->operations.discard_save(overlay->storage, candidate);
        return status;
    }
    overlay->dirty = true;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus copy_chunks(Overlay *overlay, OverlayLayer layer, const char *path,
                                 void *candidate, void *buffer)
{
    uint64_t offset = 0;
    for (;;) {
        size_t completed;
        RuntimeStatus status = overlay_read_normalized(overlay, layer, path, offset, buffer,
                                                       OVERLAY_COPY_CHUNK_SIZE, &completed);
        if (status != RUNTIME_STATUS_OK || completed == 0) {
            return status;
        }
        status = overlay->operations.write_save(overlay->storage, candidate, offset, buffer, completed);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
        offset += completed;
    }
}

static RuntimeStatus copy_visible_file(Overlay *overlay, OverlayLayer layer, const char *path, void *candidate)
{
    void *buffer = malloc(OVERLAY_COPY_CHUNK_SIZE);
    if (!buffer) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    RuntimeStatus status = copy_chunks(overlay, layer, path, candidate, buffer);
    free(buffer);
    return status;
}

static RuntimeStatus write_candidate(Overlay *overlay, const char *path, const OverlayLayer *source,
                                     uint64_t offset, const void *data, size_t size)
{
    void *candidate;
    RuntimeStatus status = overlay->operations.begin_save(overlay->storage, path, OVERLAY_ENTRY_FILE, &candidate);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (source) {
        status = copy_visible_file(overlay, *source, path, candidate);
    }
    if (status == RUNTIME_STATUS_OK && size > 0) {
        status = overlay->operations.write_save(overlay->storage, candidate, offset, data, size);
    }
    return finish_save(overlay, candidate, status);
}

RuntimeStatus overlay_write(Overlay *overlay, const char *path, uint64_t offset,
                            const void *data, size_t size)
{
    if (!overlay || (!data && size > 0) || (size == 0 && offset != 0) || size > UINT64_MAX - offset) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    char normalized[OVERLAY_PATH_CAPACITY];
    RuntimeStatus status = overlay_normalize_path(path, normalized, sizeof(normalized));
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    OverlayLayer layer;
    status = overlay_resolve_normalized(overlay, normalized, &layer);
    if (status == RUNTIME_STATUS_NOT_FOUND) {
        return write_candidate(overlay, normalized, NULL, offset, data, size);
    }
    if (status != RUNTIME_STATUS_OK || size == 0) {
        return status;
    }
    return write_candidate(overlay, normalized, &layer, offset, data, size);
}

RuntimeStatus overlay_replace(Overlay *overlay, const char *path, const void *data, size_t size)
{
    if (!overlay || (!data && size > 0)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    char normalized[OVERLAY_PATH_CAPACITY];
    RuntimeStatus status = overlay_normalize_path(path, normalized, sizeof(normalized));
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    return write_candidate(overlay, normalized, NULL, 0, data, size);
}

RuntimeStatus overlay_delete(Overlay *overlay, const char *path)
{
    if (!overlay) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    char normalized[OVERLAY_PATH_CAPACITY];
    RuntimeStatus status = overlay_normalize_path(path, normalized, sizeof(normalized));
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    OverlayLayer layer;
    status = overlay_resolve_normalized(overlay, normalized, &layer);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    void *candidate;
    status = overlay->operations.begin_save(overlay->storage, normalized, OVERLAY_ENTRY_WHITEOUT, &candidate);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    return finish_save(overlay, candidate, RUNTIME_STATUS_OK);
}

RuntimeStatus overlay_flush(Overlay *overlay)
{
    if (!overlay) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (!overlay->dirty) {
        return RUNTIME_STATUS_OK;
    }
    RuntimeStatus status = overlay->operations.flush_saves(overlay->storage);
    if (status == RUNTIME_STATUS_OK) {
        overlay->dirty = false;
    }
    return status;
}
