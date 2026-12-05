#include "display_settings_abi.h"

#include "windowing.h"

#if CARAFE_ENABLE_CONFIG
#include "../frontend_settings.h"
#include "logging.h"

#include <stdatomic.h>

extern void wine_nx_graphics_configure(int frame_limit, int vsync);
extern void wine_nx_upscaling_configure(int mode, float sharpness);
extern void wine_nx_fb_present(void);

static _Atomic(const char *) configured_locale;

static RuntimeStatus apply_display_settings(RuntimeContext *runtime, const CarafeConfigGraphics *graphics,
                                             const WindowingPadProfile *profile)
{
    wine_nx_graphics_configure((int)graphics->frame_rate_limit, graphics->vsync);
    wine_nx_upscaling_configure(graphics->upscaling, graphics->sharpness_percent / (float)CARAFE_CONFIG_MAX_PERCENT);
    RuntimeStatus status = graphics_compositor_set_vsync(runtime, graphics->vsync);
    return status == RUNTIME_STATUS_OK ? windowing_set_pad_profile(runtime, profile) : status;
}
#endif

#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
#include "overlay.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch/arm/counter.h>

enum { SETTINGS_HUD_INTERVAL_NS = 1000000000, SETTINGS_HUD_TEXT_CAPACITY = 144 };
#define SETTINGS_MENU_CHORD (WINDOWING_SWITCH_PLUS | WINDOWING_SWITCH_MINUS | WINDOWING_SWITCH_L | WINDOWING_SWITCH_R)

static pthread_mutex_t settings_lock = PTHREAD_MUTEX_INITIALIZER;
static CarafeConfig *current_settings;
static OverlaySettingsMenu *settings_menu;
static OverlayFont *settings_font;
static uint64_t previous_buttons;
static bool consume_until_release;
static bool apply_pending, redraw_pending;
static uint64_t hud_started;
static unsigned int frame_count, frames_per_second;
static atomic_uint settings_generation;
static atomic_bool settings_visible;
static atomic_bool hud_enabled;

static void report_settings_error(RuntimeContext *runtime, RuntimeStatus status, const char *description)
{
    if (status != RUNTIME_STATUS_OK)
        (void)logging_write(runtime, description);
}

static void unlock_settings(void)
{
    if (pthread_mutex_unlock(&settings_lock))
        abort();
}

static void redraw_settings(void)
{
    atomic_store_explicit(&settings_visible, settings_menu || atomic_load_explicit(&hud_enabled, memory_order_relaxed),
                          memory_order_release);
    atomic_fetch_add_explicit(&settings_generation, 1, memory_order_relaxed);
    redraw_pending = true;
}

static void close_settings(void)
{
    overlay_settings_menu_destroy(settings_menu);
    settings_menu = NULL;
    consume_until_release = true;
}

static void navigate_settings(RuntimeContext *runtime, uint64_t pressed)
{
    static const struct { uint64_t button; OverlayMenuCommand command; } actions[] = {
        {WINDOWING_SWITCH_B, OVERLAY_MENU_CANCEL}, {WINDOWING_SWITCH_UP, OVERLAY_MENU_UP},
        {WINDOWING_SWITCH_DOWN, OVERLAY_MENU_DOWN}, {WINDOWING_SWITCH_LEFT, OVERLAY_MENU_PREVIOUS_VALUE},
        {WINDOWING_SWITCH_RIGHT, OVERLAY_MENU_NEXT_VALUE}, {WINDOWING_SWITCH_A, OVERLAY_MENU_CONFIRM}
    };
    for (size_t index = 0; index < sizeof(actions) / sizeof(*actions); ++index) {
        if (!(pressed & actions[index].button))
            continue;
        OverlayMenuAction action;
        RuntimeStatus status = overlay_settings_menu_input(settings_menu, actions[index].command, &action);
        if (status == RUNTIME_STATUS_OK && action == OVERLAY_MENU_APPLY) {
            const CarafeConfig *staged = overlay_settings_menu_config(settings_menu);
            status = config_save(NULL, staged);
            if (status == RUNTIME_STATUS_OK) {
                *current_settings = *staged;
                atomic_store_explicit(&hud_enabled, staged->graphics.hud != CARAFE_CONFIG_HUD_OFF,
                                      memory_order_relaxed);
                frame_count = frames_per_second = 0;
                hud_started = 0;
                apply_pending = true;
                close_settings();
            }
        } else if (status == RUNTIME_STATUS_OK && action == OVERLAY_MENU_DISCARD) {
            close_settings();
        }
        report_settings_error(runtime, status, "wine_bridge: settings menu change failed");
        redraw_settings();
        return;
    }
}

static bool settings_capture(void *context, const WindowingSwitchPad *pad)
{
    if (pthread_mutex_lock(&settings_lock))
        return false;
    RuntimeContext *runtime = context;
    uint64_t held = pad->connected ? pad->buttons : 0;
    uint64_t pressed = held & ~previous_buttons;
    bool toggle = (held & SETTINGS_MENU_CHORD) == SETTINGS_MENU_CHORD &&
                  (previous_buttons & SETTINGS_MENU_CHORD) != SETTINGS_MENU_CHORD;
    previous_buttons = held;
    if (toggle && current_settings && !overlay_loading_active(runtime)) {
        if (settings_menu)
            close_settings();
        else {
            RuntimeStatus status = overlay_settings_menu_create(current_settings, &settings_menu);
            report_settings_error(runtime, status, "wine_bridge: could not open settings menu");
        }
        redraw_settings();
    } else if (settings_menu && pressed) {
        navigate_settings(runtime, pressed);
    }
    if (!held)
        consume_until_release = false;
    bool capture = settings_menu || consume_until_release;
    unlock_settings();
    return capture;
}
#endif

