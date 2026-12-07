#include "overlay_ui.h"

#include <math.h>
#include <pthread.h>
#include <string.h>

enum { LINE_LIMIT = 512, GRADIENT_STEPS = 256 };

static pthread_once_t background_once = PTHREAD_ONCE_INIT;
static uint16_t background_indices[OVERLAY_UI_HEIGHT][OVERLAY_UI_WIDTH];
static uint32_t background_palette[2 * GRADIENT_STEPS];

OverlayCanvas overlay_ui_canvas(OverlaySurface *surface, OverlayFont *font)
{
    float scale = fminf((float)surface->width / OVERLAY_UI_WIDTH, (float)surface->height / OVERLAY_UI_HEIGHT);
    int origin_x = (surface->width - (int)(OVERLAY_UI_WIDTH * scale)) / 2;
    int origin_y = (surface->height - (int)(OVERLAY_UI_HEIGHT * scale)) / 2;
    return (OverlayCanvas){surface, font, scale, origin_x, origin_y};
}

static int scaled(const OverlayCanvas *canvas, int value)
{
    return (int)lroundf(value * canvas->scale);
}

static int font_size(const OverlayCanvas *canvas, int size)
{
    int height = scaled(canvas, size);
    return height < 1 ? 1 : height > 256 ? 256 : height;
}

static void scale_shape(const OverlayCanvas *canvas, int *x, int *y, int *width, int *height, int *radius)
{
    *width = scaled(canvas, *x + *width) - scaled(canvas, *x);
    *height = scaled(canvas, *y + *height) - scaled(canvas, *y);
    *x = canvas->origin_x + scaled(canvas, *x);
    *y = canvas->origin_y + scaled(canvas, *y);
    *radius = scaled(canvas, *radius);
}

OverlayColor overlay_ui_color(uint32_t color, unsigned alpha)
{
    return (OverlayColor){(uint8_t)(color >> 16), (uint8_t)(color >> 8), (uint8_t)color, (uint8_t)alpha};
}

static void blend_pixel(OverlayCanvas *canvas, int x, int y, uint32_t color, unsigned alpha)
{
    OverlaySurface *surface = canvas->surface;
    if (alpha == 0 || !surface || x < 0 || y < 0 || x >= surface->width || y >= surface->height)
        return;
    overlay_blend_pixel(surface->pixels + (size_t)y * surface->stride + (size_t)x * 4,
                        overlay_ui_color(color, alpha));
}

static uint32_t mix(uint32_t from, uint32_t to, unsigned int amount) {
    uint32_t r = ((from >> 16 & 0xFF) * (255 - amount) + (to >> 16 & 0xFF) * amount) / 255;
    uint32_t g = ((from >> 8 & 0xFF) * (255 - amount) + (to >> 8 & 0xFF) * amount) / 255;
    uint32_t b = ((from & 0xFF) * (255 - amount) + (to & 0xFF) * amount) / 255;
    return r << 16 | g << 8 | b;
}

static unsigned gradient_index(float delta_x, float delta_y, float reach)
{
    const float position = sqrtf(delta_x * delta_x + delta_y * delta_y) / reach;
    return position < 0.45f
        ? (unsigned)(position / 0.45f * (GRADIENT_STEPS - 1))
        : GRADIENT_STEPS + (unsigned)(fminf((position - 0.45f) / 0.55f, 1.0f) * (GRADIENT_STEPS - 1));
}

static float gradient_reach(float center_x, float center_y, int height)
{
    const float bottom = height - center_y;
    return sqrtf(center_x * center_x + bottom * bottom);
}

static void cache_background(void)
{
    const float center_x = OVERLAY_UI_WIDTH * 0.78f;
    const float center_y = OVERLAY_UI_HEIGHT * 0.46f;
    const float reach = gradient_reach(center_x, center_y, OVERLAY_UI_HEIGHT);
    for (unsigned index = 0; index < GRADIENT_STEPS; ++index) {
        background_palette[index] = mix(OVERLAY_UI_CENTER, OVERLAY_UI_MIDDLE, index);
        background_palette[GRADIENT_STEPS + index] = mix(OVERLAY_UI_MIDDLE, OVERLAY_UI_EDGE, index);
    }
    for (int y = 0; y < OVERLAY_UI_HEIGHT; ++y)
        for (int x = 0; x < OVERLAY_UI_WIDTH; ++x)
            background_indices[y][x] = (uint16_t)gradient_index(x - center_x, y - center_y, reach);
}

static void draw_cached_background(OverlaySurface *surface, unsigned alpha)
{
    for (int y = 0; y < OVERLAY_UI_HEIGHT; ++y) {
        uint8_t *pixel = surface->pixels + (size_t)y * surface->stride;
        for (int x = 0; x < OVERLAY_UI_WIDTH; ++x, pixel += 4) {
            uint32_t color = background_palette[background_indices[y][x]];
            overlay_blend_pixel(pixel, overlay_ui_color(color, alpha));
        }
    }
}

