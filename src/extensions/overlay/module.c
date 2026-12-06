#include <stdio.h>
#include <stdlib.h>

#include "overlay_loading.h"
#include "overlay_storage.h"

static Overlay *attached_overlays;

static int initialize_overlay(RuntimeContext *runtime)
{
    return overlay_open_loading(runtime);
}

static void advance_guest_loading(RuntimeContext *runtime, GuestProcess *process)
{
    if (process)
        (void)overlay_advance_loading(runtime, OVERLAY_LOADING_GAME);
}

static bool storage_operations_valid(const OverlayStorageOps *operations)
{
    return operations && operations->lookup && operations->read && operations->begin_save &&
           operations->write_save && operations->publish_save && operations->discard_save &&
           operations->flush_saves;
}

RuntimeStatus overlay_create(RuntimeContext *runtime, const OverlayStorageOps *operations,
                             void *storage, Overlay **out_overlay)
{
    if (!out_overlay) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    *out_overlay = NULL;
    if (!storage_operations_valid(operations)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    Overlay *overlay = malloc(sizeof(*overlay));
    if (!overlay) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    *overlay = (Overlay){.operations = *operations, .storage = storage, .runtime = runtime};
    if (runtime) {
        overlay->next = attached_overlays;
        attached_overlays = overlay;
    }
    *out_overlay = overlay;
    return RUNTIME_STATUS_OK;
}

static void detach_overlay(Overlay **link)
{
    Overlay *overlay = *link;
    *link = overlay->next;
    overlay->runtime = NULL;
    overlay->next = NULL;
}

RuntimeStatus overlay_destroy(Overlay *overlay)
{
    if (!overlay) {
        return RUNTIME_STATUS_OK;
    }
    RuntimeStatus status = overlay_flush(overlay);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (overlay->runtime) {
        Overlay **link = &attached_overlays;
        while (*link != overlay) {
            link = &(*link)->next;
        }
        detach_overlay(link);
    }
    free(overlay);
    return RUNTIME_STATUS_OK;
}

static void shutdown_overlay(RuntimeContext *runtime)
{
    overlay_close_loading(runtime);
    Overlay **link = &attached_overlays;
    while (*link) {
        Overlay *overlay = *link;
        if (overlay->runtime != runtime) {
            link = &overlay->next;
            continue;
        }
        RuntimeStatus status = overlay_flush(overlay);
        if (status != RUNTIME_STATUS_OK) {
            fprintf(stderr, "carafe overlay: shutdown flush failed (%d)\n", (int)status);
        }
        detach_overlay(link);
    }
}

static const char *const overlay_dependencies[] = {
    "file_system", "graphics",
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    "config", "registry",
#endif
    NULL
};

const RuntimeModule overlay_module = {
    .name = "overlay",
    .dependencies = overlay_dependencies,
    .initialize = initialize_overlay,
    .on_process_created = advance_guest_loading,
    .shutdown = shutdown_overlay,
};

CARAFE_REGISTER_MODULE(overlay_module);
