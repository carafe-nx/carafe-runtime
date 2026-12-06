#ifndef CARAFE_OVERLAY_UI_H
#define CARAFE_OVERLAY_UI_H

#include "overlay_surface.h"

#define OVERLAY_UI_WIDTH 1280
#define OVERLAY_UI_HEIGHT 720

#define OVERLAY_UI_INK 0xFFFFF5F8u
#define OVERLAY_UI_TEXT 0xFFEBD6DDu
#define OVERLAY_UI_HINT 0xFFC9A6B3u
#define OVERLAY_UI_CHIP 0xFFF0A3B5u
#define OVERLAY_UI_FOCUS 0xFFDB6E87u
#define OVERLAY_UI_GAP 0xFF2A0D19u
#define OVERLAY_UI_PRIMARY_INK 0xFF3B0F20u
#define OVERLAY_UI_PANEL 0xFF12060Au
#define OVERLAY_UI_LABEL 0xFFB08C99u
#define OVERLAY_UI_VALUE 0xFFF4E4EAu
#define OVERLAY_UI_ACCENT 0xFF8E2846u
#define OVERLAY_UI_CENTER 0xFF5A1A30u
#define OVERLAY_UI_MIDDLE 0xFF2A0D19u
#define OVERLAY_UI_EDGE 0xFF140709u
#define OVERLAY_UI_WHITE 0xFFFFFFFFu
#define OVERLAY_UI_LIVE 0xFF8FDDB0u
#define OVERLAY_UI_RESTART 0xFFE2BC55u
#define OVERLAY_UI_RESTART_INK 0xFF2A1D00u
#define OVERLAY_UI_DIM 0xFF6B4655u

typedef struct OverlayCanvas {
    OverlaySurface *surface;
    OverlayFont *font;
    float scale;
    int origin_x;
    int origin_y;
} OverlayCanvas;

typedef struct OverlayTextStyle {
    int size;
    OverlayFontWeight weight;
    int line_height;
    uint32_t color;
    bool centered;
} OverlayTextStyle;

OverlayCanvas overlay_ui_canvas(OverlaySurface *surface, OverlayFont *font);
OverlayColor overlay_ui_color(uint32_t color, unsigned alpha);
void overlay_ui_background(OverlayCanvas *canvas, unsigned alpha);
void overlay_ui_round(OverlayCanvas *canvas, int x, int y, int width, int height, int radius,
                      uint32_t color, unsigned alpha);
void overlay_ui_stroke(OverlayCanvas *canvas, int x, int y, int width, int height, int radius, int thickness,
                       uint32_t color, unsigned alpha);
void overlay_ui_circle(OverlayCanvas *canvas, int center_x, int center_y, int radius, uint32_t color, unsigned alpha);
void overlay_ui_ring(OverlayCanvas *canvas, int center_x, int center_y, int radius, int thickness,
                     uint32_t color, unsigned alpha);
void overlay_ui_focus(OverlayCanvas *canvas, int x, int y, int width, int height, int radius);
int overlay_ui_text_width(const OverlayCanvas *canvas, const char *text, int size, OverlayFontWeight weight);
void overlay_ui_text(OverlayCanvas *canvas, const char *text, int size, OverlayFontWeight weight,
                     int x, int top, uint32_t color);
void overlay_ui_line(OverlayCanvas *canvas, const char *text, const OverlayTextStyle *style,
                     int x, int top, int width);
int overlay_ui_wrap(OverlayCanvas *canvas, const char *text, const OverlayTextStyle *style,
                    int x, int top, int width);
int overlay_ui_wrapped_height(const OverlayCanvas *canvas, const char *text, const OverlayTextStyle *style, int width);
void overlay_ui_picture(OverlayCanvas *canvas, const OverlaySurface *source, int left, int top, int size, int radius);
size_t overlay_ui_character_size(const char *text);
unsigned overlay_ui_language_index(const char *language);

#endif