RuntimeStatus wine_bridge_display_settings_start(RuntimeContext *runtime, const CarafeConfig *config)
{
#if CARAFE_ENABLE_CONFIG
    if (!config)
        return RUNTIME_STATUS_OK;
    WindowingPadProfile profile;
    RuntimeStatus status = wine_frontend_pad_profile(&config->input, &profile);
    if (status == RUNTIME_STATUS_OK)
        status = apply_display_settings(runtime, &config->graphics, &profile);
    if (status != RUNTIME_STATUS_OK)
        return status;
    atomic_store_explicit(&configured_locale, wine_frontend_locale(config->language), memory_order_release);
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    current_settings = malloc(sizeof(*current_settings));
    if (!current_settings)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    *current_settings = *config;
    status = overlay_font_load(NULL, &settings_font);
    if (status != RUNTIME_STATUS_NOT_SUPPORTED && status != RUNTIME_STATUS_NOT_FOUND)
        report_settings_error(runtime, status, "wine_bridge: could not load settings font");
    atomic_store_explicit(&hud_enabled, config->graphics.hud != CARAFE_CONFIG_HUD_OFF, memory_order_relaxed);
    redraw_settings();
    return windowing_capture_pad(runtime, settings_capture, runtime);
#else
    return status;
#endif
#else
    (void)runtime;
    (void)config;
    return RUNTIME_STATUS_OK;
#endif
}

void wine_bridge_display_settings_stop(RuntimeContext *runtime)
{
#if CARAFE_ENABLE_CONFIG
    atomic_store_explicit(&configured_locale, NULL, memory_order_release);
#endif
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    report_settings_error(runtime, windowing_capture_pad(runtime, NULL, NULL),
                          "wine_bridge: could not release settings input capture");
    if (pthread_mutex_lock(&settings_lock))
        return;
    close_settings();
    free(current_settings);
    current_settings = NULL;
    overlay_font_destroy(settings_font);
    settings_font = NULL;
    atomic_store_explicit(&hud_enabled, false, memory_order_relaxed);
    atomic_store_explicit(&settings_visible, false, memory_order_release);
    previous_buttons = 0;
    consume_until_release = apply_pending = redraw_pending = false;
    unlock_settings();
#else
    (void)runtime;
#endif
}

void wine_bridge_display_settings_poll(RuntimeContext *runtime)
{
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    if (pthread_mutex_lock(&settings_lock))
        return;
    bool redraw = redraw_pending;
    bool apply = apply_pending && current_settings;
    CarafeConfigGraphics graphics;
    WindowingPadProfile input;
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (apply) {
        graphics = current_settings->graphics;
        status = wine_frontend_pad_profile(&current_settings->input, &input);
    }
    apply_pending = redraw_pending = false;
    unlock_settings();
    if (apply) {
        if (status == RUNTIME_STATUS_OK)
            status = apply_display_settings(runtime, &graphics, &input);
        report_settings_error(runtime, status, "wine_bridge: live settings update failed");
    }
    if (redraw)
        wine_nx_fb_present();
#else
    (void)runtime;
#endif
}

void wine_bridge_display_settings_record_frame(void)
{
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    if (!atomic_load_explicit(&hud_enabled, memory_order_relaxed) || pthread_mutex_lock(&settings_lock))
        return;
    uint64_t now = armGetSystemTick();
    if (!hud_started)
        hud_started = now;
    else {
        ++frame_count;
        uint64_t elapsed = armTicksToNs(now - hud_started);
        if (elapsed >= SETTINGS_HUD_INTERVAL_NS) {
            frames_per_second = (unsigned int)((uint64_t)frame_count * SETTINGS_HUD_INTERVAL_NS / elapsed);
            frame_count = 0;
            hud_started = now;
            atomic_fetch_add_explicit(&settings_generation, 1, memory_order_relaxed);
        }
    }
    unlock_settings();
#endif
}

uint32_t wine_bridge_display_settings_generation(void)
{
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    if (atomic_load_explicit(&settings_visible, memory_order_acquire)) {
        const uint32_t settings_namespace = UINT32_C(1) << 31;
        return settings_namespace | atomic_load_explicit(&settings_generation, memory_order_relaxed);
    }
#endif
    return 0;
}

bool wine_bridge_display_settings_draw(const GraphicsFramebuffer *frame)
{
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    if (!wine_bridge_display_settings_generation() || pthread_mutex_lock(&settings_lock))
        return false;
    size_t stride = frame->stride_pixels * sizeof(*frame->pixels);
    OverlaySurface surface = {(uint8_t *)frame->pixels, (int32_t)frame->width, (int32_t)frame->height,
                              stride, stride * frame->height};
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (settings_menu)
        status = overlay_settings_menu_render(settings_menu, settings_font, &surface);
    else if (current_settings && current_settings->graphics.hud != CARAFE_CONFIG_HUD_OFF) {
        char metrics[SETTINGS_HUD_TEXT_CAPACITY];
        if (current_settings->graphics.hud == CARAFE_CONFIG_HUD_FPS)
            snprintf(metrics, sizeof(metrics), "%u FPS", frames_per_second);
        else
            snprintf(metrics, sizeof(metrics), "%u FPS\n%ux%u\nVSync %s", frames_per_second,
                     frame->width, frame->height, current_settings->graphics.vsync ? "on" : "off");
        status = overlay_render_hud(&surface, settings_font, metrics);
    }
    unlock_settings();
    return status == RUNTIME_STATUS_OK;
#else
    (void)frame;
    return false;
#endif
}

const char *wine_bridge_display_settings_locale(void)
{
#if CARAFE_ENABLE_CONFIG
    return atomic_load_explicit(&configured_locale, memory_order_acquire);
#else
    return NULL;
#endif
}
