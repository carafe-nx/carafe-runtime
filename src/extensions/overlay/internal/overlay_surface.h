#ifndef CARAFE_OVERLAY_SURFACE_H
#define CARAFE_OVERLAY_SURFACE_H

#include <stdbool.h>

#include "overlay.h"

enum { OVERLAY_GLYPH_WIDTH = 5, OVERLAY_GLYPH_HEIGHT = 7, OVERLAY_GLYPH_SPACING = 1 };

bool overlay_surface_valid(const OverlaySurface *surface);
void overlay_fill_rectangle(OverlaySurface *surface, OverlayRect rectangle, OverlayColor color);
void overlay_draw_text(OverlaySurface *surface, OverlayRect rectangle, const char *text,
                       int32_t scale, OverlayColor color);
void overlay_blend_pixel(uint8_t *pixel, OverlayColor color);
const char *overlay_system_language(void);
void overlay_font_select_language(OverlayFont *font, const char *language);
typedef enum OverlayFontWeight {
    OVERLAY_FONT_REGULAR,
    OVERLAY_FONT_BOLD,
    OVERLAY_FONT_HEAVY,
    OVERLAY_FONT_WEIGHT_COUNT,
} OverlayFontWeight;

typedef struct OverlayTextSize {
    int width;
    int height;
} OverlayTextSize;

OverlayTextSize overlay_font_measure_weight(OverlayFont *font, const char *text, int size, OverlayFontWeight weight);
void overlay_font_draw_weight(OverlayFont *font, OverlaySurface *surface, int x, int y, const char *text, int size,
                              OverlayFontWeight weight, OverlayColor color);
OverlayTextSize overlay_loading_measure_text(OverlayFont *font, const char *text, int size, bool use_shared_runs);
int overlay_loading_draw_text(OverlayFont *font, OverlaySurface *surface, int x, int y,
                              const char *text, int size, OverlayColor color);
RuntimeStatus overlay_render_menu_with_font(OverlaySurface *surface, OverlayFont *font, const char *title,
                                             const char *const *items, size_t item_count, size_t selected_index);

#endif
