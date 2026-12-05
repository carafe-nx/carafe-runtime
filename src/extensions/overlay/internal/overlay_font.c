#include "overlay_surface.h"

#include <stdlib.h>
#include <string.h>

enum { MINIMUM_FONT_HEIGHT = 1, MAXIMUM_FONT_HEIGHT = 256 };

#ifdef CARAFE_OVERLAY_HAS_FREETYPE
#include <ft2build.h>
#include FT_FREETYPE_H

#ifdef __SWITCH__
#include <switch/services/pl.h>
#endif

enum {
    FONT_METRIC_UNIT = 64,
    COLOR_OPAQUE = 255,
    PIXEL_BYTES = 4,
    UTF8_PAYLOAD_MASK = 0x3f,
    UTF8_CONTINUATION = 0x80,
    UTF8_REPLACEMENT = 0xfffd
};

struct OverlayFont {
    FT_Library library;
    FT_Face face;
#ifdef __SWITCH__
    FT_Face fallback[PlSharedFontType_Total];
    unsigned attempted_faces;
    bool service_attempted;
    bool service_ready;
    PlSharedFontType preferred;
#endif
};

#ifdef __SWITCH__
static FT_Face shared_face(OverlayFont *font, PlSharedFontType type)
{
    unsigned mask = 1u << type;
    if (font->attempted_faces & mask)
        return font->fallback[type];
    font->attempted_faces |= mask;
    if (!font->service_attempted) {
        font->service_attempted = true;
        font->service_ready = R_SUCCEEDED(plInitialize(PlServiceType_User));
    }
    if (!font->service_ready)
        return NULL;
    PlFontData data;
    if (R_FAILED(plGetSharedFontByType(&data, type)) || !data.address || !data.size)
        return NULL;
    FT_Face face;
    if (FT_New_Memory_Face(font->library, data.address, data.size, 0, &face))
        return NULL;
    if (FT_Select_Charmap(face, FT_ENCODING_UNICODE)) {
        FT_Done_Face(face);
        return NULL;
    }
    font->fallback[type] = face;
    return face;
}

static bool cjk_character(uint32_t codepoint)
{
    return (codepoint >= 0x1100 && codepoint <= 0x11ff) || (codepoint >= 0x2e80 && codepoint <= 0x9fff) ||
           (codepoint >= 0xa960 && codepoint <= 0xa97f) || (codepoint >= 0xac00 && codepoint <= 0xd7ff) ||
           (codepoint >= 0xf900 && codepoint <= 0xfaff) || (codepoint >= 0xff00 && codepoint <= 0xffef) ||
           (codepoint >= 0x20000 && codepoint <= 0x3ffff);
}

static FT_Face shared_glyph(OverlayFont *font, PlSharedFontType type, uint32_t codepoint)
{
    FT_Face face = shared_face(font, type);
    return face && FT_Get_Char_Index(face, codepoint) ? face : NULL;
}
#endif

void overlay_font_select_language(OverlayFont *font, const char *language)
{
#ifdef __SWITCH__
    if (!font || !language)
        return;
    font->preferred = PlSharedFontType_Standard;
    if (strcmp(language, "zh-Hans") == 0 || strcmp(language, "zh-CN") == 0)
        font->preferred = PlSharedFontType_ChineseSimplified;
    else if (strcmp(language, "zh-Hant") == 0 || strcmp(language, "zh-TW") == 0)
        font->preferred = PlSharedFontType_ChineseTraditional;
    else if (strncmp(language, "ko", 2) == 0)
        font->preferred = PlSharedFontType_KO;
#else
    (void)font;
    (void)language;
#endif
}