void overlay_ui_background(OverlayCanvas *canvas, unsigned alpha)
{
    OverlaySurface *surface = canvas->surface;
    if (surface->width == OVERLAY_UI_WIDTH && surface->height == OVERLAY_UI_HEIGHT &&
        pthread_once(&background_once, cache_background) == 0) {
        draw_cached_background(surface, alpha);
        return;
    }
    const float center_x = surface->width * 0.78f;
    const float center_y = surface->height * 0.46f;
    const float reach = gradient_reach(center_x, center_y, surface->height);
    for (int y = 0; y < surface->height; ++y) {
        uint8_t *pixel = surface->pixels + (size_t)y * surface->stride;
        for (int x = 0; x < surface->width; ++x, pixel += 4) {
            const unsigned index = gradient_index(x - center_x, y - center_y, reach);
            const uint32_t color = index < GRADIENT_STEPS ? mix(OVERLAY_UI_CENTER, OVERLAY_UI_MIDDLE, index) :
                mix(OVERLAY_UI_MIDDLE, OVERLAY_UI_EDGE, index - GRADIENT_STEPS);
            overlay_blend_pixel(pixel, overlay_ui_color(color, alpha));
        }
    }
}

static float round_coverage(float px, float py, int x, int y, int w, int h, int radius) {
    float cx = px < x + radius ? x + radius : px > x + w - radius ? x + w - radius : px;
    float cy = py < y + radius ? y + radius : py > y + h - radius ? y + h - radius : py;
    float d = sqrtf((px - cx) * (px - cx) + (py - cy) * (py - cy));
    float coverage = radius + 0.5f - d;
    return coverage <= 0.0f ? 0.0f : coverage >= 1.0f ? 1.0f : coverage;
}

void overlay_ui_round(OverlayCanvas *canvas, int x, int y, int w, int h, int radius, uint32_t color, unsigned int alpha) {
    scale_shape(canvas, &x, &y, &w, &h, &radius);
    int y0 = y < 0 ? 0 : y;
    int y1 = y + h > canvas->surface->height ? canvas->surface->height : y + h;
    int x0 = x < 0 ? 0 : x;
    int x1 = x + w > canvas->surface->width ? canvas->surface->width : x + w;
    for (int py = y0; py < y1; py++) {
        for (int px = x0; px < x1; px++) {
            float coverage = radius > 0 ? round_coverage(px + 0.5f, py + 0.5f, x, y, w, h, radius) : 1.0f;
            blend_pixel(canvas, px, py, color, (unsigned int)(coverage * alpha));
        }
    }
}

void overlay_ui_stroke(OverlayCanvas *canvas, int x, int y, int w, int h, int radius, int thickness, uint32_t color,
    unsigned int alpha) {
    scale_shape(canvas, &x, &y, &w, &h, &radius);
    thickness = scaled(canvas, thickness);
    if (thickness < 1)
        return;
    int inner = radius > thickness ? radius - thickness : 0;
    for (int py = y; py < y + h; py++) {
        for (int px = x; px < x + w; px++) {
            float outer = round_coverage(px + 0.5f, py + 0.5f, x, y, w, h, radius);
            float hole = round_coverage(px + 0.5f, py + 0.5f, x + thickness, y + thickness, w - 2 * thickness,
                h - 2 * thickness, inner);
            float coverage = outer - hole;
            if (coverage > 0.0f) {
                blend_pixel(canvas, px, py, color, (unsigned int)(coverage * alpha));
            }
        }
    }
}

void overlay_ui_circle(OverlayCanvas *canvas, int cx, int cy, int radius, uint32_t color, unsigned int alpha) {
    overlay_ui_round(canvas, cx - radius, cy - radius, radius * 2, radius * 2, radius, color, alpha);
}

void overlay_ui_ring(OverlayCanvas *canvas, int cx, int cy, int radius, int thickness, uint32_t color, unsigned int alpha) {
    overlay_ui_stroke(canvas, cx - radius, cy - radius, radius * 2, radius * 2, radius, thickness, color, alpha);
}

void overlay_ui_focus(OverlayCanvas *canvas, int x, int y, int w, int h, int radius) {
    overlay_ui_round(canvas, x - 7, y - 7, w + 14, h + 14, radius + 7, OVERLAY_UI_FOCUS, 255);
    overlay_ui_round(canvas, x - 4, y - 4, w + 8, h + 8, radius + 4, OVERLAY_UI_GAP, 255);
    overlay_ui_round(canvas, x, y, w, h, radius, OVERLAY_UI_INK, 255);
}

int overlay_ui_text_width(const OverlayCanvas *canvas, const char *text, int size, OverlayFontWeight weight)
{
    int width = overlay_font_measure_weight(canvas->font, text, font_size(canvas, size), weight).width;
    return (int)lroundf(width / canvas->scale);
}

