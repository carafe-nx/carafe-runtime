#include "display_settings_abi.h"
#include "display_relaunch_abi.h"

#include "windowing.h"
#include "registry.h"

#if CARAFE_ENABLE_OVERLAY
#include "logging.h"
#include <switch/services/applet.h>
#endif

#if CARAFE_ENABLE_CONFIG
#include "../frontend_settings.h"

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

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch/arm/counter.h>
#include <switch/services/hid.h>

enum { SETTINGS_HUD_INTERVAL_NS = 1000000000, SETTINGS_HUD_SAMPLE_CAPACITY = 120,
       SETTINGS_NANOSECONDS_PER_MICROSECOND = 1000, SETTINGS_FPS_TENTHS = 10,
       SETTINGS_CATALOG_LIMIT = 1024 * 1024, SETTINGS_TRIAL_SECONDS = 300 };
#define SETTINGS_OSK_CHORD (WINDOWING_SWITCH_MINUS | WINDOWING_SWITCH_STICK_RIGHT)
#define SETTINGS_MENU_CHORD (WINDOWING_SWITCH_PLUS | WINDOWING_SWITCH_MINUS | WINDOWING_SWITCH_L | WINDOWING_SWITCH_R)

static pthread_mutex_t settings_lock = PTHREAD_MUTEX_INITIALIZER;
static CarafeConfig *current_settings;
static CarafeConfig *startup_settings_base;
static RuntimeStatus startup_settings_base_status;
static OverlaySettingsMenu *settings_menu;
static OverlaySettingsMenu *deferred_settings_menu;
static OverlayFont *settings_font;
static uint64_t previous_buttons;
static bool consume_until_release;
static bool redraw_pending, osk_pending, touching, menu_open_pending;
static OverlayMenuAction pending_action;
static RegistryStore *settings_registry;
static RegistryKey settings_machine_key, settings_user_key;
static bool dxvk_hud_configured;
static uint64_t hud_started, last_frame;
static uint32_t frame_count, fps_tenths, frame_times_us[SETTINGS_HUD_SAMPLE_CAPACITY];
static size_t frame_time_count, frame_time_position;
static atomic_bool dxvk_hud_visible, menu_visible;
static bool vulkan_presenting;
static atomic_uint settings_generation;
static atomic_bool settings_visible;
static atomic_bool hud_enabled;
static bool healthy_launch_recorded;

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
    atomic_store_explicit(&menu_visible, settings_menu != NULL, memory_order_release);
    atomic_store_explicit(&settings_visible, settings_menu || atomic_load_explicit(&hud_enabled, memory_order_relaxed),
                          memory_order_release);
    atomic_fetch_add_explicit(&settings_generation, 1, memory_order_relaxed);
    redraw_pending = true;
}

static void close_settings(void)
{
    overlay_settings_menu_destroy(settings_menu);
    settings_menu = NULL;
    overlay_settings_menu_destroy(deferred_settings_menu);
    deferred_settings_menu = NULL;
    settings_machine_key = settings_user_key = 0;
    touching = false;
    consume_until_release = true;
}

static RuntimeStatus read_settings_catalog(char **out_text, size_t *out_size)
{
    FILE *file = fopen("romfs:/carafe/menu.txt", "rb");
    if (!file)
        return errno == ENOENT ? RUNTIME_STATUS_NOT_FOUND : RUNTIME_STATUS_IO_ERROR;
    RuntimeStatus status = RUNTIME_STATUS_IO_ERROR;
    char *text = NULL;
    if (!fseek(file, 0, SEEK_END)) {
        long size = ftell(file);
        if (size > 0 && size <= SETTINGS_CATALOG_LIMIT && !fseek(file, 0, SEEK_SET)) {
            text = malloc((size_t)size);
            if (!text)
                status = RUNTIME_STATUS_OUT_OF_MEMORY;
            else if (fread(text, 1, (size_t)size, file) == (size_t)size) {
                *out_size = (size_t)size;
                status = RUNTIME_STATUS_OK;
            }
        }
    }
    if (fclose(file) && status == RUNTIME_STATUS_OK)
        status = RUNTIME_STATUS_IO_ERROR;
    if (status == RUNTIME_STATUS_OK)
        *out_text = text;
    else
        free(text);
    return status;
}

