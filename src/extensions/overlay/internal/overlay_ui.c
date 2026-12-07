#include "overlay_ui.h"

#include <math.h>
#include <pthread.h>
#include <string.h>

enum { LINE_LIMIT = 512, GRADIENT_STEPS = 256 };

_Static_assert(sizeof(OverlayColor) == 4, "Expected packed RGBA pixels");

static pthread_mutex_t background_lock = PTHREAD_MUTEX_INITIALIZER;
static OverlayColor background[OVERLAY_UI_HEIGHT][OVERLAY_UI_WIDTH];
static unsigned background_alpha;

int overlay_font_line_height(OverlayFont *font, int size, OverlayFontWeight weight);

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

static void cache_background(unsigned alpha)
{
    const float center_x = OVERLAY_UI_WIDTH * 0.78f;
    const float center_y = OVERLAY_UI_HEIGHT * 0.46f;
    const float reach = gradient_reach(center_x, center_y, OVERLAY_UI_HEIGHT);
    OverlayColor palette[2 * GRADIENT_STEPS];
    for (unsigned index = 0; index < GRADIENT_STEPS; ++index) {
        palette[index] = overlay_ui_color(mix(OVERLAY_UI_CENTER, OVERLAY_UI_MIDDLE, index), alpha);
        palette[GRADIENT_STEPS + index] = overlay_ui_color(mix(OVERLAY_UI_MIDDLE, OVERLAY_UI_EDGE, index), alpha);
    }
    for (int y = 0; y < OVERLAY_UI_HEIGHT; ++y)
        for (int x = 0; x < OVERLAY_UI_WIDTH; ++x)
            background[y][x] = palette[gradient_index(x - center_x, y - center_y, reach)];
}

static void draw_cached_background(OverlaySurface *surface, unsigned alpha)
{
    static const uint8_t clear_row[sizeof(background[0])];
    if (!background_alpha)
        cache_background(alpha);
    else if (background_alpha != alpha)
        for (int y = 0; y < OVERLAY_UI_HEIGHT; ++y)
            for (int x = 0; x < OVERLAY_UI_WIDTH; ++x)
                background[y][x].alpha = (uint8_t)alpha;
    background_alpha = alpha;
    if (alpha == UINT8_MAX && surface->stride == sizeof(background[0])) {
        memcpy(surface->pixels, background, sizeof(background));
        return;
    }
    for (int y = 0; y < OVERLAY_UI_HEIGHT; ++y) {
        uint8_t *row = surface->pixels + (size_t)y * surface->stride;
        if (alpha == UINT8_MAX || memcmp(row, clear_row, sizeof(clear_row)) == 0) {
            memcpy(row, background[y], sizeof(clear_row));
            continue;
        }
        for (int x = 0; x < OVERLAY_UI_WIDTH; ++x)
            overlay_blend_pixel(row + (size_t)x * sizeof(OverlayColor), background[y][x]);
    }
}

