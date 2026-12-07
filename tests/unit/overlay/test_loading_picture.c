#ifdef NDEBUG
#undef NDEBUG
#endif

#include "overlay_loading.h"
#include "overlay_surface.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef CARAFE_TEST_OVERLAY_PNG
#include <png.h>
#endif

enum { PREVIEW_WIDTH = 1280, PREVIEW_HEIGHT = 720, PIXEL_BYTES = 4, PREVIEW_PADDING = 4 };

static OverlaySurface allocate_surface(void)
{
    size_t stride = PREVIEW_WIDTH * PIXEL_BYTES + PREVIEW_PADDING;
    size_t bytes = stride * PREVIEW_HEIGHT;
    uint8_t *pixels = malloc(bytes);
    assert(pixels);
    memset(pixels, 0x7d, bytes);
    return (OverlaySurface){pixels, PREVIEW_WIDTH, PREVIEW_HEIGHT, stride, bytes};
}

static uint32_t pixel_at(const OverlaySurface *surface, int x, int y)
{
    const uint8_t *pixel = surface->pixels + (size_t)y * surface->stride + (size_t)x * PIXEL_BYTES;
    return (uint32_t)pixel[3] << 24 | (uint32_t)pixel[0] << 16 | (uint32_t)pixel[1] << 8 | pixel[2];
}

static size_t count_color(const OverlaySurface *surface, OverlayRect area, uint32_t color)
{
    size_t count = 0;
    for (int y = area.y; y < area.y + area.height; ++y) {
        for (int x = area.x; x < area.x + area.width; ++x)
            count += pixel_at(surface, x, y) == color;
    }
    return count;
}

static uint64_t region_hash(const OverlaySurface *surface, OverlayRect area)
{
    uint64_t hash = UINT64_C(14695981039346656037);
    for (int y = area.y; y < area.y + area.height; ++y) {
        for (int x = area.x; x < area.x + area.width; ++x)
            hash = (hash ^ pixel_at(surface, x, y)) * UINT64_C(1099511628211);
    }
    return hash;
}

static void check_base_layout(OverlaySurface *surface)
{
    uint8_t cover_pixel[] = {20, 190, 60, 255};
    OverlaySurface cover = {cover_pixel, 1, 1, sizeof(cover_pixel), sizeof(cover_pixel)};
    OverlayLoadingPicture picture = {
        .step = OVERLAY_LOADING_GAME, .title = "Game", .language = "en", .cover = &cover,
        .elapsed_ms = 60200, .idle_ms = 59999, .bytes_read = 25 * 1024 * 1024
    };
    assert(overlay_paint_loading(surface, &picture) == RUNTIME_STATUS_OK);
    assert(pixel_at(surface, 54, 119) == 0xff000000);
    assert(pixel_at(surface, 69, 119) == 0xff14be3c);
    assert(pixel_at(surface, 296, 240) == 0xff14be3c);
    assert(pixel_at(surface, 297, 240) == 0xff000000);
    assert(pixel_at(surface, 348, 207) == 0xff8e2846);
    assert(pixel_at(surface, 348, 234) == 0xffc0466b);
    assert(pixel_at(surface, 352, 234) == 0xff000000);
    assert(pixel_at(surface, 356, 234) == 0xffc0466b);
    assert(pixel_at(surface, 356, 242) == 0xff000000);
    assert(pixel_at(surface, 348, 261) == 0xff000000);
    assert(pixel_at(surface, 356, 261) == 0xff4a3d49);
    assert(pixel_at(surface, 69, 600) == 0xff000000);
    assert(pixel_at(surface, 69, 601) == 0xff4a3d49);
    assert(pixel_at(surface, 60, 615) == 0xff231b20);
    assert(pixel_at(surface, 69, 640) == 0xff000000);
    assert(count_color(surface, (OverlayRect){0, 675, 1280, 45}, 0xff000000) == 1280u * 45);
    const OverlayRect warning = {340, 310, 830, 45};
    assert(count_color(surface, warning, 0xffe2bc55) == 0);
    OverlayRect details = {340, 286, 400, 16};
    uint64_t initial_details = region_hash(surface, details);

    picture.idle_ms = 60000;
    picture.menu_available = true;
    picture.bytes_read = 26 * 1024 * 1024;
    assert(overlay_paint_loading(surface, &picture) == RUNTIME_STATUS_OK);
    assert(region_hash(surface, details) != initial_details);
    assert(count_color(surface, (OverlayRect){340, 312, 830, 16}, 0xffe2bc55) > 0);
    assert(count_color(surface, (OverlayRect){340, 333, 830, 16}, 0xffe2bc55) > 0);
    assert(pixel_at(surface, 69, 641) == 0xff4a3d49);
    for (int y = 0; y < surface->height; ++y) {
        for (size_t padding = 0; padding < PREVIEW_PADDING; ++padding)
            assert(surface->pixels[(size_t)y * surface->stride + PREVIEW_WIDTH * PIXEL_BYTES + padding] == 0x7d);
    }
}