static RuntimeStatus open_registry_root(const char *path, RegistryKeyInfo *out_key)
{
    return registry_open_key(settings_registry, 0, (RegistryName){path, strlen(path), REGISTRY_UTF8}, 0, out_key);
}

static RuntimeStatus attach_settings_registry(void)
{
    if (!settings_registry)
        return RUNTIME_STATUS_OK;
    RegistryKeyInfo machine, user;
    RuntimeStatus status = open_registry_root("\\Registry\\Machine", &machine);
    if (status == RUNTIME_STATUS_OK)
        status = open_registry_root("\\Registry\\User\\S-1-5-21-0-0-0-1000", &user);
    if (status == RUNTIME_STATUS_OK)
        status = overlay_settings_menu_attach_registry(settings_menu, settings_registry, machine.key, user.key);
    if (status == RUNTIME_STATUS_OK) {
        settings_machine_key = machine.key;
        settings_user_key = user.key;
    }
    return status;
}

static RuntimeStatus open_settings(OverlayMenuFailure failure)
{
    if (!current_settings || settings_menu)
        return RUNTIME_STATUS_NOT_FOUND;
    if (deferred_settings_menu) {
        if (failure == OVERLAY_MENU_FAILURE_NONE) {
            settings_menu = deferred_settings_menu;
            deferred_settings_menu = NULL;
            return RUNTIME_STATUS_OK;
        }
        close_settings();
    }
    char *catalog = NULL;
    size_t length = 0;
    RuntimeStatus status = read_settings_catalog(&catalog, &length);
    if (status == RUNTIME_STATUS_NOT_FOUND)
        return overlay_settings_menu_create(current_settings, &settings_menu);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = startup_settings_base_status;
    if (status == RUNTIME_STATUS_OK)
        status = overlay_settings_menu_create_catalog(startup_settings_base, current_settings, catalog, length,
                                                      failure, &settings_menu);
    free(catalog);
    if (status == RUNTIME_STATUS_OK) {
        status = attach_settings_registry();
        if (status != RUNTIME_STATUS_OK) {
            if (status == RUNTIME_STATUS_NOT_FOUND || status == RUNTIME_STATUS_NOT_SUPPORTED)
                return RUNTIME_STATUS_OK;
            close_settings();
        }
    }
    return status;
}

static unsigned overlay_pad_buttons(uint64_t held)
{
    static const struct { uint64_t source; unsigned target; } buttons[] = {
        {WINDOWING_SWITCH_UP, OVERLAY_MENU_PAD_UP}, {WINDOWING_SWITCH_DOWN, OVERLAY_MENU_PAD_DOWN},
        {WINDOWING_SWITCH_LEFT, OVERLAY_MENU_PAD_LEFT}, {WINDOWING_SWITCH_RIGHT, OVERLAY_MENU_PAD_RIGHT},
        {WINDOWING_SWITCH_A, OVERLAY_MENU_PAD_A}, {WINDOWING_SWITCH_B, OVERLAY_MENU_PAD_B},
        {WINDOWING_SWITCH_X, OVERLAY_MENU_PAD_X}, {WINDOWING_SWITCH_Y, OVERLAY_MENU_PAD_Y},
        {WINDOWING_SWITCH_L, OVERLAY_MENU_PAD_L}, {WINDOWING_SWITCH_R, OVERLAY_MENU_PAD_R},
        {WINDOWING_SWITCH_PLUS, OVERLAY_MENU_PAD_PLUS}, {WINDOWING_SWITCH_MINUS, OVERLAY_MENU_PAD_MINUS}
    };
    unsigned mapped = 0;
    for (size_t index = 0; index < sizeof(buttons) / sizeof(*buttons); ++index)
        if (held & buttons[index].source)
            mapped |= buttons[index].target;
    return mapped;
}

