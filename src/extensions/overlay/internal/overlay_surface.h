#ifndef CARAFE_OVERLAY_SURFACE_H
#define CARAFE_OVERLAY_SURFACE_H

#include <stdbool.h>

#include "overlay.h"

enum { OVERLAY_GLYPH_WIDTH = 5, OVERLAY_GLYPH_HEIGHT = 7, OVERLAY_GLYPH_SPACING = 1 };

bool overlay_surface_valid(const OverlaySurface *surface);
void overlay_fill_rectangle(OverlaySurface *surface, OverlayRect rectangle, OverlayColor color);
void overlay_draw_text(OverlaySurface *surface, OverlayRect rectangle, const char *text,
                       int32_t scale, OverlayColor color);

#endif