RuntimeStatus overlay_paint_loading_layers(OverlaySurface *surface, OverlaySurface *base,
                                           const OverlayLoadingPicture *picture, OverlayRect *status,
                                           bool rebuild_base, bool redraw_status);

#ifdef CARAFE_TEST_MEASURE_WRAP
static size_t title_measurements;
static size_t text_measurements;

OverlayTextSize __real_overlay_loading_measure_text(OverlayFont *font, const char *text, int size, bool shared);
OverlayTextSize __wrap_overlay_loading_measure_text(OverlayFont *font, const char *text, int size, bool shared)
{
    ++text_measurements;
    if (strcmp(text, "Game") == 0)
        ++title_measurements;
    return __real_overlay_loading_measure_text(font, text, size, shared);
}
#endif

static void check_incremental_picture(OverlaySurface *reference)
{
    OverlaySurface cached = allocate_surface();
    OverlaySurface base = allocate_surface();
    OverlayRect status = {0};
    uint8_t cover_pixel[] = {50, 80, 120, 255};
    OverlaySurface cover = {cover_pixel, 1, 1, sizeof(cover_pixel), sizeof(cover_pixel)};
    OverlayLoadingPicture picture = {
        .title = "Game", .cover = &cover, .menu_available = true, .language = "en",
        .step = OVERLAY_LOADING_GAME, .idle_ms = 61000, .status_override = "Long status message"
    };
    for (unsigned frame = 0; frame < 4; ++frame) {
        if (frame == 1) {
            picture.idle_ms = 0;
            picture.step = OVERLAY_LOADING_FIRST_PICTURE;
            picture.status_override = "Short";
        }
        if (frame == 3)
            picture.menu_available = false;
#ifdef CARAFE_TEST_MEASURE_WRAP
        title_measurements = 0;
        text_measurements = 0;
#endif
        bool rebuild = frame == 0 || frame == 3;
        assert(overlay_paint_loading_layers(&cached, &base, &picture, &status, rebuild, frame == 1) == RUNTIME_STATUS_OK);
#ifdef CARAFE_TEST_MEASURE_WRAP
        assert(title_measurements == (size_t)rebuild);
        assert((text_measurements == 0) == (frame == 2));
#endif
        assert(overlay_paint_loading(reference, &picture) == RUNTIME_STATUS_OK);
        assert(memcmp(cached.pixels, reference->pixels, cached.capacity) == 0);
    }
    free(base.pixels);
    free(cached.pixels);
}

