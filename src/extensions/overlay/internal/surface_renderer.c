#include "overlay_surface.h"

enum {
    RED_CHANNEL,
    GREEN_CHANNEL,
    BLUE_CHANNEL,
    ALPHA_CHANNEL,
    RGBA_BYTES_PER_PIXEL,
    ALPHA_OPAQUE = 255,
    UTF8_ASCII_LIMIT = 128,
    UTF8_FIRST_TWO_BYTES = 0xc2,
    UTF8_FIRST_THREE_BYTES = 0xe0,
    UTF8_FIRST_FOUR_BYTES = 0xf0,
    UTF8_LAST_FOUR_BYTES = 0xf4,
    UTF8_CONTINUATION_MASK = 0xc0,
    UTF8_CONTINUATION_TAG = 0x80,
};

typedef struct ClipBounds {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
} ClipBounds;

static const uint8_t bitmap_glyphs[UTF8_ASCII_LIMIT][OVERLAY_GLYPH_HEIGHT] = {
    ['!'] = {4, 4, 4, 4, 4, 0, 4},
    ['"'] = {10, 10, 10, 0, 0, 0, 0},
    ['#'] = {10, 10, 31, 10, 31, 10, 10},
    ['$'] = {4, 15, 20, 14, 5, 30, 4},
    ['%'] = {17, 2, 4, 8, 17, 0, 0},
    ['&'] = {12, 18, 20, 8, 21, 18, 13},
    ['\''] = {4, 4, 8, 0, 0, 0, 0},
    ['('] = {2, 4, 8, 8, 8, 4, 2},
    [')'] = {8, 4, 2, 2, 2, 4, 8},
    ['*'] = {0, 21, 14, 31, 14, 21, 0},
    ['+'] = {0, 4, 4, 31, 4, 4, 0},
    [','] = {0, 0, 0, 0, 0, 4, 8},
    ['-'] = {0, 0, 0, 31, 0, 0, 0},
    ['.'] = {0, 0, 0, 0, 0, 0, 4},
    ['/'] = {1, 2, 2, 4, 8, 8, 16},
    ['0'] = {14, 17, 19, 21, 25, 17, 14},
    ['1'] = {4, 12, 4, 4, 4, 4, 14},
    ['2'] = {14, 17, 1, 2, 4, 8, 31},
    ['3'] = {30, 1, 1, 14, 1, 1, 30},
    ['4'] = {2, 6, 10, 18, 31, 2, 2},
    ['5'] = {31, 16, 16, 30, 1, 17, 14},
    ['6'] = {6, 8, 16, 30, 17, 17, 14},
    ['7'] = {31, 1, 2, 4, 8, 8, 8},
    ['8'] = {14, 17, 17, 14, 17, 17, 14},
    ['9'] = {14, 17, 17, 15, 1, 2, 12},
    [':'] = {0, 0, 4, 0, 4, 0, 0},
    [';'] = {0, 0, 4, 0, 0, 4, 8},
    ['<'] = {2, 4, 8, 16, 8, 4, 2},
    ['='] = {0, 0, 31, 0, 31, 0, 0},
    ['>'] = {8, 4, 2, 1, 2, 4, 8},
    ['?'] = {14, 17, 1, 2, 4, 0, 4},
    ['@'] = {14, 17, 23, 21, 23, 16, 14},
    ['A'] = {14, 17, 17, 31, 17, 17, 17},
    ['B'] = {30, 17, 17, 30, 17, 17, 30},
    ['C'] = {14, 17, 16, 16, 16, 17, 14},
    ['D'] = {28, 18, 17, 17, 17, 18, 28},
    ['E'] = {31, 16, 16, 30, 16, 16, 31},
    ['F'] = {31, 16, 16, 30, 16, 16, 16},
    ['G'] = {14, 17, 16, 23, 17, 17, 15},
    ['H'] = {17, 17, 17, 31, 17, 17, 17},
    ['I'] = {14, 4, 4, 4, 4, 4, 14},
    ['J'] = {7, 2, 2, 2, 2, 18, 12},
    ['K'] = {17, 18, 20, 24, 20, 18, 17},
    ['L'] = {16, 16, 16, 16, 16, 16, 31},
    ['M'] = {17, 27, 21, 21, 17, 17, 17},
    ['N'] = {17, 25, 21, 19, 17, 17, 17},
    ['O'] = {14, 17, 17, 17, 17, 17, 14},
    ['P'] = {30, 17, 17, 30, 16, 16, 16},
    ['Q'] = {14, 17, 17, 17, 21, 18, 13},
    ['R'] = {30, 17, 17, 30, 20, 18, 17},
    ['S'] = {15, 16, 16, 14, 1, 1, 30},
    ['T'] = {31, 4, 4, 4, 4, 4, 4},
    ['U'] = {17, 17, 17, 17, 17, 17, 14},
    ['V'] = {17, 17, 17, 17, 17, 10, 4},
    ['W'] = {17, 17, 17, 21, 21, 27, 17},
    ['X'] = {17, 17, 10, 4, 10, 17, 17},
    ['Y'] = {17, 17, 10, 4, 4, 4, 4},
    ['Z'] = {31, 1, 2, 4, 8, 16, 31},
    ['['] = {14, 8, 8, 8, 8, 8, 14},
    ['\\'] = {16, 8, 8, 4, 2, 2, 1},
    [']'] = {14, 2, 2, 2, 2, 2, 14},
    ['^'] = {4, 10, 17, 0, 0, 0, 0},
    ['_'] = {0, 0, 0, 0, 0, 0, 31},
    ['`'] = {8, 4, 0, 0, 0, 0, 0},
    ['{'] = {2, 4, 4, 8, 4, 4, 2},
    ['|'] = {4, 4, 4, 4, 4, 4, 4},
    ['}'] = {8, 4, 4, 2, 4, 4, 8},
    ['~'] = {0, 0, 8, 21, 2, 0, 0},
};

