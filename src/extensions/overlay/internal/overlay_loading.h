#ifndef CARAFE_OVERLAY_LOADING_H
#define CARAFE_OVERLAY_LOADING_H

#include "overlay.h"
#include "overlay_loading_art.h"

enum {
    OVERLAY_LOADING_SECOND_MS = 1000,
    OVERLAY_LOADING_MOVIE_STEP_MS = 100,
    OVERLAY_LOADING_STALL_SECONDS = 60,
};

typedef struct OverlayLoadingPicture {
    OverlayLoadingStep step;
    const char *title;
    const char *language;
    const char *status_override;
    const OverlaySurface *cover;
    const OverlaySurface *splash;
    const OverlayMovie *movie;
    OverlayFont *font;
    uint64_t elapsed_ms;
    uint64_t idle_ms;
    uint64_t bytes_read;
    bool menu_available;
} OverlayLoadingPicture;

RuntimeStatus overlay_open_loading(RuntimeContext *runtime);
void overlay_close_loading(RuntimeContext *runtime);
RuntimeContext *overlay_active_loading_runtime(void);
RuntimeStatus overlay_paint_loading(OverlaySurface *surface, const OverlayLoadingPicture *picture);

#endif
