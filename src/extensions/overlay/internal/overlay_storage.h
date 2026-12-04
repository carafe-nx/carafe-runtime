#ifndef CARAFE_OVERLAY_STORAGE_H
#define CARAFE_OVERLAY_STORAGE_H

#include <stdbool.h>

#include "overlay.h"

struct Overlay {
    OverlayStorageOps operations;
    void *storage;
    bool dirty;
    RuntimeContext *runtime;
    Overlay *next;
};

RuntimeStatus overlay_resolve_normalized(const Overlay *overlay, const char *path, OverlayLayer *out_layer);
RuntimeStatus overlay_read_normalized(const Overlay *overlay, OverlayLayer layer, const char *path,
                                      uint64_t offset, void *buffer, size_t capacity, size_t *out_read);

#endif
