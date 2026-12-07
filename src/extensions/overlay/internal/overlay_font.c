#include "overlay_surface.h"

#include <stdlib.h>
#include <string.h>

enum { MINIMUM_FONT_HEIGHT = 1, MAXIMUM_FONT_HEIGHT = 256 };

#ifdef CARAFE_OVERLAY_HAS_FREETYPE
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_SIZES_H

#ifdef CARAFE_OVERLAY_HAS_HARFBUZZ
#include <hb-ft.h>
#endif

#ifdef __SWITCH__
#include <switch/services/pl.h>
#endif

enum {
    FONT_METRIC_UNIT = 64,
    COLOR_OPAQUE = 255,
    PIXEL_BYTES = 4,
    UTF8_PAYLOAD_MASK = 0x3f,
    UTF8_CONTINUATION = 0x80,
    UTF8_REPLACEMENT = 0xfffd,
    SIZED_FONT_CAPACITY = 32,
    GLYPH_CACHE_SETS = 128,
    GLYPH_CACHE_WAYS = 8,
    GLYPH_CACHE_SET_BYTES = 8192
};

typedef struct RasterGlyph {
    FT_Glyph_Metrics metrics;
    FT_Pos left_delta;
    FT_Pos right_delta;
    FT_Bitmap bitmap;
    int left;
    int top;
} RasterGlyph;

typedef struct CachedGlyph {
    RasterGlyph raster;
    FT_Face face;
    FT_UInt index;
    FT_UShort size;
    uint64_t last_used;
} CachedGlyph;

typedef struct GlyphCacheSet {
    CachedGlyph entries[GLYPH_CACHE_WAYS];
    size_t bytes;
} GlyphCacheSet;

typedef struct SizedFont {
    FT_Face face;
    FT_Size instance;
    int height;
    uint64_t last_used;
#ifdef CARAFE_OVERLAY_HAS_HARFBUZZ
    hb_font_t *shaper;
#endif
} SizedFont;

