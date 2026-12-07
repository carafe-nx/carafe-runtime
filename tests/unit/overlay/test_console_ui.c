#ifdef NDEBUG
#undef NDEBUG
#endif

#include "overlay_ui.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
#include "config.h"
#include "registry.h"
#endif

#ifdef CARAFE_TEST_OVERLAY_PNG
#include <png.h>
#endif

enum { UI_WIDTH = 1280, UI_HEIGHT = 720, UI_STRIDE = UI_WIDTH * 4 + 8 };

static OverlaySurface new_surface(void)
{
    size_t bytes = UI_STRIDE * UI_HEIGHT;
    uint8_t *pixels = calloc(1, bytes);
    assert(pixels);
    return (OverlaySurface){pixels, UI_WIDTH, UI_HEIGHT, UI_STRIDE, bytes};
}

static uint32_t color_at(OverlaySurface surface, int x, int y)
{
    const uint8_t *pixel = surface.pixels + (size_t)y * surface.stride + x * 4;
    return (uint32_t)pixel[3] << 24 | (uint32_t)pixel[0] << 16 | (uint32_t)pixel[1] << 8 | pixel[2];
}

static void clear(OverlaySurface surface)
{
    memset(surface.pixels, 0, surface.capacity);
}

static void check_cached_background(OverlaySurface surface)
{
    const unsigned alpha = 214;
    memset(surface.pixels, 0x7f, surface.capacity);
    OverlaySurface reference = new_surface();
    memcpy(reference.pixels, surface.pixels, surface.capacity);
    const float center_x = surface.width * 0.78f;
    const float center_y = surface.height * 0.46f;
    const float bottom = surface.height - center_y;
    const float reach = sqrtf(center_x * center_x + bottom * bottom);
    for (int y = 0; y < surface.height; ++y) {
        for (int x = 0; x < surface.width; ++x) {
            const float dx = x - center_x, dy = y - center_y;
            const float position = sqrtf(dx * dx + dy * dy) / reach;
            bool inner = position < 0.45f;
            unsigned fraction = (unsigned)((inner ? position / 0.45f :
                                            fminf((position - 0.45f) / 0.55f, 1.0f)) * 255.0f);
            uint32_t from = inner ? OVERLAY_UI_CENTER : OVERLAY_UI_MIDDLE;
            uint32_t to = inner ? OVERLAY_UI_MIDDLE : OVERLAY_UI_EDGE;
            uint32_t color = 0;
            for (unsigned shift = 0; shift < 24; shift += 8)
                color |= ((((from >> shift) & 255) * (255 - fraction) +
                           ((to >> shift) & 255) * fraction) / 255) << shift;
            overlay_blend_pixel(reference.pixels + (size_t)y * reference.stride + x * 4,
                                overlay_ui_color(color, alpha));
        }
    }
    OverlayCanvas canvas = overlay_ui_canvas(&surface, NULL);
    for (unsigned frame = 0; frame < 2; ++frame) {
        memset(surface.pixels, 0x7f, surface.capacity);
        overlay_ui_background(&canvas, alpha);
        assert(memcmp(surface.pixels, reference.pixels, surface.capacity) == 0);
    }
    free(reference.pixels);
    clear(surface);
}

#ifdef CARAFE_TEST_MEASURE_WRAP
static size_t measured_bytes;
OverlayTextSize __real_overlay_font_measure_weight(OverlayFont *font, const char *text, int size, OverlayFontWeight weight);
OverlayTextSize __wrap_overlay_font_measure_weight(OverlayFont *font, const char *text, int size, OverlayFontWeight weight)
{
    measured_bytes += strlen(text);
    return __real_overlay_font_measure_weight(font, text, size, weight);
}