static void navigate_settings(RuntimeContext *runtime, const WindowingSwitchPad *pad, uint64_t held)
{
    HidTouchScreenState touch = {0};
    bool down = hidGetTouchScreenStates(&touch, 1) != 0 && touch.count > 0;
    bool pressed_touch = down && !touching;
    touching = down;
    OverlayMenuAction action;
    if (pressed_touch) {
        RuntimeStatus touch_status = overlay_settings_menu_touch(settings_menu, touch.touches[0].x,
                                                                touch.touches[0].y, &action);
        if (touch_status == RUNTIME_STATUS_OK) {
            pending_action = action;
            redraw_settings();
            return;
        }
        if (touch_status != RUNTIME_STATUS_NOT_FOUND && touch_status != RUNTIME_STATUS_NOT_SUPPORTED)
            report_settings_error(runtime, touch_status, "wine_bridge: settings menu touch failed");
    }
    RuntimeStatus status = overlay_settings_menu_pad(settings_menu, overlay_pad_buttons(held),
        pad->left_x, pad->left_y, armTicksToNs(armGetSystemTick()), &action);
    if (status == RUNTIME_STATUS_NOT_SUPPORTED) {
        static const struct { uint64_t button; OverlayMenuCommand command; } actions[] = {
            {WINDOWING_SWITCH_B, OVERLAY_MENU_CANCEL}, {WINDOWING_SWITCH_UP, OVERLAY_MENU_UP},
            {WINDOWING_SWITCH_DOWN, OVERLAY_MENU_DOWN}, {WINDOWING_SWITCH_LEFT, OVERLAY_MENU_PREVIOUS_VALUE},
            {WINDOWING_SWITCH_RIGHT, OVERLAY_MENU_NEXT_VALUE}, {WINDOWING_SWITCH_A, OVERLAY_MENU_CONFIRM}
        };
        status = RUNTIME_STATUS_OK;
        for (size_t index = 0; index < sizeof(actions) / sizeof(*actions); ++index) {
            if ((held & ~previous_buttons) & actions[index].button) {
                status = overlay_settings_menu_input(settings_menu, actions[index].command, &action);
                break;
            }
        }
    }
    report_settings_error(runtime, status, "wine_bridge: settings menu input failed");
    if (status == RUNTIME_STATUS_OK && action != OVERLAY_MENU_CONTINUE)
        pending_action = action;
    if (held || pad->left_x || pad->left_y || down || pending_action != OVERLAY_MENU_CONTINUE)
        redraw_settings();
}

static bool chord_pressed(uint64_t held, uint64_t chord)
{
    return (held & chord) == chord && (previous_buttons & chord) != chord;
}