static void check_locales(OverlaySurface *surface)
{
    static const char *const tags[] = {
        "en", "ru", "zh-Hans", "ja", "ko", "zh-Hant", "fr", "fr-CA",
        "de", "it", "es", "es-419", "nl", "pt", "pt-BR"
    };
    OverlayLoadingPicture picture = {
        .step = OVERLAY_LOADING_FIRST_PICTURE, .elapsed_ms = 73200, .idle_ms = 61000,
        .bytes_read = 124 * 1024 * 1024, .menu_available = true
    };
    OverlayRect readout_and_hints = {0, 110, 1100, 565};
    uint64_t hashes[sizeof(tags) / sizeof(tags[0])];
    for (size_t index = 0; index < sizeof(tags) / sizeof(tags[0]); ++index) {
        picture.language = tags[index];
        assert(overlay_paint_loading(surface, &picture) == RUNTIME_STATUS_OK);
        hashes[index] = region_hash(surface, readout_and_hints);
        for (size_t previous = 0; previous < index; ++previous)
            assert(hashes[index] != hashes[previous]);
    }
    picture.language = "es-MX";
    assert(overlay_paint_loading(surface, &picture) == RUNTIME_STATUS_OK);
    assert(region_hash(surface, readout_and_hints) == hashes[11]);
}

static void check_movie(OverlaySurface *surface)
{
    static const uint8_t gif[] = {
        'G', 'I', 'F', '8', '9', 'a', 3, 0, 3, 0, 0x80, 0, 0, 0, 0, 0, 200, 30, 60,
        0x21, 0xf9, 4, 0, 10, 0, 0, 0,
        0x2c, 0, 0, 0, 0, 3, 0, 3, 0, 0, 2, 8, 0x0c, 0xc3, 0x30, 0x0c, 0xc3, 0x30, 0x4c, 0x01, 0,
        0x21, 0xf9, 4, 0, 20, 0, 0, 0,
        0x2c, 0, 0, 0, 0, 3, 0, 3, 0, 0, 2, 8, 0x04, 0x41, 0x10, 0x04, 0x41, 0x10, 0x44, 0x01, 0,
        0x3b
    };
    const char *path = "carafe-test-loading.gif";
    FILE *fixture = fopen(path, "wb");
    assert(fixture && fwrite(gif, 1, sizeof(gif), fixture) == sizeof(gif) && fclose(fixture) == 0);
    OverlayMovie movie = {0};
    RuntimeStatus loaded = overlay_load_movie(path, &movie);
    assert(remove(path) == 0);
    assert(loaded == RUNTIME_STATUS_OK);
    assert(movie.count == 2 && movie.width == 3 && movie.height == 3 && movie.total_ms == 300);
    assert(overlay_movie_frame_index(&movie, 99) == 0);
    assert(overlay_movie_frame_index(&movie, 100) == 1);
    assert(overlay_movie_frame_index(&movie, 299) == 1);
    assert(overlay_movie_frame_index(&movie, 300) == 0);
    OverlayLoadingPicture picture = {.movie = &movie};
    assert(overlay_paint_loading(surface, &picture) == RUNTIME_STATUS_OK);
    assert(pixel_at(surface, 1243, 668) == 0xffc81e3c);
    assert(pixel_at(surface, 1244, 669) == 0xffc81e3c);
    assert(pixel_at(surface, 1245, 669) == 0xff000000);
    picture.elapsed_ms = 100;
    assert(overlay_paint_loading(surface, &picture) == RUNTIME_STATUS_OK);
    assert(pixel_at(surface, 1244, 669) == 0xff000000);
    overlay_free_movie(&movie);

    fixture = fopen(path, "wb");
    assert(fixture && fwrite(gif, 1, sizeof(gif) - 1, fixture) == sizeof(gif) - 1 && fclose(fixture) == 0);
    loaded = overlay_load_movie(path, &movie);
    assert(remove(path) == 0);
    assert(loaded == RUNTIME_STATUS_INVALID_ARGUMENT && movie.frames == NULL);
}