void overlay_ui_text(OverlayCanvas *canvas, const char *text, int size, OverlayFontWeight weight,
                     int x, int top, uint32_t color)
{
    if (canvas->surface)
        overlay_font_draw_weight(canvas->font, canvas->surface, canvas->origin_x + scaled(canvas, x),
                                 canvas->origin_y + scaled(canvas, top), text, font_size(canvas, size), weight,
                                 overlay_ui_color(color, 255));
}

static int line_top(const OverlayCanvas *canvas, int top, const OverlayTextStyle *style)
{
    int height = overlay_font_measure_weight(canvas->font, "", font_size(canvas, style->size), style->weight).height;
    height = (int)lroundf(height / canvas->scale);
    return top + (style->line_height - height) / 2;
}

void overlay_ui_line(OverlayCanvas *canvas, const char* line, const OverlayTextStyle* style, int x, int top, int width) {
    int left = style->centered ? x + (width - overlay_ui_text_width(canvas, line, style->size, style->weight)) / 2 : x;
    overlay_ui_text(canvas, line, style->size, style->weight, left,
        line_top(canvas, top, style), style->color);
}

size_t overlay_ui_character_size(const char *text)
{
    unsigned char first = (unsigned char)text[0];
    size_t length = first >= 0xF0 ? 4 : first >= 0xE0 ? 3 : first >= 0xC0 ? 2 : 1;
    for (size_t index = 1; index < length; ++index)
        if (((unsigned char)text[index] & 0xC0u) != 0x80u)
            return index;
    return length;
}

static size_t wrap_token_length(const char *text)
{
    size_t length = overlay_ui_character_size(text);
    if (*text == ' ' || (unsigned char)*text >= 0xE0)
        return length;
    while (text[length] && text[length] != ' ' && (unsigned char)text[length] < 0xE0) {
        size_t next = overlay_ui_character_size(text + length);
        if (length + next >= LINE_LIMIT)
            break;
        length += next;
    }
    return length;
}

int overlay_ui_wrap(OverlayCanvas *canvas, const char *text, const OverlayTextStyle *style, int x, int top, int width)
{
    char line[LINE_LIMIT];
    char token[LINE_LIMIT];
    size_t used = 0;
    int64_t line_width = 0;
    const int size = font_size(canvas, style->size);
    const int space_width = overlay_font_measure_weight(canvas->font, " ", size, style->weight).width;
    const float available = width * canvas->scale;
    for (const char *at = text; *at;) {
        bool space = *at == ' ';
        size_t length = wrap_token_length(at);
        memcpy(token, at, length);
        token[length] = '\0';
        at += length;
        int token_width = space ? space_width :
            overlay_font_measure_weight(canvas->font, token, size, style->weight).width;
        if (used && (used + length >= LINE_LIMIT || line_width + token_width > available)) {
            if (canvas->surface) {
                line[used] = '\0';
                overlay_ui_line(canvas, line, style, x, top, width);
            }
            top += style->line_height;
            used = 0;
            line_width = 0;
        }
        if (!used && space)
            continue;
        if (canvas->surface)
            memcpy(line + used, token, length);
        used += length;
        line_width += token_width;
    }
    if (used) {
        if (canvas->surface) {
            line[used] = '\0';
            overlay_ui_line(canvas, line, style, x, top, width);
        }
        top += style->line_height;
    }
    return top;
}

int overlay_ui_wrapped_height(const OverlayCanvas *canvas, const char *text, const OverlayTextStyle *style, int width)
{
    OverlayCanvas measure = *canvas;
    measure.surface = NULL;
    return overlay_ui_wrap(&measure, text, style, 0, 0, width);
}

void overlay_ui_picture(OverlayCanvas *canvas, const OverlaySurface *source, int left, int top, int size, int radius)
{
    if (!overlay_surface_valid(source))
        return;
    int height = size;
    scale_shape(canvas, &left, &top, &size, &height, &radius);
    for (int y = 0; y < height; ++y) {
        size_t source_y = (size_t)y * source->height / height;
        const uint8_t *row = source->pixels + source_y * source->stride;
        for (int x = 0; x < size; ++x) {
            size_t source_x = (size_t)x * source->width / size;
            const uint8_t *pixel = row + source_x * 4;
            float coverage = round_coverage(x + 0.5f, y + 0.5f, 0, 0, size, height, radius);
            uint32_t color = (uint32_t)pixel[0] << 16 | (uint32_t)pixel[1] << 8 | pixel[2];
            blend_pixel(canvas, left + x, top + y, color, (unsigned)(coverage * pixel[3]));
        }
    }
}

unsigned overlay_ui_language_index(const char *language)
{
    static const char *const languages[] = {
        "ru", "en", "zh-Hans", "ja", "ko", "zh-Hant", "fr", "fr-CA", "de", "it", "es",
        "es-419", "nl", "pt", "pt-BR",
    };
    if (language && strcmp(language, "auto") == 0)
        language = overlay_system_language();
    for (unsigned index = 0; language && index < sizeof(languages) / sizeof(*languages); ++index)
        if (strcmp(language, languages[index]) == 0)
            return index;
    return 1;
}
