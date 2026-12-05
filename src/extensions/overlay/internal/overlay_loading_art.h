#ifndef CARAFE_OVERLAY_LOADING_ART_H
#define CARAFE_OVERLAY_LOADING_ART_H

#include "overlay.h"

typedef struct OverlayMovieFrame {
    uint8_t *indices;
    uint32_t palette[256];
    unsigned delay_ms;
} OverlayMovieFrame;

typedef struct OverlayMovie {
    OverlayMovieFrame *frames;
    int count;
    int width;
    int height;
    unsigned total_ms;
} OverlayMovie;

RuntimeStatus overlay_load_splash(const char *path, OverlaySurface *splash);
RuntimeStatus overlay_load_movie(const char *path, OverlayMovie *movie);
void overlay_free_movie(OverlayMovie *movie);
unsigned overlay_movie_frame_index(const OverlayMovie *movie, uint64_t elapsed_ms);

#endif