static void check_linear_wrap(OverlaySurface surface)
{
    const OverlayTextStyle style = {.size = 7, .line_height = 10, .color = OVERLAY_UI_INK};
    OverlayCanvas canvas = overlay_ui_canvas(&surface, NULL);
    assert(overlay_ui_wrapped_height(&canvas, "   one two three", &style, 46) == 20);
    assert(overlay_ui_wrapped_height(&canvas, "    ", &style, 46) == 0);
    const char text[] = "one two three four five six seven eight nine ten eleven twelve thirteen fourteen";
    measured_bytes = 0;
    const int height = overlay_ui_wrapped_height(&canvas, text, &style, 250);
    assert(height == 20);
    assert(measured_bytes <= sizeof(text));
    assert(overlay_ui_wrap(&canvas, text, &style, 0, 0, 250) == height);
    clear(surface);
}
#endif

#ifdef CARAFE_TEST_GLYPH_CACHE
#include <ft2build.h>
#include FT_FREETYPE_H

static size_t rasterizations;
FT_Error __real_FT_Render_Glyph(FT_GlyphSlot slot, FT_Render_Mode mode);
FT_Error __wrap_FT_Render_Glyph(FT_GlyphSlot slot, FT_Render_Mode mode)
{
    ++rasterizations;
    return __real_FT_Render_Glyph(slot, mode);
}

static void check_cached_glyphs(OverlaySurface cold, OverlayFont *font)
{
    OverlaySurface hot = new_surface();
    const OverlayColor color = {42, 77, 128, 215};
    rasterizations = 0;
    overlay_font_draw_weight(font, &cold, 0, 3, "AV fi é Њ", 25, OVERLAY_FONT_REGULAR, color);
    assert(rasterizations > 0);
    size_t cold_rasterizations = rasterizations;
    overlay_font_draw_weight(font, &hot, 0, 3, "AV fi é Њ", 25, OVERLAY_FONT_REGULAR, color);
    assert(rasterizations == cold_rasterizations);
    assert(memcmp(cold.pixels, hot.pixels, cold.capacity) == 0);
    overlay_font_draw_weight(font, &hot, 0, 3, "AV fi é Њ", 28, OVERLAY_FONT_REGULAR, color);
    assert(rasterizations > cold_rasterizations);
    free(hot.pixels);
    clear(cold);
}
#endif

static const OverlayErrorReport error_report = {
    .code = 0xc0000005, .elapsed_seconds = 43, .game_title = "Windows game", .language = "en",
    .module = "game.exe+0x0001C824", .log_path = "sdmc:/switch/wine/logs/autorun_runtime.log",
    .settings_available = true,
};

static void check_error(OverlaySurface surface, OverlayFont *font)
{
    OverlayErrorReport report = error_report;
    assert(overlay_error_action(&report, 0) == OVERLAY_ERROR_RESTART);
    assert(overlay_error_action(&report, 1) == OVERLAY_ERROR_SETTINGS);
    assert(overlay_error_action(&report, 2) == OVERLAY_ERROR_EXIT);
    assert(overlay_error_action(&report, 3) == OVERLAY_ERROR_NO_ACTION);
    assert(overlay_render_error_report(&surface, font, NULL, &report, 3) == RUNTIME_STATUS_INVALID_ARGUMENT);
    assert(overlay_render_error_report(&surface, font, NULL, &report, 0) == RUNTIME_STATUS_OK);
    assert(color_at(surface, 0, 719) == UINT32_C(0xff140709));
    assert(color_at(surface, 75, 618) == UINT32_C(0xfffff5f8));
    report.code = UINT32_C(0xc0000135);
    assert(overlay_error_action(&report, 0) == OVERLAY_ERROR_EXIT);
    report.trial = true;
    assert(overlay_error_action(&report, 0) == OVERLAY_ERROR_REVERT);
    assert(overlay_error_action(&report, 1) == OVERLAY_ERROR_KEEP);
    report.trial = false;
    report.native_failure = true;
    report.native_pc = UINT32_C(0x71460140);
    report.repeated = true;
    assert(overlay_error_action(&report, 0) == OVERLAY_ERROR_RECOMMENDED);
    const char *const languages[] = {
        "ru", "en", "zh-Hans", "ja", "ko", "zh-Hant", "fr", "fr-CA", "de", "it", "es",
        "es-419", "nl", "pt", "pt-BR",
    };
    for (size_t index = 0; index < sizeof(languages) / sizeof(*languages); ++index) {
        report.language = languages[index];
        assert(overlay_render_error_report(&surface, font, NULL, &report, 0) == RUNTIME_STATUS_OK);
    }
}