static bool settings_capture(void *context, const WindowingSwitchPad *pad)
{
    if (pthread_mutex_lock(&settings_lock))
        return false;
    RuntimeContext *runtime = context;
    uint64_t held = pad->connected ? pad->buttons : 0;
    if (!held)
        consume_until_release = false;
    if (chord_pressed(held, SETTINGS_MENU_CHORD) && current_settings && !overlay_loading_active(runtime)) {
        menu_open_pending = !settings_menu;
        if (settings_menu && pending_action == OVERLAY_MENU_CONTINUE)
            pending_action = OVERLAY_MENU_DISCARD;
        consume_until_release = true;
        redraw_settings();
    } else if (settings_menu && !consume_until_release && pending_action == OVERLAY_MENU_CONTINUE) {
        navigate_settings(runtime, pad, held);
    } else if (!settings_menu && !consume_until_release && chord_pressed(held, SETTINGS_OSK_CHORD) &&
               !overlay_loading_active(runtime)) {
        osk_pending = true;
        consume_until_release = true;
    }
    previous_buttons = held;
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
    startup_settings_base = malloc(sizeof(*startup_settings_base));
    startup_settings_base_status = startup_settings_base ? overlay_settings_load_startup_base(startup_settings_base) :
                                                           RUNTIME_STATUS_OUT_OF_MEMORY;
    const char *dxvk_hud = config_hud_expression(config->graphics.hud);
    for (size_t index = 0; index < config->environment_count; ++index)
        if (!strcmp(config->environment[index].name, "DXVK_HUD"))
            dxvk_hud = config->environment[index].value;
    dxvk_hud_configured = dxvk_hud && *dxvk_hud && strcmp(dxvk_hud, "0");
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
    free(startup_settings_base);
    startup_settings_base = NULL;
    overlay_font_destroy(settings_font);
    settings_font = NULL;
    atomic_store_explicit(&hud_enabled, false, memory_order_relaxed);
    atomic_store_explicit(&settings_visible, false, memory_order_release);
    atomic_store_explicit(&menu_visible, false, memory_order_release);
    atomic_store_explicit(&dxvk_hud_visible, false, memory_order_relaxed);
    vulkan_presenting = false;
    previous_buttons = 0;
    consume_until_release = redraw_pending = osk_pending = touching = menu_open_pending = false;
    pending_action = OVERLAY_MENU_CONTINUE;
    healthy_launch_recorded = false;
    settings_registry = NULL;
    unlock_settings();
#else
    (void)runtime;
#endif
}

#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
static void reset_hud_measurement(void)
{
    frame_count = fps_tenths = 0;
    hud_started = last_frame = 0;
    frame_time_count = frame_time_position = 0;
}

static RuntimeStatus save_menu_action(OverlayMenuAction action, WindowingPadProfile *input,
                                      CarafeConfigGraphics *graphics)
{
    const CarafeConfig *staged = overlay_settings_menu_config(settings_menu);
    CarafeConfig *live_candidate = NULL;
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (action == OVERLAY_MENU_LIVE_CHANGE) {
        live_candidate = malloc(sizeof(*live_candidate));
        if (!live_candidate)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        *live_candidate = *current_settings;
        status = overlay_settings_menu_merge_live(settings_menu, live_candidate);
        staged = live_candidate;
    }
    if (status == RUNTIME_STATUS_OK)
        status = wine_frontend_pad_profile(&staged->input, input);
    const bool trial_restart = action == OVERLAY_MENU_TRIAL_RESTART;
    const bool had_trial = current_settings->legacy_trial_pending;
    if (status == RUNTIME_STATUS_OK && trial_restart && settings_registry)
        status = registry_trial_snapshot(settings_registry);
    if (status == RUNTIME_STATUS_OK && trial_restart && !had_trial)
        status = config_save_trial_snapshot(current_settings);
    if (status == RUNTIME_STATUS_OK)
        status = config_save(NULL, staged);
    if (status == RUNTIME_STATUS_OK && action != OVERLAY_MENU_LIVE_CHANGE && settings_machine_key) {
        status = overlay_settings_menu_apply_registry(settings_menu);
        if (status == RUNTIME_STATUS_OK)
            status = registry_flush_key(settings_registry, settings_machine_key);
        if (status == RUNTIME_STATUS_OK)
            status = registry_flush_key(settings_registry, settings_user_key);
    }
    if (status != RUNTIME_STATUS_OK) {
        free(live_candidate);
        return status;
    }
    if (action == OVERLAY_MENU_RESTART && had_trial) {
        status = settings_registry ? registry_trial_commit(settings_registry) : RUNTIME_STATUS_OK;
        if (status == RUNTIME_STATUS_OK)
            status = config_clear_trial();
        if (status != RUNTIME_STATUS_OK) {
            free(live_candidate);
            return status;
        }
    }
    *current_settings = *staged;
    current_settings->legacy_trial_pending = trial_restart || (had_trial && action != OVERLAY_MENU_RESTART);
    if (trial_restart)
        healthy_launch_recorded = true;
    *graphics = staged->graphics;
    if (atomic_exchange_explicit(&hud_enabled, staged->graphics.hud != CARAFE_CONFIG_HUD_OFF, memory_order_relaxed)
        != (staged->graphics.hud != CARAFE_CONFIG_HUD_OFF))
        reset_hud_measurement();
    free(live_candidate);
    if (action != OVERLAY_MENU_LIVE_CHANGE)
        close_settings();
    redraw_settings();
    return RUNTIME_STATUS_OK;
}

