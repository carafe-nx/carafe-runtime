#ifdef NDEBUG
#undef NDEBUG
#endif

#include "overlay_ui.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static float coverage(int x, int y, OverlayRect box, int radius)
{
    if (x < box.x || y < box.y || x >= box.x + box.width || y >= box.y + box.height)
        return 0;
    if (!radius)
        return 1;
    float dx = fmaxf(fmaxf(box.x + radius - x - 0.5f, x + 0.5f - (box.x + box.width - radius)), 0);
    float dy = fmaxf(fmaxf(box.y + radius - y - 0.5f, y + 0.5f - (box.y + box.height - radius)), 0);
    return fminf(1, fmaxf(0, radius + 0.5f - sqrtf(dx * dx + dy * dy)));
}

static OverlayRect inset(OverlayRect box, int amount)
{
    return (OverlayRect){box.x + amount, box.y + amount, box.width - 2 * amount, box.height - 2 * amount};
}

static void test_shapes(void)
{
    enum { WIDTH = 77, HEIGHT = 45, STRIDE = WIDTH * 4 + 3, RADIUS = 9, THICKNESS = 3 };
    uint8_t pixels[HEIGHT * STRIDE];
    uint8_t expected[sizeof(pixels)];
    OverlaySurface surface = {pixels, WIDTH, HEIGHT, STRIDE, sizeof(pixels)};
    OverlayCanvas canvas = {&surface, NULL, 1, 0, 0};
    OverlayRect box = {-2, 8, 63, 26};
    for (unsigned shape = 0; shape < 3; ++shape) {
        memset(pixels, 103, sizeof(pixels));
        memcpy(expected, pixels, sizeof(pixels));
        OverlayColor color = overlay_ui_color(OVERLAY_UI_PANEL, 173);
        if (shape == 0)
            overlay_ui_round(&canvas, box.x, box.y, box.width, box.height, RADIUS, OVERLAY_UI_PANEL, color.alpha);
        else if (shape == 1)
            overlay_ui_stroke(&canvas, box.x, box.y, box.width, box.height, RADIUS, THICKNESS,
                              OVERLAY_UI_PANEL, color.alpha);
        else
            overlay_ui_focus(&canvas, box.x, box.y, box.width, box.height, RADIUS);
        for (int y = 0; y < HEIGHT; ++y) {
            for (int x = 0; x < WIDTH; ++x) {
                uint8_t *pixel = expected + (size_t)y * STRIDE + x * 4;
                float outer = coverage(x, y, box, RADIUS);
                if (shape == 2) {
                    overlay_blend_pixel(pixel, overlay_ui_color(OVERLAY_UI_FOCUS,
                                        (unsigned)(255 * coverage(x, y, inset(box, -7), RADIUS + 7))));
                    overlay_blend_pixel(pixel, overlay_ui_color(OVERLAY_UI_GAP,
                                        (unsigned)(255 * coverage(x, y, inset(box, -4), RADIUS + 4))));
                    overlay_blend_pixel(pixel, overlay_ui_color(OVERLAY_UI_INK, (unsigned)(255 * outer)));
                } else {
                    if (shape == 1)
                        outer -= coverage(x, y, inset(box, THICKNESS), RADIUS - THICKNESS);
                    overlay_blend_pixel(pixel, overlay_ui_color(OVERLAY_UI_PANEL, (unsigned)(173 * outer)));
                }
            }
        }
        assert(memcmp(expected, pixels, sizeof(pixels)) == 0);
    }
}

#ifdef CARAFE_TEST_MEASURE_WRAP
static size_t blended_pixels;

void __real_overlay_blend_pixel(uint8_t *pixel, OverlayColor color);
void __wrap_overlay_blend_pixel(uint8_t *pixel, OverlayColor color)
{
    ++blended_pixels;
    __real_overlay_blend_pixel(pixel, color);
}
#endif

static void test_background_rows(void)
{
    enum { STRIDE = OVERLAY_UI_WIDTH * 4 + 3 };
    size_t bytes = (size_t)STRIDE * OVERLAY_UI_HEIGHT;
    uint8_t *pixels = calloc(1, bytes);
    assert(pixels);
    OverlaySurface surface = {pixels, OVERLAY_UI_WIDTH, OVERLAY_UI_HEIGHT, STRIDE, bytes};
    OverlayCanvas canvas = overlay_ui_canvas(&surface, NULL);
    const unsigned opacity[] = {255, 214, 214, 255};
    for (size_t pass = 0; pass < sizeof(opacity) / sizeof(*opacity); ++pass) {
        memset(pixels, 0, bytes);
#ifdef CARAFE_TEST_MEASURE_WRAP
        blended_pixels = 0;
#endif
        overlay_ui_background(&canvas, opacity[pass]);
#ifdef CARAFE_TEST_MEASURE_WRAP
        assert(blended_pixels == 0);
#endif
        for (int row = 0; row < surface.height; ++row) {
            uint8_t *line = pixels + (size_t)row * STRIDE;
            assert(line[3] == opacity[pass] && line[STRIDE - 4] == opacity[pass]);
            assert(line[STRIDE - 3] == 0 && line[STRIDE - 2] == 0 && line[STRIDE - 1] == 0);
        }
        OverlayColor edge = overlay_ui_color(OVERLAY_UI_EDGE, opacity[pass]);
        assert(memcmp(pixels + (surface.height - 1) * STRIDE, &edge, sizeof(edge)) == 0);
    }
    free(pixels);
}