#ifdef CARAFE_TEST_OVERLAY_PNG
static bool write_png(const char *path, const OverlaySurface *surface)
{
    png_image image = {.version = PNG_IMAGE_VERSION, .format = PNG_FORMAT_RGBA,
                       .width = (png_uint_32)surface->width, .height = (png_uint_32)surface->height};
    bool written = png_image_write_to_file(&image, path, 0, surface->pixels, (png_int_32)surface->stride, NULL) != 0;
    if (!written)
        fprintf(stderr, "%s\n", image.message);
    png_image_free(&image);
    return written;
}

static void check_splash(OverlaySurface *surface)
{
    const char *path = "carafe-test-loading.png";
    uint8_t pixels[6 * 6 * PIXEL_BYTES];
    for (size_t index = 0; index < sizeof(pixels); index += PIXEL_BYTES) {
        pixels[index] = 50;
        pixels[index + 1] = 90;
        pixels[index + 2] = 130;
        pixels[index + 3] = 0;
    }
    OverlaySurface fixture = {pixels, 6, 6, 6 * PIXEL_BYTES, sizeof(pixels)};
    assert(write_png(path, &fixture));
    OverlaySurface splash = {0};
    RuntimeStatus loaded = overlay_load_splash(path, &splash);
    assert(remove(path) == 0);
    assert(loaded == RUNTIME_STATUS_OK);
    OverlayLoadingPicture picture = {.splash = &splash};
    assert(overlay_paint_loading(surface, &picture) == RUNTIME_STATUS_OK);
    assert(pixel_at(surface, 51, 15) == 0xff325a82);
    assert(pixel_at(surface, 54, 16) == 0xff325a82);
    assert(pixel_at(surface, 55, 16) == 0xff000000);
    assert(pixel_at(surface, 54, 17) == 0xff000000);
    free(splash.pixels);
}
#endif

void test_loading_picture(void)
{
    OverlaySurface surface = allocate_surface();
    check_base_layout(&surface);
    check_incremental_picture(&surface);
    check_locales(&surface);
    check_movie(&surface);
#ifdef CARAFE_TEST_OVERLAY_PNG
    check_splash(&surface);
#endif
    free(surface.pixels);
}

int render_loading_preview(int argc, char **argv)
{
#ifdef CARAFE_TEST_OVERLAY_PNG
    if ((argc == 6 || argc == 7) && strcmp(argv[1], "--preview") == 0) {
        OverlaySurface surface = allocate_surface();
        OverlaySurface splash = {0};
        OverlayMovie movie = {0};
        OverlayFont *font = NULL;
        OverlaySurface cover = {0};
        bool loaded = overlay_load_splash(argv[3], &splash) == RUNTIME_STATUS_OK &&
                      overlay_load_movie(argv[4], &movie) == RUNTIME_STATUS_OK &&
                      overlay_font_load(argv[5], &font) == RUNTIME_STATUS_OK &&
                      (argc == 6 || overlay_load_splash(argv[6], &cover) == RUNTIME_STATUS_OK);
        OverlayLoadingPicture picture = {
            .step = OVERLAY_LOADING_GAME, .title = "Windows game", .language = "en",
            .splash = &splash, .movie = &movie, .font = font, .cover = argc == 7 ? &cover : NULL,
            .elapsed_ms = 73500, .idle_ms = 62000, .bytes_read = 124 * 1024 * 1024, .menu_available = true
        };
        bool written = loaded && overlay_paint_loading(&surface, &picture) == RUNTIME_STATUS_OK &&
                       write_png(argv[2], &surface);
        free(cover.pixels);
        overlay_font_destroy(font);
        overlay_free_movie(&movie);
        free(splash.pixels);
        free(surface.pixels);
        if (!loaded)
            fprintf(stderr, "Could not load preview assets\n");
        return written ? EXIT_SUCCESS : EXIT_FAILURE;
    }
#else
    (void)argc;
    (void)argv;
#endif
    fprintf(stderr, "Usage with PNG enabled: test_overlay --preview output.png logo.png movie.gif font.ttf [cover.png]\n");
    return EXIT_FAILURE;
}
