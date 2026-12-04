#include <string.h>

#include "overlay_storage.h"

static bool path_separator(char character)
{
    return character == '/' || character == '\\';
}

static bool invalid_path_byte(unsigned char character)
{
    return character < ' ' || character == 127 || character == ':';
}

RuntimeStatus overlay_normalize_path(const char *path, char *out_path, size_t capacity)
{
    if (!path || !out_path || capacity == 0) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (capacity > OVERLAY_PATH_CAPACITY) {
        capacity = OVERLAY_PATH_CAPACITY;
    }
    const char *component_end = path + strlen(path);
    size_t output_start = capacity - 1;
    size_t skipped_parents = 0;
    out_path[output_start] = '\0';
    while (component_end > path) {
        if (path_separator(component_end[-1])) {
            --component_end;
            continue;
        }
        const char *component = component_end;
        while (component > path && !path_separator(component[-1])) {
            --component;
            if (invalid_path_byte((unsigned char)*component)) {
                return RUNTIME_STATUS_INVALID_ARGUMENT;
            }
        }
        size_t component_length = (size_t)(component_end - component);
        component_end = component;
        if (component_length == 1 && component[0] == '.') {
            continue;
        }
        if (component_length == 2 && component[0] == '.' && component[1] == '.') {
            ++skipped_parents;
            continue;
        }
        if (skipped_parents > 0) {
            --skipped_parents;
            continue;
        }
        size_t separator_length = output_start < capacity - 1 ? 1u : 0u;
        if (component_length > output_start || separator_length > output_start - component_length) {
            return RUNTIME_STATUS_LIMIT_REACHED;
        }
        if (separator_length) {
            out_path[--output_start] = '/';
        }
        output_start -= component_length;
        memcpy(out_path + output_start, component, component_length);
    }
    if (skipped_parents > 0 || output_start == capacity - 1) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    memmove(out_path, out_path + output_start, capacity - output_start);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus overlay_resolve_normalized(const Overlay *overlay, const char *path, OverlayLayer *out_layer)
{
    static const OverlayLayer precedence[] = {OVERLAY_LAYER_SAVES, OVERLAY_LAYER_SDMC, OVERLAY_LAYER_ROMFS};
    for (size_t index = 0; index < sizeof(precedence) / sizeof(precedence[0]); ++index) {
        OverlayLayer layer = precedence[index];
        OverlayEntryKind kind;
        RuntimeStatus status = overlay->operations.lookup(overlay->storage, layer, path, &kind);
        if (status == RUNTIME_STATUS_NOT_FOUND) {
            continue;
        }
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
        if (kind == OVERLAY_ENTRY_WHITEOUT && layer == OVERLAY_LAYER_SAVES) {
            return RUNTIME_STATUS_NOT_FOUND;
        }
        if (kind != OVERLAY_ENTRY_FILE) {
            return RUNTIME_STATUS_IO_ERROR;
        }
        *out_layer = layer;
        return RUNTIME_STATUS_OK;
    }
    return RUNTIME_STATUS_NOT_FOUND;
}

RuntimeStatus overlay_resolve(const Overlay *overlay, const char *path, OverlayLayer *out_layer)
{
    if (!overlay || !out_layer) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    char normalized[OVERLAY_PATH_CAPACITY];
    RuntimeStatus status = overlay_normalize_path(path, normalized, sizeof(normalized));
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    return overlay_resolve_normalized(overlay, normalized, out_layer);
}

RuntimeStatus overlay_read_normalized(const Overlay *overlay, OverlayLayer layer, const char *path,
                                      uint64_t offset, void *buffer, size_t capacity, size_t *out_read)
{
    *out_read = 0;
    if (capacity == 0) {
        return RUNTIME_STATUS_OK;
    }
    size_t completed = 0;
    RuntimeStatus status = overlay->operations.read(overlay->storage, layer, path, offset,
                                                    buffer, capacity, &completed);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (completed > capacity || completed > UINT64_MAX - offset) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    *out_read = completed;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus overlay_read(const Overlay *overlay, const char *path, uint64_t offset,
                           void *buffer, size_t capacity, size_t *out_read)
{
    if (!overlay || !out_read || (!buffer && capacity > 0)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    *out_read = 0;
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
    return overlay_read_normalized(overlay, layer, normalized, offset, buffer, capacity, out_read);
}