void overlay_ui_background(OverlayCanvas *canvas, unsigned alpha)
{
    OverlaySurface *surface = canvas->surface;
    alpha = (uint8_t)alpha;
    if (!alpha)
        return;
    if (surface->width == OVERLAY_UI_WIDTH && surface->height == OVERLAY_UI_HEIGHT &&
        pthread_mutex_lock(&background_lock) == 0) {
        draw_cached_background(surface, alpha);
        pthread_mutex_unlock(&background_lock);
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

typedef struct RoundedBox {
    int x, y, width, height, radius;
} RoundedBox;

static RoundedBox scaled_box(OverlayCanvas *canvas, int x, int y, int width, int height, int radius)
{
    scale_shape(canvas, &x, &y, &width, &height, &radius);
    return (RoundedBox){x, y, width, height, radius};
}

static int maximum(int a, int b)
{
    return a > b ? a : b;
}

static int minimum(int a, int b)
{
    return a < b ? a : b;
}

static float box_coverage(RoundedBox box, int x, int y)
{
    if (x < box.x || x >= box.x + box.width || y < box.y || y >= box.y + box.height)
        return 0;
    if (box.radius <= 0 || (x >= box.x + box.radius && x < box.x + box.width - box.radius) ||
        (y >= box.y + box.radius && y < box.y + box.height - box.radius))
        return 1;
    return round_coverage(x + 0.5f, y + 0.5f, box.x, box.y, box.width, box.height, box.radius);
}

static int corner_inset(RoundedBox box, int y)
{
    return y < box.y + box.radius || y >= box.y + box.height - box.radius ? box.radius : 0;
}

static void fill_span(uint8_t *row, int left, int right, OverlayColor color)
{
    if (left >= right)
        return;
    uint8_t *pixel = row + (size_t)left * sizeof(color);
    if (color.alpha == UINT8_MAX) {
        for (int x = left; x < right; ++x, pixel += sizeof(color))
            memcpy(pixel, &color, sizeof(color));
    } else {
        for (int x = left; x < right; ++x, pixel += sizeof(color))
            overlay_blend_pixel(pixel, color);
    }
}

static void draw_edges(uint8_t *row, int y, int left, int right, RoundedBox box,
                       const RoundedBox *hole, OverlayColor color)
{
    for (int x = left; x < right; ++x) {
        float coverage = box_coverage(box, x, y);
        if (hole)
            coverage -= box_coverage(*hole, x, y);
        if (coverage > 0) {
            OverlayColor edge = color;
            edge.alpha = (uint8_t)(coverage * color.alpha);
            overlay_blend_pixel(row + (size_t)x * sizeof(color), edge);
        }
    }
}

static void draw_span(uint8_t *row, int y, int left, int right, RoundedBox box,
                      const RoundedBox *hole, OverlayColor color)
{
    if (hole && y >= hole->y && y < hole->y + hole->height) {
        draw_edges(row, y, left, right, box, hole, color);
        return;
    }
    int inset = corner_inset(box, y);
    int middle_left = minimum(right, maximum(left, box.x + inset));
    int middle_right = maximum(middle_left, minimum(right, box.x + box.width - inset));
    draw_edges(row, y, left, middle_left, box, NULL, color);
    fill_span(row, middle_left, middle_right, color);
    draw_edges(row, y, middle_right, right, box, NULL, color);
}

static void draw_box(OverlayCanvas *canvas, RoundedBox box, const RoundedBox *skip,
                     const RoundedBox *hole, OverlayColor color)
{
    OverlaySurface *surface = canvas->surface;
    int left = maximum(0, box.x);
    int right = minimum(surface->width, box.x + box.width);
    int bottom = minimum(surface->height, box.y + box.height);
    for (int y = maximum(0, box.y); y < bottom; ++y) {
        uint8_t *row = surface->pixels + (size_t)y * surface->stride;
        if (skip && y >= skip->y && y < skip->y + skip->height) {
            int inset = corner_inset(*skip, y);
            int start = maximum(left, skip->x + inset);
            int end = minimum(right, skip->x + skip->width - inset);
            if (start < end) {
                draw_span(row, y, left, start, box, hole, color);
                draw_span(row, y, end, right, box, hole, color);
                continue;
            }
        }
        draw_span(row, y, left, right, box, hole, color);
    }
}

void overlay_ui_round(OverlayCanvas *canvas, int x, int y, int w, int h, int radius, uint32_t color, unsigned alpha)
{
    draw_box(canvas, scaled_box(canvas, x, y, w, h, radius), NULL, NULL, overlay_ui_color(color, alpha));
}

void overlay_ui_stroke(OverlayCanvas *canvas, int x, int y, int w, int h, int radius, int thickness,
                       uint32_t color, unsigned alpha)
{
    RoundedBox box = scaled_box(canvas, x, y, w, h, radius);
    thickness = scaled(canvas, thickness);
    if (thickness < 1)
        return;
    RoundedBox hole = {box.x + thickness, box.y + thickness, box.width - 2 * thickness,
                       box.height - 2 * thickness, maximum(0, box.radius - thickness)};
    draw_box(canvas, box, &hole, &hole, overlay_ui_color(color, alpha));
}

void overlay_ui_circle(OverlayCanvas *canvas, int cx, int cy, int radius, uint32_t color, unsigned int alpha) {
    overlay_ui_round(canvas, cx - radius, cy - radius, radius * 2, radius * 2, radius, color, alpha);
}

void overlay_ui_ring(OverlayCanvas *canvas, int cx, int cy, int radius, int thickness, uint32_t color, unsigned int alpha) {
    overlay_ui_stroke(canvas, cx - radius, cy - radius, radius * 2, radius * 2, radius, thickness, color, alpha);
}

void overlay_ui_focus(OverlayCanvas *canvas, int x, int y, int w, int h, int radius) {
    RoundedBox focus = scaled_box(canvas, x - 7, y - 7, w + 14, h + 14, radius + 7);
    RoundedBox gap = scaled_box(canvas, x - 4, y - 4, w + 8, h + 8, radius + 4);
    RoundedBox face = scaled_box(canvas, x, y, w, h, radius);
    draw_box(canvas, focus, &gap, NULL, overlay_ui_color(OVERLAY_UI_FOCUS, 255));
    draw_box(canvas, gap, &face, NULL, overlay_ui_color(OVERLAY_UI_GAP, 255));
    draw_box(canvas, face, NULL, NULL, overlay_ui_color(OVERLAY_UI_INK, 255));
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
    int height = overlay_font_line_height(canvas->font, font_size(canvas, style->size), style->weight);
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

static int wrap_text(OverlayCanvas *canvas, const char *text, const OverlayTextStyle *style,
                     int x, int top, int width, char *lines)
{
    char line[LINE_LIMIT];
    char *output = lines ? lines : line;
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
            output[used] = '\0';
            if (lines)
                output += used + 1;
            else if (canvas->surface)
                overlay_ui_line(canvas, output, style, x, top, width);
            top += style->line_height;
            used = 0;
            line_width = 0;
        }
        if (!used && space)
            continue;
        if (lines || canvas->surface)
            memcpy(output + used, token, length);
        used += length;
        line_width += token_width;
    }
    if (used) {
        output[used] = '\0';
        if (!lines && canvas->surface)
            overlay_ui_line(canvas, output, style, x, top, width);
        top += style->line_height;
    }
    return top;
}

int overlay_ui_wrap(OverlayCanvas *canvas, const char *text, const OverlayTextStyle *style, int x, int top, int width)
{
    return wrap_text(canvas, text, style, x, top, width, NULL);
}

int overlay_ui_format_lines(OverlayCanvas *canvas, const char *text, const OverlayTextStyle *style, int width,
                            char *lines)
{
    return wrap_text(canvas, text, style, 0, 0, width, lines);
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