static const uint32_t frame_times[] = {17330, 16200, 16444, 17850, 16550, 15849, 17110, 16012};
static const OverlayHudMetrics hud_metrics = {
    .mode = OVERLAY_HUD_FULL, .fps_tenths = 598, .api = "D3D11",
    .version = "DXVK", .device = "NVIDIA Tegra X1", .memory = "Memory: 672 MB",
    .compiler = "Compiler: idle", .frame_times_us = frame_times,
    .frame_time_count = sizeof(frame_times) / sizeof(*frame_times),
};
static const OverlayKeyboardVisual keyboard_state = {.row = 2, .column = 5, .visible = true};

static void check_hud_and_keyboard(OverlaySurface surface, OverlayFont *font)
{
    clear(surface);
    OverlayHudMetrics metrics = hud_metrics;
    metrics.dxvk_owns_hud = true;
    assert(overlay_render_hud_metrics(&surface, font, &metrics) == RUNTIME_STATUS_OK);
    for (size_t index = 0; index < surface.capacity; ++index)
        assert(surface.pixels[index] == 0);
    metrics.dxvk_owns_hud = false;
    metrics.mode = OVERLAY_HUD_FPS;
    assert(overlay_render_hud_metrics(&surface, font, &metrics) == RUNTIME_STATUS_OK);
    assert(color_at(surface, 8, 520) == 0);
    metrics.mode = OVERLAY_HUD_FULL;
    assert(overlay_render_hud_metrics(&surface, font, &metrics) == RUNTIME_STATUS_OK);
    assert(color_at(surface, 8, 520) == UINT32_C(0xbf000000));
    clear(surface);
    assert(overlay_render_keyboard(&surface, font, &keyboard_state) == RUNTIME_STATUS_OK);
    assert(color_at(surface, 148, 380) == UINT32_C(0xff3a3f4b));
    assert(color_at(surface, 149, 381) == UINT32_C(0xff15171c));
    for (int row = 0; row < surface.height; ++row)
        assert(color_at(surface, surface.width, row) == 0);
}

#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
#define LABELS(text) "\t" text "\t" text "\t" text "\t" text "\t" text "\t" text "\t" text "\t" text \
    "\t" text "\t" text "\t" text "\t" text "\t" text "\t" text "\t" text
#define VALUE(value, label) "value\t" value LABELS(label) "\n"
#define SETTING(id, file, when, def, condition, apis, title, description) \
    "setting\t" id "\t" file "\t" id "\t" when "\t" def "\t" condition "\t" apis LABELS(title) LABELS(description) "\n"