static FT_Face glyph_face(OverlayFont *font, FT_Face primary, uint32_t codepoint)
{
#ifdef __SWITCH__
    if (font->preferred != PlSharedFontType_Standard && cjk_character(codepoint)) {
        FT_Face face = shared_glyph(font, font->preferred, codepoint);
        if (!face && font->preferred == PlSharedFontType_ChineseSimplified)
            face = shared_glyph(font, PlSharedFontType_ExtChineseSimplified, codepoint);
        if (face)
            return face;
    }
    if (!FT_Get_Char_Index(primary, codepoint)) {
        for (PlSharedFontType type = PlSharedFontType_Standard; type < PlSharedFontType_Total; ++type) {
            FT_Face face = shared_glyph(font, type, codepoint);
            if (face)
                return face;
        }
    }
#else
    (void)font;
    (void)codepoint;
#endif
    return primary;
}

RuntimeStatus overlay_font_load(const char *path, OverlayFont **out_font)
{
    if (!out_font || (path && !*path))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_font = NULL;
    OverlayFont *font = calloc(1, sizeof(*font));
    if (!font)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    FT_Error error = FT_Init_FreeType(&font->library);
    if (!error)
        error = FT_New_Face(font->library, path ? path : OVERLAY_PACKAGED_FONT, 0, &font->face);
#ifdef __SWITCH__
    if (error == FT_Err_Cannot_Open_Resource && !path && font->library &&
        shared_face(font, PlSharedFontType_Standard))
        error = FT_Err_Ok;
#endif
    if (!error && font->face)
        error = FT_Select_Charmap(font->face, FT_ENCODING_UNICODE);
    if (error) {
        overlay_font_destroy(font);
        if (error == FT_Err_Cannot_Open_Resource)
            return RUNTIME_STATUS_NOT_FOUND;
        return error == FT_Err_Out_Of_Memory ? RUNTIME_STATUS_OUT_OF_MEMORY : RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    *out_font = font;
    return RUNTIME_STATUS_OK;
}

void overlay_font_destroy(OverlayFont *font)
{
    if (!font)
        return;
    if (font->face)
        FT_Done_Face(font->face);
#ifdef __SWITCH__
    for (size_t index = 0; index < PlSharedFontType_Total; ++index) {
        if (font->fallback[index])
            FT_Done_Face(font->fallback[index]);
    }
    if (font->service_ready)
        plExit();
#endif
    if (font->library)
        FT_Done_FreeType(font->library);
    free(font);
}

static uint32_t next_codepoint(const char **text)
{
    uint8_t lead = (uint8_t)*(*text)++;
    if (lead < UTF8_CONTINUATION)
        return lead;
    if (lead < 0xc2 || lead > 0xf4)
        return UTF8_REPLACEMENT;
    unsigned remaining = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
    uint32_t minimum = remaining == 1 ? 0x80 : remaining == 2 ? 0x800 : 0x10000;
    uint32_t codepoint = lead & (0x7fu >> (remaining + 1));
    for (unsigned index = 0; index < remaining; ++index) {
        uint8_t next = (uint8_t)**text;
        if ((next & ~UTF8_PAYLOAD_MASK) != UTF8_CONTINUATION)
            return UTF8_REPLACEMENT;
        ++*text;
        codepoint = (codepoint << 6) | (next & UTF8_PAYLOAD_MASK);
    }
    if (codepoint < minimum || codepoint > 0x10ffff || (codepoint >= 0xd800 && codepoint <= 0xdfff))
        return UTF8_REPLACEMENT;
    return codepoint;
}

static void paint_bitmap(OverlaySurface *surface, OverlayRect rectangle, const FT_Bitmap *bitmap,
                         int64_t left, int64_t top, OverlayColor color)
{
    if (bitmap->pixel_mode != FT_PIXEL_MODE_GRAY || bitmap->num_grays < 2)
        return;
    int64_t right = (int64_t)rectangle.x + rectangle.width;
    int64_t bottom = (int64_t)rectangle.y + rectangle.height;
    for (unsigned row = 0; row < bitmap->rows; ++row) {
        int64_t y = top + row;
        if (y < 0 || y < rectangle.y || y >= surface->height || y >= bottom)
            continue;
        const uint8_t *source = bitmap->buffer + (ptrdiff_t)row * bitmap->pitch;
        for (unsigned column = 0; column < bitmap->width; ++column) {
            int64_t x = left + column;
            if (x < 0 || x < rectangle.x || x >= surface->width || x >= right)
                continue;
            OverlayColor pixel_color = color;
            pixel_color.alpha = (uint8_t)(color.alpha * source[column] / (bitmap->num_grays - 1));
            uint8_t *pixel = surface->pixels + (size_t)y * surface->stride + (size_t)x * PIXEL_BYTES;
            overlay_blend_pixel(pixel, pixel_color);
        }
    }
}

static RuntimeStatus draw_face(OverlayFont *font, OverlaySurface *surface, OverlayRect rectangle,
                               const char *text, int32_t pixel_height, OverlayColor color)
{
    FT_Face primary = font->face;
#ifdef __SWITCH__
    if (!primary)
        primary = shared_face(font, PlSharedFontType_Standard);
#endif
    if (!primary || FT_Set_Pixel_Sizes(primary, 0, (FT_UInt)pixel_height))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    int64_t line_height = primary->size->metrics.height / FONT_METRIC_UNIT;
    if (line_height < 1)
        line_height = pixel_height;
    int64_t x = rectangle.x;
    int64_t y = (int64_t)rectangle.y + primary->size->metrics.ascender / FONT_METRIC_UNIT;
    int64_t right = (int64_t)rectangle.x + rectangle.width;
    int64_t bottom = (int64_t)rectangle.y + rectangle.height;
    while (*text && y - line_height < bottom && y - line_height < surface->height) {
        uint32_t codepoint = next_codepoint(&text);
        if (codepoint == '\n') {
            x = rectangle.x;
            y += line_height;
            continue;
        }
        FT_Face face = glyph_face(font, primary, codepoint);
        if (face != primary && face->size->metrics.y_ppem != pixel_height &&
            FT_Set_Pixel_Sizes(face, 0, (FT_UInt)pixel_height))
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        FT_UInt glyph = FT_Get_Char_Index(face, codepoint);
        if (!glyph)
            glyph = FT_Get_Char_Index(face, '?');
        if (FT_Load_Glyph(face, glyph, FT_LOAD_RENDER))
            return RUNTIME_STATUS_IO_ERROR;
        FT_GlyphSlot slot = face->glyph;
        int64_t advance = slot->advance.x / FONT_METRIC_UNIT;
        if (x != rectangle.x && x + advance > right) {
            x = rectangle.x;
            y += line_height;
        }
        paint_bitmap(surface, rectangle, &slot->bitmap, x + slot->bitmap_left, y - slot->bitmap_top, color);
        x += advance;
    }
    return RUNTIME_STATUS_OK;
}
#else
void overlay_font_select_language(OverlayFont *font, const char *language)
{
    (void)font;
    (void)language;
}

RuntimeStatus overlay_font_load(const char *path, OverlayFont **out_font)
{
    if (!out_font || (path && !*path))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_font = NULL;
    return RUNTIME_STATUS_NOT_SUPPORTED;
}

void overlay_font_destroy(OverlayFont *font)
{
    (void)font;
}
#endif

RuntimeStatus overlay_font_draw(OverlayFont *font, OverlaySurface *surface, OverlayRect rectangle,
                                 const char *text, int32_t pixel_height, OverlayColor color)
{
    if (pixel_height < MINIMUM_FONT_HEIGHT || pixel_height > MAXIMUM_FONT_HEIGHT ||
        !overlay_surface_valid(surface) || !text || rectangle.width < 0 || rectangle.height < 0)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
#ifdef CARAFE_OVERLAY_HAS_FREETYPE
    if (font)
        return draw_face(font, surface, rectangle, text, pixel_height, color);
#else
    if (font)
        return RUNTIME_STATUS_NOT_SUPPORTED;
#endif
    int32_t scale = pixel_height / OVERLAY_GLYPH_HEIGHT;
    return overlay_surface_draw_text(surface, rectangle, text, scale > 0 ? scale : 1, color);
}