#ifdef CARAFE_TEST_GLYPH_CACHE
#include <ft2build.h>
#include FT_FREETYPE_H

static unsigned glyph_loads;
static unsigned size_changes;

FT_Error __real_FT_Load_Glyph(FT_Face face, FT_UInt glyph, FT_Int32 flags);
FT_Error __wrap_FT_Load_Glyph(FT_Face face, FT_UInt glyph, FT_Int32 flags)
{
    ++glyph_loads;
    return __real_FT_Load_Glyph(face, glyph, flags);
}

FT_Error __real_FT_Set_Char_Size(FT_Face face, FT_F26Dot6 width, FT_F26Dot6 height, FT_UInt dpi_x, FT_UInt dpi_y);
FT_Error __wrap_FT_Set_Char_Size(FT_Face face, FT_F26Dot6 width, FT_F26Dot6 height, FT_UInt dpi_x, FT_UInt dpi_y)
{
    ++size_changes;
    return __real_FT_Set_Char_Size(face, width, height, dpi_x, dpi_y);
}

static void test_font_reuse(void)
{
    const char *path = getenv("CARAFE_TEST_FONT");
    if (!path)
        return;
    OverlayFont *font;
    assert(overlay_font_load(path, &font) == RUNTIME_STATUS_OK);
    uint8_t pixels[48 * 224 * 4] = {0};
    OverlaySurface surface = {pixels, 224, 48, 224 * 4, sizeof(pixels)};
    unsigned cold_loads = glyph_loads;
    unsigned cold_sizes = size_changes;
    for (unsigned pass = 0; pass < 3; ++pass) {
        for (int size = 14; size <= 24; size += 10) {
            for (int weight = OVERLAY_FONT_REGULAR; weight < OVERLAY_FONT_WEIGHT_COUNT; ++weight) {
                const char *label = "AV fi";
                OverlayTextSize measured = overlay_font_measure_weight(font, label, size, weight);
                assert(measured.width > 0);
                unsigned measured_loads = glyph_loads;
                overlay_font_draw_weight(font, &surface, 0, 0, label, size, weight, overlay_ui_color(0xffffff, 255));
                assert(glyph_loads == measured_loads);
            }
        }
        if (!pass) {
            assert(glyph_loads > cold_loads && size_changes >= cold_sizes + 2);
            cold_loads = glyph_loads;
            cold_sizes = size_changes;
        }
        assert(glyph_loads == cold_loads && size_changes == cold_sizes);
    }
    overlay_font_destroy(font);
}
#endif

#ifdef CARAFE_TEST_MENU_TIMING
static clock_t warm_frame_time;
static unsigned rendered_frames;

RuntimeStatus __real_overlay_settings_menu_render(const OverlaySettingsMenu *menu, OverlayFont *font, OverlaySurface *surface);
RuntimeStatus __wrap_overlay_settings_menu_render(const OverlaySettingsMenu *menu, OverlayFont *font, OverlaySurface *surface)
{
    clock_t start = clock();
    RuntimeStatus result = __real_overlay_settings_menu_render(menu, font, surface);
    clock_t elapsed = clock() - start;
    if (result == RUNTIME_STATUS_OK && surface->width == OVERLAY_UI_WIDTH && surface->height == OVERLAY_UI_HEIGHT) {
        if (rendered_frames)
            warm_frame_time += elapsed;
        ++rendered_frames;
    }
    return result;
}
#endif

void test_overlay_rendering(void)
{
    test_shapes();
    test_background_rows();
#ifdef CARAFE_TEST_GLYPH_CACHE
    test_font_reuse();
#endif
#ifdef CARAFE_TEST_MENU_TIMING
    assert(rendered_frames > 1);
    double milliseconds = 1000.0 * warm_frame_time / CLOCKS_PER_SEC / (rendered_frames - 1);
    printf("Mean settings menu frame (%u warm renders): %.2f ms CPU\n", rendered_frames - 1, milliseconds);
    enum { MENU_FRAME_BUDGET_MS = 100 };
    assert(milliseconds < MENU_FRAME_BUDGET_MS);
#endif
}