static const char catalog[] =
    "carafe-menu\t2\nlanguages\tru\ten\tzh-Hans\tja\tko\tzh-Hant\tfr\tfr-CA\tde\tit\tes\tes-419\tnl\tpt\tpt-BR\n"
    "api\td3d11\n"
    "section\tgraphics" LABELS("Graphics") "\n"
    SETTING("frame-limit", "program", "now", "0", "-", "-", "Frame rate limit", "Limits the frame rate.")
    VALUE("-", "No limit") VALUE("30", "30") VALUE("60", "60")
    SETTING("vsync", "program", "restart", "0", "-", "-", "VSync", "Synchronize with the display refresh.")
    VALUE("1", "On") VALUE("0", "Off")
    SETTING("dxvk-hud", "program", "restart", "0", "-", "d3d11", "DXVK HUD", "Show frame timing and renderer metrics.")
    VALUE("0", "Off") VALUE("fps", "FPS") VALUE("api,fps,frametimes", "Compact")
    "section\tcontrols" LABELS("Controls") "\n"
    SETTING("input-mode", "keys", "restart", "0", "-", "-", "Input mode", "Choose how the game sees the controls.")
    VALUE("1", "Controller") VALUE("2", "Keyboard and mouse")
    "section\tsystem" LABELS("System") "\n"
    "group\ttranslation\t-" LABELS("Translation") "\n"
    "page\tgpu" LABELS("General") "\n"
    SETTING("verbose", "program", "restart", "0", "-", "-", "Verbose logs", "Log more.")
    VALUE("0", "Off") VALUE("1", "On")
    "page\tadvanced" LABELS("Advanced") "\n"
    SETTING("profile", "program", "restart", "0", "-", "-", "Profile", "Measure runtime activity.")
    VALUE("0", "Off") VALUE("1", "On")
    "end\n"
    "preset\tdefault" LABELS("Recommended") LABELS("Default settings.") "\n"
    "set\tverbose\t0\nset\tprofile\t0\n"
    "preset\tdebug" LABELS("Diagnostic") LABELS("Extra logging and profiling.") "\n"
    "set\tverbose\t1\nset\tprofile\t1\n"
    "section\texperimental" LABELS("Experimental") "\n"
    "suggest\tcrash\tvsync\t1" LABELS("Try disabling synchronization.") "\n"
    "pad\t1" LABELS("A") "\n"
    "pad\t2" LABELS("B") "\n"
    "key\t0x41" LABELS("A") "\n"
    "key\t0x42" LABELS("B") "\n";

static OverlaySettingsMenu *new_menu(const char *text, size_t length, OverlayMenuFailure failure)
{
    CarafeConfig base;
    CarafeConfig start;
    assert(config_defaults(&base) == RUNTIME_STATUS_OK);
    start = base;
    snprintf(start.title, sizeof(start.title), "Windows game");
    snprintf(start.language, sizeof(start.language), "en");
    OverlaySettingsMenu *menu = NULL;
    assert(overlay_settings_menu_create_catalog(&base, &start, text, length, failure, &menu) == RUNTIME_STATUS_OK);
    return menu;
}

static OverlayMenuAction command(OverlaySettingsMenu *menu, OverlayMenuCommand input)
{
    OverlayMenuAction action;
    assert(overlay_settings_menu_input(menu, input, &action) == RUNTIME_STATUS_OK);
    return action;
}