struct OverlayFont {
    FT_Library library;
    FT_Face face;
    FT_Face weights[OVERLAY_FONT_WEIGHT_COUNT];
    uint8_t *loading_mask;
    size_t mask_capacity;
    GlyphCacheSet *glyph_cache;
    uint64_t glyph_clock;
    SizedFont sizes[SIZED_FONT_CAPACITY];
    uint64_t size_clock;
#ifdef CARAFE_OVERLAY_HAS_HARFBUZZ
    hb_buffer_t *loading_buffer;
#endif
#ifdef __SWITCH__
    FT_Face fallback[PlSharedFontType_Total];
    unsigned attempted_faces;
    bool service_attempted;
    bool service_ready;
    bool prefer_shared_loading;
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
           (codepoint >= 0xf900 && codepoint <= 0xfaff) || (codepoint >= 0xfe30 && codepoint <= 0xfe4f) ||
           (codepoint >= 0xff00 && codepoint <= 0xffef) ||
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
        static const PlSharedFontType fallbacks[] = {
            PlSharedFontType_ChineseSimplified, PlSharedFontType_ExtChineseSimplified,
            PlSharedFontType_ChineseTraditional, PlSharedFontType_KO, PlSharedFontType_Standard
        };
        for (size_t index = 0; index < sizeof(fallbacks) / sizeof(fallbacks[0]); ++index) {
            FT_Face face = shared_glyph(font, fallbacks[index], codepoint);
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

static void load_mplus_weights(OverlayFont *font, const char *path)
{
    static const char regular[] = "MPLUS1p-Regular.ttf";
    static const char *const files[OVERLAY_FONT_WEIGHT_COUNT] = {
        [OVERLAY_FONT_BOLD] = "MPLUS1p-Bold.ttf",
        [OVERLAY_FONT_HEAVY] = "MPLUS1p-ExtraBold.ttf",
    };
    size_t length = strlen(path);
    if (length < sizeof(regular) - 1 || !font->face)
        return;
    size_t prefix = length - (sizeof(regular) - 1);
    if (strcmp(path + prefix, regular) != 0 || prefix > OVERLAY_PATH_CAPACITY)
        return;
    char sibling[OVERLAY_PATH_CAPACITY + sizeof("MPLUS1p-ExtraBold.ttf")];
    memcpy(sibling, path, prefix);
    for (size_t weight = OVERLAY_FONT_BOLD; weight < OVERLAY_FONT_WEIGHT_COUNT; ++weight) {
        strcpy(sibling + prefix, files[weight]);
        FT_Face face;
        if (FT_New_Face(font->library, sibling, 0, &face))
            continue;
        if (FT_Select_Charmap(face, FT_ENCODING_UNICODE)) {
            FT_Done_Face(face);
            continue;
        }
        font->weights[weight] = face;
    }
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
    font->prefer_shared_loading = !path;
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
    load_mplus_weights(font, path ? path : OVERLAY_PACKAGED_FONT);
    *out_font = font;
    return RUNTIME_STATUS_OK;
}

static void release_size(SizedFont *entry)
{
#ifdef CARAFE_OVERLAY_HAS_HARFBUZZ
    hb_font_destroy(entry->shaper);
#endif
    if (entry->instance)
        FT_Done_Size(entry->instance);
    *entry = (SizedFont){0};
}

void overlay_font_destroy(OverlayFont *font)
{
    if (!font)
        return;
#ifdef CARAFE_OVERLAY_HAS_HARFBUZZ
    hb_buffer_destroy(font->loading_buffer);
#endif
    for (size_t index = 0; index < SIZED_FONT_CAPACITY; ++index)
        release_size(&font->sizes[index]);
    for (size_t weight = OVERLAY_FONT_BOLD; weight < OVERLAY_FONT_WEIGHT_COUNT; ++weight)
        if (font->weights[weight])
            FT_Done_Face(font->weights[weight]);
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
    if (font->glyph_cache) {
        for (size_t set = 0; set < GLYPH_CACHE_SETS; ++set)
            for (size_t way = 0; way < GLYPH_CACHE_WAYS; ++way)
                free(font->glyph_cache[set].entries[way].raster.bitmap.buffer);
        free(font->glyph_cache);
    }
    free(font->loading_mask);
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

static SizedFont *select_size(OverlayFont *font, FT_Face face, int height)
{
    if (!face)
        return NULL;
    SizedFont *oldest = &font->sizes[0];
    for (size_t index = 0; index < SIZED_FONT_CAPACITY; ++index) {
        SizedFont *entry = &font->sizes[index];
        if (entry->face == face && entry->height == height) {
            if (face->size != entry->instance && FT_Activate_Size(entry->instance))
                return NULL;
            entry->last_used = ++font->size_clock;
            return entry;
        }
        if (entry->last_used < oldest->last_used)
            oldest = entry;
    }
    release_size(oldest);
    FT_Size instance;
    if (FT_New_Size(face, &instance))
        return NULL;
    if (FT_Activate_Size(instance) || FT_Set_Char_Size(face, 0, height * FONT_METRIC_UNIT, 0, 0)) {
        FT_Done_Size(instance);
        return NULL;
    }
    *oldest = (SizedFont){.face = face, .instance = instance, .height = height, .last_used = ++font->size_clock};
    return oldest;
}

static RuntimeStatus draw_face(OverlayFont *font, OverlaySurface *surface, OverlayRect rectangle,
                               const char *text, int32_t pixel_height, OverlayColor color)
{
    FT_Face primary = font->face;
#ifdef __SWITCH__
    if (!primary)
        primary = shared_face(font, PlSharedFontType_Standard);
#endif
    if (!select_size(font, primary, pixel_height))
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
        if (face != primary && !select_size(font, face, pixel_height))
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

typedef struct LoadingTextRun {
    FT_Face face;
    const char *start;
    const char *end;
    int ascent;
    int left;
    int top;
    OverlayTextSize size;
} LoadingTextRun;

typedef struct LoadingGlyphIterator {
    FT_Face face;
    FT_UInt previous;
    FT_Pos previous_delta;
    bool started;
    const char *at;
    const char *end;
    FT_Pos pen;
    FT_Pos baseline;
#ifdef CARAFE_OVERLAY_HAS_HARFBUZZ
    const hb_glyph_info_t *glyphs;
    const hb_glyph_position_t *positions;
    unsigned glyph_count;
    unsigned glyph_index;
#endif
} LoadingGlyphIterator;

static int floor_metric(FT_Pos position)
{
    return (int)(position >= 0 ? position / FONT_METRIC_UNIT : (position + 1) / FONT_METRIC_UNIT - 1);
}

static int ceil_metric(FT_Pos position)
{
    return -floor_metric(-position);
}

static int face_ascent(FT_Face face)
{
    FT_Size_Metrics metrics = face->size->metrics;
    return ceil_metric(FT_IS_SCALABLE(face) ? FT_MulFix(face->ascender, metrics.y_scale) : metrics.ascender);
}

static int face_height(FT_Face face)
{
    FT_Size_Metrics metrics = face->size->metrics;
    return ceil_metric(FT_IS_SCALABLE(face) ? FT_MulFix(face->ascender - face->descender, metrics.y_scale) :
                       metrics.height);
}

static FT_Face loading_primary(OverlayFont *font)
{
#ifdef __SWITCH__
    if (font->prefer_shared_loading) {
        FT_Face standard = shared_face(font, PlSharedFontType_Standard);
        if (standard)
            return standard;
    }
#endif
    return font->face;
}

static bool loading_uses_runs(const char *text, bool allow_shared)
{
    if (allow_shared) {
        for (const uint8_t *at = (const uint8_t *)text; *at; ++at) {
            if (*at >= 0xe0)
                return true;
        }
    }
    return false;
}

static LoadingTextRun next_text_run(OverlayFont *font, FT_Face primary, const char *start, bool split_faces)
{
    LoadingTextRun run = {.face = primary, .start = start, .end = start};
    if (!split_faces) {
        run.end += strlen(start);
        return run;
    }
    run.face = glyph_face(font, primary, next_codepoint(&run.end));
    while (*run.end) {
        const char *next = run.end;
        if (glyph_face(font, primary, next_codepoint(&next)) != run.face)
            break;
        run.end = next;
    }
    return run;
}

#ifdef CARAFE_OVERLAY_HAS_HARFBUZZ
static void shape_loading_run(OverlayFont *font, SizedFont *size, const LoadingTextRun *run,
                              LoadingGlyphIterator *iterator)
{
    if (!size->shaper) {
        size->shaper = hb_ft_font_create(size->face, NULL);
        hb_ft_font_set_load_flags(size->shaper, FT_LOAD_DEFAULT);
    }
    if (size->shaper == hb_font_get_empty())
        return;
    if (!font->loading_buffer)
        font->loading_buffer = hb_buffer_create();
    hb_buffer_t *buffer = font->loading_buffer;
    hb_buffer_reset(buffer);
    hb_buffer_set_direction(buffer, HB_DIRECTION_LTR);
    hb_buffer_set_script(buffer, HB_SCRIPT_UNKNOWN);
    int length = (int)(run->end - run->start);
    hb_buffer_add_utf8(buffer, run->start, length, 0, length);
    hb_shape(size->shaper, buffer, NULL, 0);
    if (!hb_buffer_allocation_successful(buffer))
        return;
    iterator->glyphs = hb_buffer_get_glyph_infos(buffer, &iterator->glyph_count);
    iterator->positions = hb_buffer_get_glyph_positions(buffer, NULL);
    if (iterator->glyph_count && !iterator->positions)
        iterator->glyphs = NULL;
}
#endif

static bool has_loading_glyph(const LoadingGlyphIterator *iterator)
{
#ifdef CARAFE_OVERLAY_HAS_HARFBUZZ
    if (iterator->glyphs)
        return iterator->glyph_index < iterator->glyph_count;
#endif
    return iterator->at < iterator->end;
}

static GlyphCacheSet *glyph_cache_set(OverlayFont *font, FT_Face face, FT_UShort size, FT_UInt index)
{
    if (!font->glyph_cache) {
        font->glyph_cache = calloc(GLYPH_CACHE_SETS, sizeof(*font->glyph_cache));
        if (!font->glyph_cache)
            return NULL;
    }
    const uintptr_t key = (uintptr_t)face / sizeof(void *) ^ size;
    const uint32_t hash = (uint32_t)key * UINT32_C(0x9e3779b9) + index * UINT32_C(0x85ebca6b);
    return &font->glyph_cache[(hash ^ (hash >> 16)) % GLYPH_CACHE_SETS];
}

static void evict_glyph(GlyphCacheSet *set, CachedGlyph *entry)
{
    set->bytes -= (size_t)entry->raster.bitmap.width * entry->raster.bitmap.rows;
    free(entry->raster.bitmap.buffer);
    *entry = (CachedGlyph){0};
}

static CachedGlyph *cache_slot(GlyphCacheSet *set, size_t bytes)
{
    for (;;) {
        CachedGlyph *empty = NULL;
        CachedGlyph *oldest = NULL;
        for (size_t way = 0; way < GLYPH_CACHE_WAYS; ++way) {
            CachedGlyph *entry = &set->entries[way];
            if (!entry->face)
                empty = entry;
            else if (!oldest || entry->last_used < oldest->last_used)
                oldest = entry;
        }
        if (empty && set->bytes <= GLYPH_CACHE_SET_BYTES - bytes)
            return empty;
        evict_glyph(set, oldest);
    }
}

static void cache_glyph(GlyphCacheSet *set, CachedGlyph key)
{
    const FT_Bitmap *bitmap = &key.raster.bitmap;
    if (bitmap->pixel_mode != FT_PIXEL_MODE_GRAY || bitmap->num_grays < 2 ||
        (bitmap->width && bitmap->rows > GLYPH_CACHE_SET_BYTES / bitmap->width))
        return;
    size_t bytes = (size_t)bitmap->width * bitmap->rows;
    CachedGlyph *entry = cache_slot(set, bytes);
    uint8_t *coverage = bytes ? malloc(bytes) : NULL;
    if (bytes && !coverage)
        return;
    if (bytes) {
        for (unsigned row = 0; row < bitmap->rows; ++row)
            memcpy(coverage + (size_t)row * bitmap->width,
                   bitmap->buffer + (ptrdiff_t)row * bitmap->pitch, bitmap->width);
    }
    key.raster.bitmap.buffer = coverage;
    key.raster.bitmap.pitch = (int)bitmap->width;
    *entry = key;
    set->bytes += bytes;
}

static bool raster_glyph(OverlayFont *font, FT_Face face, FT_UInt index, RasterGlyph *out)
{
    FT_UShort size = face->size->metrics.y_ppem;
    GlyphCacheSet *set = glyph_cache_set(font, face, size, index);
    uint64_t now = ++font->glyph_clock;
    if (set) {
        for (size_t way = 0; way < GLYPH_CACHE_WAYS; ++way) {
            CachedGlyph *entry = &set->entries[way];
            if (entry->face == face && entry->size == size && entry->index == index) {
                entry->last_used = now;
                *out = entry->raster;
                return true;
            }
        }
    }
    if (FT_Load_Glyph(face, index, FT_LOAD_DEFAULT))
        return false;
    FT_GlyphSlot slot = face->glyph;
    FT_Glyph_Metrics metrics = slot->metrics;
    if (FT_Render_Glyph(slot, FT_RENDER_MODE_NORMAL))
        return false;
    *out = (RasterGlyph){metrics, slot->lsb_delta, slot->rsb_delta, slot->bitmap, slot->bitmap_left, slot->bitmap_top};
    if (set)
        cache_glyph(set, (CachedGlyph){*out, face, index, size, now});
    return true;
}

static bool next_loading_glyph(OverlayFont *font, LoadingGlyphIterator *iterator, int *x, int *y, RasterGlyph *glyph)
{
    FT_Face face = iterator->face;
#ifdef CARAFE_OVERLAY_HAS_HARFBUZZ
    if (iterator->glyphs) {
        unsigned index = iterator->glyph_index++;
        const hb_glyph_position_t *position = &iterator->positions[index];
        *x = floor_metric(iterator->pen + position->x_offset);
        *y = floor_metric(iterator->baseline - position->y_offset);
        iterator->pen += position->x_advance;
        iterator->baseline += position->y_advance;
        return raster_glyph(font, face, iterator->glyphs[index].codepoint, glyph);
    }
#endif
    FT_UInt index = FT_Get_Char_Index(face, next_codepoint(&iterator->at));
    if (!raster_glyph(font, face, index, glyph))
        return false;
    if (FT_HAS_KERNING(face) && index && iterator->previous) {
        FT_Vector kerning;
        if (FT_Get_Kerning(face, iterator->previous, index, FT_KERNING_UNFITTED, &kerning) == 0)
            iterator->pen += kerning.x;
    }
    if (iterator->started) {
        FT_Pos delta = iterator->previous_delta - glyph->left_delta;
        if (delta > FONT_METRIC_UNIT / 2)
            iterator->pen -= FONT_METRIC_UNIT;
        if (delta <= -FONT_METRIC_UNIT / 2)
            iterator->pen += FONT_METRIC_UNIT;
    }
    iterator->previous = index;
    iterator->previous_delta = glyph->right_delta;
    iterator->started = true;
    *x = floor_metric(iterator->pen + FONT_METRIC_UNIT / 2);
    *y = 0;
    iterator->pen = (FT_Pos)*x * FONT_METRIC_UNIT + glyph->metrics.horiAdvance;
    return true;
}

static void measure_run(OverlayFont *font, LoadingTextRun *run, LoadingGlyphIterator iterator)
{
    run->ascent = face_ascent(run->face);
    int right = 0;
    int bottom = face_height(run->face);
    while (has_loading_glyph(&iterator)) {
        int x;
        int y;
        RasterGlyph glyph;
        if (!next_loading_glyph(font, &iterator, &x, &y, &glyph))
            continue;
        FT_Glyph_Metrics metrics = glyph.metrics;
        int glyph_right = x + ceil_metric(metrics.horiBearingX + metrics.width);
        x += floor_metric(metrics.horiBearingX);
        y += run->ascent - floor_metric(metrics.horiBearingY);
        int glyph_bottom = y + ceil_metric(metrics.height);
        if (x < run->left)
            run->left = x;
        if (y < run->top)
            run->top = y;
        if (glyph_right > right)
            right = glyph_right;
        if (glyph_bottom > bottom)
            bottom = glyph_bottom;
    }
    int end = floor_metric(iterator.pen);
    if (end > right)
        right = end;
    run->size = (OverlayTextSize){right - run->left, bottom - run->top};
}

static void store_glyph(uint8_t *mask, OverlayRect region, const FT_Bitmap *bitmap, int x, int y)
{
    if (bitmap->pixel_mode != FT_PIXEL_MODE_GRAY || bitmap->num_grays < 2 || !bitmap->width || !bitmap->rows)
        return;
    for (unsigned row = 0; row < bitmap->rows; ++row) {
        int64_t target_y = (int64_t)y + row - region.y;
        if (target_y < 0 || target_y >= region.height)
            continue;
        const uint8_t *source = bitmap->buffer + (ptrdiff_t)row * bitmap->pitch;
        for (unsigned column = 0; column < bitmap->width; ++column) {
            int64_t target_x = (int64_t)x + column - region.x;
            if (target_x >= 0 && target_x < region.width) {
                uint8_t alpha = (uint8_t)(source[column] * COLOR_OPAQUE / (bitmap->num_grays - 1));
                mask[(size_t)target_y * region.width + (size_t)target_x] |= alpha;
            }
        }
    }
}

static void paint_run(OverlayFont *font, OverlaySurface *surface, OverlayRect region, const LoadingTextRun *run,
                      LoadingGlyphIterator iterator, int left, int top, OverlayColor color)
{
    if (region.width <= 0 || region.height <= 0)
        return;
    size_t bytes = (size_t)region.width * region.height;
    if (bytes > font->mask_capacity) {
        uint8_t *mask = realloc(font->loading_mask, bytes);
        if (!mask)
            return;
        font->loading_mask = mask;
        font->mask_capacity = bytes;
    }
    memset(font->loading_mask, 0, bytes);
    while (has_loading_glyph(&iterator)) {
        int x;
        int y;
        RasterGlyph raster;
        if (next_loading_glyph(font, &iterator, &x, &y, &raster))
            store_glyph(font->loading_mask, region, &raster.bitmap, left - run->left + x + raster.left,
                        top - run->top + y + run->ascent - raster.top);
    }
    for (int y = 0; y < region.height; ++y) {
        uint8_t *target = surface->pixels + (size_t)(region.y + y) * surface->stride + (size_t)region.x * PIXEL_BYTES;
        const uint8_t *alpha = font->loading_mask + (size_t)y * region.width;
        for (int x = 0; x < region.width; ++x) {
            if (alpha[x]) {
                OverlayColor pixel_color = color;
                pixel_color.alpha = (uint8_t)(color.alpha * alpha[x] / COLOR_OPAQUE);
                overlay_blend_pixel(target + (size_t)x * PIXEL_BYTES, pixel_color);
            }
        }
    }
}

static OverlayRect run_region(const OverlaySurface *surface, const LoadingTextRun *run,
                              int left, int top, int line_top, int line_height)
{
    int x = left < 0 ? 0 : left;
    int y = top < line_top ? line_top : top;
    if (y < 0)
        y = 0;
    int64_t right = (int64_t)left + run->size.width;
    int64_t bottom = (int64_t)top + run->size.height;
    if (right > surface->width)
        right = surface->width;
    if (bottom > (int64_t)line_top + line_height)
        bottom = (int64_t)line_top + line_height;
    if (bottom > surface->height)
        bottom = surface->height;
    return (OverlayRect){x, y, (int)(right - x), (int)(bottom - y)};
}

static OverlayTextSize layout_text(OverlayFont *font, FT_Face primary, OverlaySurface *surface, int x, int y,
                                   const char *text, int size, bool use_shared_runs, OverlayColor color)
{
    if (!select_size(font, primary, size))
        return (OverlayTextSize){0};
    bool split_faces = loading_uses_runs(text, use_shared_runs);
    int ascent = face_ascent(primary);
    OverlayTextSize measured = {0, face_height(primary)};
    for (const char *at = text; *at;) {
        LoadingTextRun run = next_text_run(font, primary, at, split_faces);
        at = run.end;
        SizedFont *entry = select_size(font, run.face, size);
        if (!entry)
            continue;
        LoadingGlyphIterator iterator = {.face = run.face, .at = run.start, .end = run.end};
#ifdef CARAFE_OVERLAY_HAS_HARFBUZZ
        shape_loading_run(font, entry, &run, &iterator);
#endif
        measure_run(font, &run, iterator);
        if (!split_faces)
            measured.height = run.size.height;
        if (surface) {
            int run_top = y + ascent - run.ascent;
            int run_left = x + measured.width;
            OverlayRect region = run_region(surface, &run, run_left, run_top, y, measured.height);
            paint_run(font, surface, region, &run, iterator, run_left, run_top, color);
        }
        measured.width += run.size.width;
    }
    return measured;
}
static FT_Face weighted_face(OverlayFont *font, OverlayFontWeight weight)
{
    if (weight != OVERLAY_FONT_REGULAR && (unsigned)weight < OVERLAY_FONT_WEIGHT_COUNT && font->weights[weight])
        return font->weights[weight];
    if (font->face)
        return font->face;
    return loading_primary(font);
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

static OverlayTextSize bitmap_text_size(const char *text, int scale)
{
    int glyphs = 0;
    for (const uint8_t *at = (const uint8_t *)text; *at; ++at) {
        if ((*at & 0xc0) != 0x80)
            ++glyphs;
    }
    return (OverlayTextSize){glyphs * scale * (OVERLAY_GLYPH_WIDTH + OVERLAY_GLYPH_SPACING),
                             scale * (OVERLAY_GLYPH_HEIGHT + OVERLAY_GLYPH_SPACING)};
}

OverlayTextSize overlay_loading_measure_text(OverlayFont *font, const char *text, int size, bool use_shared_runs)
{
    if (size < MINIMUM_FONT_HEIGHT)
        return (OverlayTextSize){0};
    if (size > MAXIMUM_FONT_HEIGHT)
        size = MAXIMUM_FONT_HEIGHT;
#ifdef CARAFE_OVERLAY_HAS_FREETYPE
    if (font)
        return layout_text(font, loading_primary(font), NULL, 0, 0, text, size, use_shared_runs, (OverlayColor){0});
#else
    (void)font;
    (void)use_shared_runs;
#endif
    int scale = size / (OVERLAY_GLYPH_HEIGHT + OVERLAY_GLYPH_SPACING);
    return bitmap_text_size(text, scale > 0 ? scale : 1);
}

int overlay_loading_draw_text(OverlayFont *font, OverlaySurface *surface, int x, int y,
                              const char *text, int size, OverlayColor color)
{
#ifdef CARAFE_OVERLAY_HAS_FREETYPE
    if (font)
        return layout_text(font, loading_primary(font), surface, x, y, text, size, true, color).height;
#endif
    int scale = size / (OVERLAY_GLYPH_HEIGHT + OVERLAY_GLYPH_SPACING);
    if (scale < 1)
        scale = 1;
    OverlayTextSize measured = bitmap_text_size(text, scale);
    overlay_draw_text(surface, (OverlayRect){x, y, measured.width, measured.height}, text, scale, color);
    (void)font;
    return measured.height;
}

int overlay_font_line_height(OverlayFont *font, int size, OverlayFontWeight weight)
{
#ifdef CARAFE_OVERLAY_HAS_FREETYPE
    if (font) {
        FT_Face face = weighted_face(font, weight);
        return select_size(font, face, size) ? face_height(face) : 0;
    }
#else
    (void)font;
    (void)weight;
#endif
    int unit = OVERLAY_GLYPH_HEIGHT + OVERLAY_GLYPH_SPACING;
    return (size < unit ? 1 : size / unit) * unit;
}

OverlayTextSize overlay_font_measure_weight(OverlayFont *font, const char *text, int size, OverlayFontWeight weight)
{
#ifdef CARAFE_OVERLAY_HAS_FREETYPE
    if (font)
        return layout_text(font, weighted_face(font, weight), NULL, 0, 0, text, size, true, (OverlayColor){0});
#else
    (void)weight;
#endif
    return overlay_loading_measure_text(font, text, size, true);
}

void overlay_font_draw_weight(OverlayFont *font, OverlaySurface *surface, int x, int y, const char *text, int size,
                              OverlayFontWeight weight, OverlayColor color)
{
#ifdef CARAFE_OVERLAY_HAS_FREETYPE
    if (font) {
        layout_text(font, weighted_face(font, weight), surface, x, y, text, size, true, color);
        return;
    }
#else
    (void)weight;
#endif
    overlay_loading_draw_text(font, surface, x, y, text, size, color);
}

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