static void record_healthy_launch(RuntimeContext *runtime)
{
    if (!current_settings || !settings_registry || healthy_launch_recorded ||
        wine_bridge_display_elapsed_seconds() < SETTINGS_TRIAL_SECONDS)
        return;
    if (current_settings->legacy_trial_pending) {
        RuntimeStatus status = registry_trial_commit(settings_registry);
        if (status == RUNTIME_STATUS_OK)
            status = config_clear_trial();
        report_settings_error(runtime, status, "wine_bridge: could not keep stable trial settings");
        if (status == RUNTIME_STATUS_OK)
            current_settings->legacy_trial_pending = false;
    }
    healthy_launch_recorded = true;
    if (current_settings->legacy_failure_count) {
        RuntimeStatus status = config_clear_failures();
        report_settings_error(runtime, status, "wine_bridge: could not clear consecutive failures");
        if (status == RUNTIME_STATUS_OK)
            current_settings->legacy_failure_count = 0;
    }
}

static RuntimeStatus toggle_keyboard(RuntimeContext *runtime)
{
    WindowingOskState state;
    RuntimeStatus status = windowing_get_osk(runtime, &state);
    return status == RUNTIME_STATUS_OK ? windowing_set_osk(runtime, !state.visible) : status;
}
#endif

void wine_bridge_display_settings_poll(RuntimeContext *runtime)
{
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    if (pthread_mutex_lock(&settings_lock))
        return;
    record_healthy_launch(runtime);
    bool opened_menu = false;
    if (menu_open_pending) {
        RuntimeStatus opened = open_settings(OVERLAY_MENU_FAILURE_NONE);
        opened_menu = opened == RUNTIME_STATUS_OK;
        report_settings_error(runtime, opened, "wine_bridge: could not open settings menu");
        redraw_settings();
    }
    OverlayMenuAction action = settings_menu ? pending_action : OVERLAY_MENU_CONTINUE;
    CarafeConfigGraphics graphics = {0};
    WindowingPadProfile input = {0};
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (action == OVERLAY_MENU_DISCARD) {
        close_settings();
        redraw_settings();
    } else if (action == OVERLAY_MENU_DEFER) {
        deferred_settings_menu = settings_menu;
        settings_menu = NULL;
        touching = false;
        consume_until_release = true;
        redraw_settings();
    } else if (action != OVERLAY_MENU_CONTINUE) {
        status = save_menu_action(action, &input, &graphics);
    }
    bool redraw = redraw_pending;
    bool toggle_osk = osk_pending;
    pending_action = OVERLAY_MENU_CONTINUE;
    redraw_pending = osk_pending = menu_open_pending = false;
    unlock_settings();
    if (opened_menu)
        report_settings_error(runtime, windowing_set_osk(runtime, false), "wine_bridge: could not hide keyboard");
    if (toggle_osk && !opened_menu) {
        report_settings_error(runtime, toggle_keyboard(runtime), "wine_bridge: keyboard toggle failed");
        redraw = true;
    }
    if (action != OVERLAY_MENU_CONTINUE && action != OVERLAY_MENU_DISCARD && action != OVERLAY_MENU_DEFER) {
        if (status == RUNTIME_STATUS_OK) {
            if (action == OVERLAY_MENU_RESTART)
                status = wine_bridge_display_restart(runtime);
            else if (action == OVERLAY_MENU_TRIAL_RESTART)
                status = wine_bridge_display_trial_restart(runtime);
            else
                status = apply_display_settings(runtime, &graphics, &input);
        }
        report_settings_error(runtime, status, "wine_bridge: settings action failed");
    }
    if (redraw)
        wine_nx_fb_present();
#else
    (void)runtime;
#endif
}