static void check_menu(OverlaySurface surface, OverlayFont *font)
{
    OverlaySettingsMenu *menu = new_menu(catalog, sizeof(catalog) - 1, OVERLAY_MENU_FAILURE_NONE);
    clear(surface);
    assert(overlay_settings_menu_render(menu, font, &surface) == RUNTIME_STATUS_OK);
    assert(color_at(surface, 0, 719) == UINT32_C(0xd6140709));
    assert(color_at(surface, 75, 135) == UINT32_C(0xfffff5f8));
    OverlayMenuAction action;
    uint32_t generation = overlay_settings_menu_generation(menu);
    assert(overlay_settings_menu_pad(menu, 0, 1, -1, 0, &action) == RUNTIME_STATUS_OK);
    assert(action == OVERLAY_MENU_CONTINUE && overlay_settings_menu_generation(menu) == generation);
    assert(overlay_settings_menu_pad(menu, OVERLAY_MENU_PAD_RIGHT, 0, 0, 1, &action) == RUNTIME_STATUS_OK);
    assert(action == OVERLAY_MENU_LIVE_CHANGE);
    assert(overlay_settings_menu_generation(menu) == ++generation);
    assert(overlay_settings_menu_config(menu)->graphics.frame_rate_limit == 30);
    assert(overlay_settings_menu_pad(menu, OVERLAY_MENU_PAD_RIGHT, 0, 0, 200000000, &action) == RUNTIME_STATUS_OK);
    assert(action == OVERLAY_MENU_CONTINUE && overlay_settings_menu_config(menu)->graphics.frame_rate_limit == 30);
    assert(overlay_settings_menu_generation(menu) == generation);
    assert(overlay_settings_menu_pad(menu, OVERLAY_MENU_PAD_RIGHT, 0, 0, 400000000, &action) == RUNTIME_STATUS_OK);
    assert(action == OVERLAY_MENU_LIVE_CHANGE && overlay_settings_menu_config(menu)->graphics.frame_rate_limit == 60);
    assert(overlay_settings_menu_generation(menu) == ++generation);
    assert(command(menu, OVERLAY_MENU_PREVIOUS_VALUE) == OVERLAY_MENU_LIVE_CHANGE);
    assert(overlay_settings_menu_start(menu)->graphics.frame_rate_limit == 0);
    clear(surface);
    assert(overlay_settings_menu_render(menu, font, &surface) == RUNTIME_STATUS_OK);
    assert(overlay_settings_menu_touch(menu, 120, 183, &action) == RUNTIME_STATUS_OK);
    assert(action == OVERLAY_MENU_CONTINUE && overlay_settings_menu_config(menu)->graphics.vsync);
    clear(surface);
    assert(overlay_settings_menu_render(menu, font, &surface) == RUNTIME_STATUS_OK);
    assert(overlay_settings_menu_touch(menu, 120, 183, &action) == RUNTIME_STATUS_OK);
    assert(action == OVERLAY_MENU_CONTINUE);
    assert(!overlay_settings_menu_config(menu)->graphics.vsync);
    assert(command(menu, OVERLAY_MENU_UP) == OVERLAY_MENU_CONTINUE);
    assert(command(menu, OVERLAY_MENU_NEXT_VALUE) == OVERLAY_MENU_LIVE_CHANGE);
    CarafeConfig live = *overlay_settings_menu_start(menu);
    assert(overlay_settings_menu_merge_live(menu, &live) == RUNTIME_STATUS_OK);
    assert(live.graphics.frame_rate_limit == 60);
    assert(live.graphics.vsync);
    assert(!overlay_settings_menu_config(menu)->graphics.vsync);
    assert(command(menu, OVERLAY_MENU_RESTART_COMMAND) == OVERLAY_MENU_CONTINUE);
    assert(command(menu, OVERLAY_MENU_NEXT_VALUE) == OVERLAY_MENU_CONTINUE);
    assert(command(menu, OVERLAY_MENU_NEXT_VALUE) == OVERLAY_MENU_CONTINUE);
    assert(command(menu, OVERLAY_MENU_CONFIRM) == OVERLAY_MENU_CONTINUE);
    assert(overlay_settings_menu_config(menu)->graphics.vsync);
    assert(overlay_settings_menu_config(menu)->graphics.frame_rate_limit == 60);
    assert(command(menu, OVERLAY_MENU_NEXT_TAB) == OVERLAY_MENU_CONTINUE);
    assert(command(menu, OVERLAY_MENU_CONFIRM) == OVERLAY_MENU_CONTINUE);
    assert(command(menu, OVERLAY_MENU_NEXT_VALUE) == OVERLAY_MENU_CONTINUE);
    assert(command(menu, OVERLAY_MENU_CONFIRM) == OVERLAY_MENU_LIVE_CHANGE);
    assert(overlay_settings_menu_merge_live(menu, &live) == RUNTIME_STATUS_OK);
    assert(live.input.pad_binding_count || live.input.keyboard_binding_count);
    assert(command(menu, OVERLAY_MENU_NEXT_TAB) == OVERLAY_MENU_CONTINUE);
    assert(command(menu, OVERLAY_MENU_NEXT_VALUE) == OVERLAY_MENU_CONTINUE);
    assert(overlay_settings_menu_config(menu)->profile);
    assert(overlay_settings_menu_merge_live(menu, &live) == RUNTIME_STATUS_OK);
    assert(!live.profile);
    assert(command(menu, OVERLAY_MENU_RESTART_COMMAND) == OVERLAY_MENU_CONTINUE);
    assert(command(menu, OVERLAY_MENU_NEXT_VALUE) == OVERLAY_MENU_CONTINUE);
    assert(command(menu, OVERLAY_MENU_CONFIRM) == OVERLAY_MENU_DEFER);
    assert(overlay_settings_menu_config(menu)->profile);
    assert(command(menu, OVERLAY_MENU_RESTART_COMMAND) == OVERLAY_MENU_CONTINUE);
    assert(command(menu, OVERLAY_MENU_CONFIRM) == OVERLAY_MENU_TRIAL_RESTART);
    assert(command(menu, OVERLAY_MENU_DISCARD_COMMAND) == OVERLAY_MENU_DISCARD);
    overlay_settings_menu_destroy(menu);
}