static int64_t minimum(int64_t first, int64_t second)
{
    return first < second ? first : second;
}

static int64_t maximum(int64_t first, int64_t second)
{
    return first > second ? first : second;
}

bool overlay_surface_valid(const OverlaySurface *surface)
{
    if (!surface || !surface->pixels || surface->width <= 0 || surface->height <= 0 ||
        (uint64_t)surface->width * RGBA_BYTES_PER_PIXEL > SIZE_MAX) {
        return false;
    }
    size_t row_size = (size_t)surface->width * RGBA_BYTES_PER_PIXEL;
    return surface->stride >= row_size && surface->capacity >= row_size &&
           (size_t)(surface->height - 1) <= (surface->capacity - row_size) / surface->stride;
}

static ClipBounds surface_clip(const OverlaySurface *surface, OverlayRect rectangle)
{
    return (ClipBounds){
        (int32_t)maximum(0, rectangle.x),
        (int32_t)maximum(0, rectangle.y),
        (int32_t)minimum(surface->width, (int64_t)rectangle.x + rectangle.width),
        (int32_t)minimum(surface->height, (int64_t)rectangle.y + rectangle.height),
    };
}

void overlay_blend_pixel(uint8_t *pixel, OverlayColor color)
{
    if (color.alpha == 0)
        return;
    if (color.alpha == ALPHA_OPAQUE || pixel[ALPHA_CHANNEL] == 0) {
        pixel[RED_CHANNEL] = color.red;
        pixel[GREEN_CHANNEL] = color.green;
        pixel[BLUE_CHANNEL] = color.blue;
        pixel[ALPHA_CHANNEL] = color.alpha;
        return;
    }
    uint32_t source_weight = color.alpha * ALPHA_OPAQUE;
    uint32_t target_weight = pixel[ALPHA_CHANNEL] * (ALPHA_OPAQUE - color.alpha);
    uint32_t alpha_weight = source_weight + target_weight;
    pixel[RED_CHANNEL] = (uint8_t)((color.red * source_weight + pixel[RED_CHANNEL] * target_weight) / alpha_weight);
    pixel[GREEN_CHANNEL] =
        (uint8_t)((color.green * source_weight + pixel[GREEN_CHANNEL] * target_weight) / alpha_weight);
    pixel[BLUE_CHANNEL] = (uint8_t)((color.blue * source_weight + pixel[BLUE_CHANNEL] * target_weight) / alpha_weight);
    pixel[ALPHA_CHANNEL] = (uint8_t)((alpha_weight + ALPHA_OPAQUE / 2) / ALPHA_OPAQUE);
}

static void fill_clipped(OverlaySurface *surface, ClipBounds clip, OverlayColor color)
{
    if (clip.left >= clip.right || clip.top >= clip.bottom || color.alpha == 0) {
        return;
    }
    for (int32_t row = clip.top; row < clip.bottom; ++row) {
        uint8_t *pixel = surface->pixels + (size_t)row * surface->stride + (size_t)clip.left * RGBA_BYTES_PER_PIXEL;
        for (int32_t column = clip.left; column < clip.right; ++column) {
            overlay_blend_pixel(pixel, color);
            pixel += RGBA_BYTES_PER_PIXEL;
        }
    }
}

RuntimeStatus overlay_surface_blit(OverlaySurface *surface, OverlayRect rectangle, const OverlaySurface *image)
{
    if (!overlay_surface_valid(surface) || !overlay_surface_valid(image) ||
        rectangle.width < 0 || rectangle.height < 0 || surface->pixels == image->pixels)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (!rectangle.width || !rectangle.height)
        return RUNTIME_STATUS_OK;
    ClipBounds clipped = surface_clip(surface, rectangle);
    for (int32_t row = clipped.top; row < clipped.bottom; ++row) {
        size_t source_y = (size_t)(((int64_t)row - rectangle.y) * image->height / rectangle.height);
        const uint8_t *source = image->pixels + source_y * image->stride;
        uint8_t *target = surface->pixels + (size_t)row * surface->stride;
        for (int32_t column = clipped.left; column < clipped.right; ++column) {
            size_t source_x = (size_t)(((int64_t)column - rectangle.x) * image->width / rectangle.width);
            const uint8_t *pixel = source + source_x * RGBA_BYTES_PER_PIXEL;
            overlay_blend_pixel(target + (size_t)column * RGBA_BYTES_PER_PIXEL,
                                (OverlayColor){pixel[RED_CHANNEL], pixel[GREEN_CHANNEL],
                                               pixel[BLUE_CHANNEL], pixel[ALPHA_CHANNEL]});
        }
    }
    return RUNTIME_STATUS_OK;
}