void wine_bridge_display_settings_set_registry(RegistryStore *store)
{
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    if (pthread_mutex_lock(&settings_lock))
        abort();
    settings_registry = store;
    unlock_settings();
#else
    (void)store;
#endif
}

RuntimeStatus wine_bridge_display_finish_registry_trial(bool revert)
{
    RegistryStore *store = NULL;
    RuntimeStatus status = RUNTIME_STATUS_OK;
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    if (pthread_mutex_lock(&settings_lock))
        return RUNTIME_STATUS_IO_ERROR;
    store = settings_registry;
    if (store) {
        status = revert ? registry_trial_rollback(store) : registry_trial_commit(store);
        unlock_settings();
        return status;
    }
    unlock_settings();
#endif
    status = registry_store_open_title(NULL, &store);
    if (status == RUNTIME_STATUS_OK)
        status = revert ? registry_trial_rollback(store) : registry_trial_commit(store);
    registry_store_release(store);
    return status;
}

void wine_bridge_display_settings_mark_failed(void)
{
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    if (pthread_mutex_lock(&settings_lock))
        abort();
    healthy_launch_recorded = true;
    unlock_settings();
#endif
}

bool wine_bridge_display_settings_error_menu(RuntimeContext *runtime, RuntimeStatus failure)
{
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    if (pthread_mutex_lock(&settings_lock))
        return false;
    OverlayMenuFailure kind = failure == RUNTIME_STATUS_OUT_OF_MEMORY ?
        OVERLAY_MENU_FAILURE_MEMORY : OVERLAY_MENU_FAILURE_CRASH;
    RuntimeStatus status = open_settings(kind);
    if (status == RUNTIME_STATUS_OK) {
        consume_until_release = true;
        redraw_settings();
    } else {
        report_settings_error(runtime, status, "wine_bridge: recovery settings menu unavailable");
    }
    unlock_settings();
    return status == RUNTIME_STATUS_OK;
#else
    (void)runtime;
    (void)failure;
    return false;
#endif
}

bool wine_bridge_display_settings_menu_visible(void)
{
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    return atomic_load_explicit(&menu_visible, memory_order_acquire);
#else
    return false;
#endif
}

RuntimeStatus wine_bridge_display_restart(RuntimeContext *runtime)
{
#if CARAFE_ENABLE_OVERLAY
    RuntimeStatus status = logging_flush(runtime);
    if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND)
        (void)logging_write(runtime, "wine_bridge: could not flush runtime log before restart");
    return R_SUCCEEDED(appletRestartProgram(NULL, 0)) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
#else
    (void)runtime;
    return RUNTIME_STATUS_NOT_SUPPORTED;
#endif
}

RuntimeStatus wine_bridge_display_trial_restart(RuntimeContext *runtime)
{
#if CARAFE_ENABLE_OVERLAY
    RuntimeStatus status = logging_flush(runtime);
    if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND)
        (void)logging_write(runtime, "wine_bridge: could not flush runtime log before trial restart");
    const WineDisplayRelaunch launch = {.magic = WINE_DISPLAY_RELAUNCH_MAGIC, .kind = WINE_DISPLAY_RELAUNCH_TRIAL};
    return R_SUCCEEDED(appletRestartProgram(&launch, sizeof(launch))) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