static RegistryStore *attach_registry(OverlaySettingsMenu *menu, RegistryKey *machine)
{
    RegistryStore *store;
    assert(registry_store_create(NULL, &store) == RUNTIME_STATUS_OK);
    const char machine_path[] = "\\Registry\\Machine";
    const char user_path[] = "\\Registry\\User\\S-1-5-21-0-0-0-1000";
    RegistryKeyInfo machine_info, user_info;
    assert(registry_open_key(store, 0, (RegistryName){machine_path, sizeof(machine_path) - 1, REGISTRY_UTF8},
                             0, &machine_info) == RUNTIME_STATUS_OK);
    assert(registry_open_key(store, 0, (RegistryName){user_path, sizeof(user_path) - 1, REGISTRY_UTF8},
                             0, &user_info) == RUNTIME_STATUS_OK);
    *machine = machine_info.key;
    assert(overlay_settings_menu_attach_registry(menu, store, machine_info.key, user_info.key) == RUNTIME_STATUS_OK);
    return store;
}

static void enter_registry(OverlaySettingsMenu *menu)
{
    assert(command(menu, OVERLAY_MENU_NEXT_TAB) == OVERLAY_MENU_CONTINUE);
    assert(command(menu, OVERLAY_MENU_NEXT_TAB) == OVERLAY_MENU_CONTINUE);
    for (int row = 0; row < 2; ++row)
        assert(command(menu, OVERLAY_MENU_DOWN) == OVERLAY_MENU_CONTINUE);
    assert(command(menu, OVERLAY_MENU_CONFIRM) == OVERLAY_MENU_CONTINUE);
    assert(command(menu, OVERLAY_MENU_CONFIRM) == OVERLAY_MENU_CONTINUE);
}

static void check_registry(OverlaySurface surface, OverlayFont *font)
{
    OverlaySettingsMenu *menu = new_menu(catalog, sizeof(catalog) - 1, OVERLAY_MENU_FAILURE_NONE);
    RegistryKey machine;
    RegistryStore *store = attach_registry(menu, &machine);
    enter_registry(menu);
    assert(command(menu, OVERLAY_MENU_EDIT_COMMAND) == OVERLAY_MENU_CONTINUE);
    assert(command(menu, OVERLAY_MENU_CONFIRM) == OVERLAY_MENU_CONTINUE);
    assert(command(menu, OVERLAY_MENU_NEXT_TAB) == OVERLAY_MENU_CONTINUE);
    assert(command(menu, OVERLAY_MENU_NEXT_TAB) == OVERLAY_MENU_CONTINUE);
    assert(command(menu, OVERLAY_MENU_CONFIRM) == OVERLAY_MENU_CONTINUE);
    clear(surface);
    assert(overlay_settings_menu_render(menu, font, &surface) == RUNTIME_STATUS_OK);
    assert(command(menu, OVERLAY_MENU_RESTART_COMMAND) == OVERLAY_MENU_CONTINUE);
    uint8_t value[4] = {0};
    RegistryValueBuffer output = {value, sizeof(value), 0, 0};
    RegistryName name = {"1", 1, REGISTRY_UTF8};
    assert(registry_query_value(store, machine, name, &output) == RUNTIME_STATUS_NOT_FOUND);
    assert(overlay_settings_menu_apply_registry(menu) == RUNTIME_STATUS_OK);
    assert(registry_query_value(store, machine, name, &output) == RUNTIME_STATUS_OK);
    assert(output.type == REGISTRY_REG_DWORD && output.size == sizeof(value) && value[0] == 1);
    overlay_settings_menu_destroy(menu);
    registry_store_release(store);
}
#endif