void overlay_fill_rectangle(OverlaySurface *surface, OverlayRect rectangle, OverlayColor color)
{
    fill_clipped(surface, surface_clip(surface, rectangle), color);
}

RuntimeStatus overlay_surface_fill_rect(OverlaySurface *surface, OverlayRect rectangle, OverlayColor color)
{
    if (!overlay_surface_valid(surface) || rectangle.width < 0 || rectangle.height < 0) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    overlay_fill_rectangle(surface, rectangle, color);
    return RUNTIME_STATUS_OK;
}

static uint8_t next_glyph(const char **text)
{
    uint8_t first = (uint8_t)**text;
    ++*text;
    if (first < UTF8_ASCII_LIMIT) {
        return first;
    }
    if (first < UTF8_FIRST_TWO_BYTES || first > UTF8_LAST_FOUR_BYTES) {
        return '?';
    }
    size_t remaining = first >= UTF8_FIRST_FOUR_BYTES ? 3u : first >= UTF8_FIRST_THREE_BYTES ? 2u : 1u;
    while (remaining > 0 && ((uint8_t)**text & UTF8_CONTINUATION_MASK) == UTF8_CONTINUATION_TAG) {
        ++*text;
        --remaining;
    }
    return '?';
}

static void draw_glyph(OverlaySurface *surface, ClipBounds clip, int64_t x, int64_t y,
                       uint8_t character, int32_t scale, OverlayColor color)
{
    if (character >= 'a' && character <= 'z') {
        character = (uint8_t)(character - 'a' + 'A');
    }
    if (character < ' ' || character > '~') {
        character = '?';
    }
    const uint8_t *glyph = bitmap_glyphs[character];
    for (int32_t row = 0; row < OVERLAY_GLYPH_HEIGHT; ++row) {
        int64_t top = y + (int64_t)row * scale;
        if (top >= clip.bottom) {
            break;
        }
        for (int32_t column = 0; column < OVERLAY_GLYPH_WIDTH; ++column) {
            if (!(glyph[row] & (1u << (OVERLAY_GLYPH_WIDTH - 1 - column)))) {
                continue;
            }
            int64_t left = x + (int64_t)column * scale;
            int64_t clipped_left = maximum(clip.left, left);
            int64_t clipped_top = maximum(clip.top, top);
            int64_t clipped_right = minimum(clip.right, left + scale);
            int64_t clipped_bottom = minimum(clip.bottom, top + scale);
            if (clipped_left < clipped_right && clipped_top < clipped_bottom) {
                fill_clipped(surface, (ClipBounds){(int32_t)clipped_left, (int32_t)clipped_top,
                                                   (int32_t)clipped_right, (int32_t)clipped_bottom}, color);
            }
        }
    }
}

void overlay_draw_text(OverlaySurface *surface, OverlayRect rectangle, const char *text,
                       int32_t scale, OverlayColor color)
{
    ClipBounds clip = surface_clip(surface, rectangle);
    if (clip.left >= clip.right || clip.top >= clip.bottom || color.alpha == 0) {
        return;
    }
    int64_t glyph_width = (int64_t)OVERLAY_GLYPH_WIDTH * scale;
    int64_t advance = (OVERLAY_GLYPH_WIDTH + OVERLAY_GLYPH_SPACING) * (int64_t)scale;
    int64_t line_height = (OVERLAY_GLYPH_HEIGHT + OVERLAY_GLYPH_SPACING) * (int64_t)scale;
    int64_t right = (int64_t)rectangle.x + rectangle.width;
    int64_t x = rectangle.x;
    int64_t y = rectangle.y;
    while (*text && y < clip.bottom) {
        uint8_t character = next_glyph(&text);
        if (character == '\n' || (x != rectangle.x && x + glyph_width > right)) {
            x = rectangle.x;
            y += line_height;
        }
        if (character == '\n' || y >= clip.bottom) {
            continue;
        }
        if (x + glyph_width > clip.left && x < clip.right) {
            draw_glyph(surface, clip, x, y, character, scale, color);
        }
        x += advance;
    }
}

RuntimeStatus overlay_surface_draw_text(OverlaySurface *surface, OverlayRect rectangle,
                                        const char *text, int32_t scale, OverlayColor color)
{
    if (!overlay_surface_valid(surface) || !text || scale <= 0 || rectangle.width < 0 || rectangle.height < 0) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    overlay_draw_text(surface, rectangle, text, scale, color);
    return RUNTIME_STATUS_OK;
}