#else
    (void)runtime;
    return RUNTIME_STATUS_NOT_SUPPORTED;
#endif
}

static void record_frame(bool vulkan)
{
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    if (!atomic_load_explicit(&hud_enabled, memory_order_relaxed) || pthread_mutex_lock(&settings_lock))
        return;
    if (vulkan_presenting != vulkan) {
        vulkan_presenting = vulkan;
        atomic_store_explicit(&dxvk_hud_visible, dxvk_hud_configured && vulkan, memory_order_relaxed);
        reset_hud_measurement();
        atomic_fetch_add_explicit(&settings_generation, 1, memory_order_relaxed);
    }
    if (!dxvk_hud_configured || !vulkan) {
        uint64_t now = armGetSystemTick();
        if (!hud_started)
            hud_started = now;
        if (last_frame) {
            uint64_t elapsed_us = armTicksToNs(now - last_frame) / SETTINGS_NANOSECONDS_PER_MICROSECOND;
            frame_times_us[frame_time_position] = elapsed_us > UINT32_MAX ? UINT32_MAX : (uint32_t)elapsed_us;
            frame_time_position = (frame_time_position + 1) % SETTINGS_HUD_SAMPLE_CAPACITY;
            if (frame_time_count < SETTINGS_HUD_SAMPLE_CAPACITY)
                ++frame_time_count;
            ++frame_count;
            uint64_t elapsed = armTicksToNs(now - hud_started);
            if (elapsed >= SETTINGS_HUD_INTERVAL_NS) {
                fps_tenths = (uint32_t)((uint64_t)frame_count * SETTINGS_HUD_INTERVAL_NS * SETTINGS_FPS_TENTHS / elapsed);
                frame_count = 0;
                hud_started = now;
                atomic_fetch_add_explicit(&settings_generation, 1, memory_order_relaxed);
            }
        }
        last_frame = now;
    }
    unlock_settings();
#else
    (void)vulkan;
#endif
}

void wine_bridge_display_settings_record_frame(void)
{
    record_frame(false);
}

void wine_bridge_display_settings_record_vulkan_frame(void)
{
    record_frame(true);
}

uint32_t wine_bridge_display_settings_generation(void)
{
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    if (atomic_load_explicit(&settings_visible, memory_order_acquire) &&
        (!atomic_load_explicit(&dxvk_hud_visible, memory_order_relaxed) ||
         atomic_load_explicit(&menu_visible, memory_order_acquire))) {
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
    else if (current_settings && current_settings->graphics.hud != CARAFE_CONFIG_HUD_OFF &&
             !(dxvk_hud_configured && vulkan_presenting)) {
        static const OverlayHudMode modes[] = {
            [CARAFE_CONFIG_HUD_OFF] = OVERLAY_HUD_OFF, [CARAFE_CONFIG_HUD_FPS] = OVERLAY_HUD_FPS,
            [CARAFE_CONFIG_HUD_COMPACT] = OVERLAY_HUD_COMPACT, [CARAFE_CONFIG_HUD_FULL] = OVERLAY_HUD_FULL
        };
        uint32_t samples[SETTINGS_HUD_SAMPLE_CAPACITY];
        size_t first = (frame_time_position + SETTINGS_HUD_SAMPLE_CAPACITY - frame_time_count) %
            SETTINGS_HUD_SAMPLE_CAPACITY;
        for (size_t index = 0; index < frame_time_count; ++index)
            samples[index] = frame_times_us[(first + index) % SETTINGS_HUD_SAMPLE_CAPACITY];
        const OverlayHudMetrics metrics = {
            .mode = modes[current_settings->graphics.hud], .fps_tenths = fps_tenths, .api = vulkan_presenting ? "Vulkan" : NULL,
            .frame_times_us = samples, .frame_time_count = frame_time_count
        };
        status = overlay_render_hud_metrics(&surface, settings_font, &metrics);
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