void test_console_ui(void)
{
    OverlayFont *font = NULL;
    const char *font_path = getenv("CARAFE_TEST_FONT");
    if (font_path)
        assert(overlay_font_load(font_path, &font) == RUNTIME_STATUS_OK);
    OverlaySurface surface = new_surface();
    check_cached_background(surface);
#ifdef CARAFE_TEST_MEASURE_WRAP
    check_linear_wrap(surface);
#endif
#ifdef CARAFE_TEST_GLYPH_CACHE
    if (font)
        check_cached_glyphs(surface, font);
#endif
    check_error(surface, font);
    check_hud_and_keyboard(surface, font);
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    check_menu(surface, font);
    check_registry(surface, font);
#endif
    overlay_font_destroy(font);
    free(surface.pixels);
}

#if defined(CARAFE_TEST_OVERLAY_PNG) && defined(CARAFE_OVERLAY_HAS_CONFIG_MENU)
static void save_preview(const char *directory, const char *name, const OverlaySurface *surface)
{
    char path[2048];
    int length = snprintf(path, sizeof(path), "%s/%s.png", directory, name);
    assert(length > 0 && (size_t)length < sizeof(path));
    png_image image = {.version = PNG_IMAGE_VERSION, .format = PNG_FORMAT_RGBA,
                      .width = (png_uint_32)surface->width, .height = (png_uint_32)surface->height};
    if (!png_image_write_to_file(&image, path, 0, surface->pixels, (png_int_32)surface->stride, NULL))
        fprintf(stderr, "%s: %s\n", path, image.message);
    assert(image.warning_or_error < 2);
    png_image_free(&image);
}

static char *read_catalog(const char *path, size_t *length)
{
    FILE *file = fopen(path, "rb");
    assert(file && fseek(file, 0, SEEK_END) == 0);
    long size = ftell(file);
    assert(size > 0 && size <= 1024 * 1024 && fseek(file, 0, SEEK_SET) == 0);
    char *text = malloc((size_t)size);
    assert(text && fread(text, 1, (size_t)size, file) == (size_t)size);
    assert(fclose(file) == 0);
    *length = (size_t)size;
    return text;
}

static void menu_preview(OverlaySettingsMenu *menu, OverlayFont *font, OverlaySurface surface,
                         const char *directory, const char *name)
{
    clear(surface);
    assert(overlay_settings_menu_render(menu, font, &surface) == RUNTIME_STATUS_OK);
    save_preview(directory, name, &surface);
}

int render_console_previews(int argc, char **argv)
{
    assert(argc == 4 || argc == 5);
    OverlayFont *font;
    assert(overlay_font_load(argv[2], &font) == RUNTIME_STATUS_OK);
    OverlaySurface surface = new_surface();
    const char *directory = argv[3];
    OverlayErrorReport report = error_report;
    assert(overlay_render_error_report(&surface, font, NULL, &report, 0) == RUNTIME_STATUS_OK);
    save_preview(directory, "error-1to1-preview", &surface);
    report.trial = true;
    assert(overlay_render_error_report(&surface, font, NULL, &report, 0) == RUNTIME_STATUS_OK);
    save_preview(directory, "error-trial-1to1-preview", &surface);
    report.trial = false;
    report.native_failure = true;
    report.code = UINT32_C(0x96000004);
    report.native_pc = UINT32_C(0x71460140);
    report.module = "carafe-runtime.nro+0x00010140";
    assert(overlay_render_error_report(&surface, font, NULL, &report, 0) == RUNTIME_STATUS_OK);
    save_preview(directory, "error-native-1to1-preview", &surface);

    size_t length = sizeof(catalog) - 1;
    char *external = argc == 5 ? read_catalog(argv[4], &length) : NULL;
    OverlaySettingsMenu *menu = new_menu(external ? external : catalog, length, OVERLAY_MENU_FAILURE_NONE);
    if (external)
        command(menu, OVERLAY_MENU_NEXT_TAB);
    menu_preview(menu, font, surface, directory, "menu-1to1-preview");
    command(menu, OVERLAY_MENU_DOWN);
    command(menu, OVERLAY_MENU_CONFIRM);
    command(menu, OVERLAY_MENU_RESTART_COMMAND);
    menu_preview(menu, font, surface, directory, "menu-restart-1to1-preview");
    command(menu, OVERLAY_MENU_CANCEL);
    command(menu, external ? OVERLAY_MENU_PREVIOUS_TAB : OVERLAY_MENU_NEXT_TAB);
    menu_preview(menu, font, surface, directory, "menu-controls-1to1-preview");
    command(menu, OVERLAY_MENU_CONFIRM);
    menu_preview(menu, font, surface, directory, "menu-bindings-1to1-preview");
    overlay_settings_menu_destroy(menu);
    free(external);

    menu = new_menu(catalog, sizeof(catalog) - 1, OVERLAY_MENU_FAILURE_NONE);
    RegistryKey machine;
    RegistryStore *store = attach_registry(menu, &machine);
    const uint8_t sample[] = {1, 0, 0, 0};
    const char example[] = "Example";
    assert(registry_set_value(store, machine, (RegistryName){example, sizeof(example) - 1, REGISTRY_UTF8},
                              REGISTRY_REG_DWORD, sample, sizeof(sample)) == RUNTIME_STATUS_OK);
    enter_registry(menu);
    menu_preview(menu, font, surface, directory, "menu-registry-1to1-preview");
    command(menu, OVERLAY_MENU_EDIT_COMMAND);
    menu_preview(menu, font, surface, directory, "menu-registry-editor-1to1-preview");
    overlay_settings_menu_destroy(menu);
    registry_store_release(store);

    OverlayHudMetrics metrics = hud_metrics;
    const char *const names[] = {"hud-off", "hud-fps", "hud-compact", "hud-full"};
    for (unsigned mode = OVERLAY_HUD_OFF; mode <= OVERLAY_HUD_FULL; ++mode) {
        clear(surface);
        assert(overlay_surface_fill_rect(&surface, (OverlayRect){0, 0, UI_WIDTH, UI_HEIGHT},
                                         (OverlayColor){35, 38, 45, 255}) == RUNTIME_STATUS_OK);
        metrics.mode = (OverlayHudMode)mode;
        assert(overlay_render_hud_metrics(&surface, font, &metrics) == RUNTIME_STATUS_OK);
        save_preview(directory, names[mode], &surface);
    }
    assert(overlay_surface_fill_rect(&surface, (OverlayRect){0, 0, UI_WIDTH, UI_HEIGHT},
                                     (OverlayColor){35, 38, 45, 255}) == RUNTIME_STATUS_OK);
    assert(overlay_render_keyboard(&surface, font, &keyboard_state) == RUNTIME_STATUS_OK);
    save_preview(directory, "osk-1to1-preview", &surface);
    free(surface.pixels);
    overlay_font_destroy(font);
    return 0;
}
#else
int render_console_previews(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    fputs("Console previews require PNG and config support.\n", stderr);
    return 1;
}
#endif
