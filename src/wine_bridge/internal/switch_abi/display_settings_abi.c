#include "display_settings_abi.h"

#include "windowing.h"
#include "registry.h"

#if CARAFE_ENABLE_OVERLAY
#include "logging.h"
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
#include "../settings_chord.h"
#include "overlay.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch/arm/counter.h>
#include <switch/services/hid.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

enum { SETTINGS_HUD_INTERVAL_NS = 1000000000, SETTINGS_HUD_SAMPLE_CAPACITY = 120,
       SETTINGS_NANOSECONDS_PER_MICROSECOND = 1000, SETTINGS_FPS_TENTHS = 10,
       SETTINGS_CATALOG_LIMIT = 1024 * 1024, SETTINGS_TRIAL_SECONDS = 300 };
#define SETTINGS_OSK_CHORD (WINDOWING_SWITCH_MINUS | WINDOWING_SWITCH_STICK_RIGHT)

static pthread_mutex_t settings_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t settings_poll_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t picture_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t save_changed = PTHREAD_COND_INITIALIZER;
static pthread_t save_thread;
static CarafeConfig *pending_save;
static bool save_thread_started, save_in_progress, save_stopping;
static CarafeConfig *current_settings;
static CarafeConfig *startup_settings_base;
static RuntimeStatus startup_settings_base_status;
static OverlaySettingsMenu *settings_menu;
static OverlaySettingsMenu *deferred_settings_menu;
static OverlayFont *settings_font;
static uint64_t previous_buttons;
static SettingsChord menu_chord;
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
typedef struct SettingsInput {
    uint64_t held, pressed, time_ns;
    int16_t stick_x, stick_y;
    int touch_x, touch_y;
    bool touch_pressed;
} SettingsInput;

static SettingsInput *menu_inputs;
static size_t input_count, input_capacity;
static struct {
    uint32_t *pixels;
    uint32_t width, height, generation;
} settings_picture;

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

static void unlock_settings_poll(void)
{
    if (pthread_mutex_unlock(&settings_poll_lock))
        abort();
}

static void signal_save_change(void)
{
    if (pthread_cond_broadcast(&save_changed))
        abort();
}

static void wait_for_save_change(void)
{
    if (pthread_cond_wait(&save_changed, &settings_lock))
        abort();
}

static void *persist_live_settings(void *context)
{
    RuntimeContext *runtime = context;
    if (pthread_mutex_lock(&settings_lock))
        abort();
    for (;;) {
        while (!pending_save && !save_stopping)
            wait_for_save_change();
        if (!pending_save)
            break;
        CarafeConfig *candidate = pending_save;
        pending_save = NULL;
        save_in_progress = true;
        unlock_settings();
        RuntimeStatus status = config_stage_title_override(runtime, candidate, startup_settings_base);
        report_settings_error(runtime, status, "wine_bridge: could not persist live settings");
        free(candidate);
        if (pthread_mutex_lock(&settings_lock))
            abort();
        save_in_progress = false;
        signal_save_change();
    }
    unlock_settings();
    return NULL;
}

static void release_settings_picture(void)
{
    free(settings_picture.pixels);
    settings_picture.pixels = NULL;
    settings_picture.width = settings_picture.height = settings_picture.generation = 0;
}

static void redraw_settings(void)
{
    bool visible = settings_menu || atomic_load_explicit(&hud_enabled, memory_order_relaxed);
    if (!visible && pthread_mutex_trylock(&picture_lock) == 0) {
        release_settings_picture();
        if (pthread_mutex_unlock(&picture_lock))
            abort();
    }
    atomic_store_explicit(&menu_visible, settings_menu != NULL, memory_order_release);
    atomic_store_explicit(&settings_visible, visible, memory_order_release);
    atomic_fetch_add_explicit(&settings_generation, 1, memory_order_relaxed);
    redraw_pending = true;
}

static void close_settings(void)
{
    input_count = 0;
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

static RuntimeStatus capture_menu_input(const WindowingSwitchPad *pad, uint64_t held, uint64_t now_ns)
{
    HidTouchScreenState touch = {0};
    bool down = hidGetTouchScreenStates(&touch, 1) != 0 && touch.count > 0;
    bool pressed_touch = down && !touching;
    touching = down;
    SettingsInput sample = {.held = held, .pressed = held & ~previous_buttons, .time_ns = now_ns,
        .stick_x = pad->left_x, .stick_y = pad->left_y, .touch_pressed = pressed_touch};
    if (pressed_touch) {
        sample.touch_x = touch.touches[0].x;
        sample.touch_y = touch.touches[0].y;
    }
    if (input_count) {
        SettingsInput *last = &menu_inputs[input_count - 1];
        if (!sample.touch_pressed && last->held == held && last->stick_x == sample.stick_x &&
            last->stick_y == sample.stick_y) {
            last->time_ns = now_ns;
            return RUNTIME_STATUS_OK;
        }
    }
    if (input_count == input_capacity) {
        enum { INITIAL_INPUT_CAPACITY = 8 };
        if (input_capacity > SIZE_MAX / sizeof(*menu_inputs) / 2)
            return RUNTIME_STATUS_LIMIT_REACHED;
        size_t capacity = input_capacity ? input_capacity * 2 : INITIAL_INPUT_CAPACITY;
        SettingsInput *inputs = realloc(menu_inputs, capacity * sizeof(*inputs));
        if (!inputs)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        menu_inputs = inputs;
        input_capacity = capacity;
    }
    menu_inputs[input_count++] = sample;
    return RUNTIME_STATUS_OK;
}

static void navigate_settings(RuntimeContext *runtime, const SettingsInput *sample)
{
    uint32_t before = overlay_settings_menu_generation(settings_menu);
    OverlayMenuAction action = OVERLAY_MENU_CONTINUE;
    if (sample->touch_pressed) {
        RuntimeStatus touch_status = overlay_settings_menu_touch(settings_menu, sample->touch_x,
                                                                sample->touch_y, &action);
        if (touch_status != RUNTIME_STATUS_NOT_FOUND && touch_status != RUNTIME_STATUS_NOT_SUPPORTED) {
            report_settings_error(runtime, touch_status, "wine_bridge: settings menu touch failed");
            if (touch_status == RUNTIME_STATUS_OK)
                pending_action = action;
            if (overlay_settings_menu_generation(settings_menu) != before)
                redraw_settings();
            return;
        }
    }
    RuntimeStatus status = overlay_settings_menu_pad(settings_menu, overlay_pad_buttons(sample->held),
        sample->stick_x, sample->stick_y, sample->time_ns, &action);
    if (status == RUNTIME_STATUS_NOT_SUPPORTED) {
        static const struct { uint64_t button; OverlayMenuCommand command; } actions[] = {
            {WINDOWING_SWITCH_B, OVERLAY_MENU_CANCEL}, {WINDOWING_SWITCH_UP, OVERLAY_MENU_UP},
            {WINDOWING_SWITCH_DOWN, OVERLAY_MENU_DOWN}, {WINDOWING_SWITCH_LEFT, OVERLAY_MENU_PREVIOUS_VALUE},
            {WINDOWING_SWITCH_RIGHT, OVERLAY_MENU_NEXT_VALUE}, {WINDOWING_SWITCH_A, OVERLAY_MENU_CONFIRM}
        };
        status = RUNTIME_STATUS_OK;
        for (size_t index = 0; index < sizeof(actions) / sizeof(*actions); ++index) {
            if (sample->pressed & actions[index].button) {
                status = overlay_settings_menu_input(settings_menu, actions[index].command, &action);
                break;
            }
        }
    }
    report_settings_error(runtime, status, "wine_bridge: settings menu input failed");
    if (status == RUNTIME_STATUS_OK && action != OVERLAY_MENU_CONTINUE)
        pending_action = action;
    if (overlay_settings_menu_generation(settings_menu) != before)
        redraw_settings();
}

static bool chord_pressed(uint64_t held, uint64_t chord)
{
    return (held & chord) == chord && (previous_buttons & chord) != chord;
}

static bool settings_capture(void *context, WindowingSwitchPad *pad, uint64_t now_ns)
{
    if (pthread_mutex_lock(&settings_lock)) {
        pad->buttons &= ~(uint64_t)WINDOWING_SWITCH_PLUS;
        return false;
    }
    RuntimeContext *runtime = context;
    uint64_t held = pad->connected ? pad->buttons : 0;
    if (!held)
        consume_until_release = false;
    if (chord_pressed(held, SETTINGS_MENU_CHORD) && current_settings && !overlay_loading_active(runtime)) {
        menu_open_pending = !settings_menu;
        if (settings_menu && pending_action == OVERLAY_MENU_CONTINUE)
            pending_action = OVERLAY_MENU_DISCARD;
        consume_until_release = true;
    } else if (settings_menu && !consume_until_release && pending_action == OVERLAY_MENU_CONTINUE) {
        report_settings_error(runtime, capture_menu_input(pad, held, now_ns), "wine_bridge: settings input queue failed");
    } else if (!settings_menu && !consume_until_release && chord_pressed(held, SETTINGS_OSK_CHORD) &&
               !overlay_loading_active(runtime)) {
        osk_pending = true;
        consume_until_release = true;
    }
    previous_buttons = held;
    bool capture = settings_menu || consume_until_release;
    pad->buttons = wine_bridge_filter_menu_chord(&menu_chord, held, capture || !pad->connected, now_ns);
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
    startup_settings_base_status = startup_settings_base ? config_load_title_base(NULL, startup_settings_base) :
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
    if (pthread_mutex_lock(&picture_lock) || pthread_mutex_lock(&settings_poll_lock) ||
        pthread_mutex_lock(&settings_lock))
        abort();
    if (save_thread_started) {
        save_stopping = true;
        signal_save_change();
        unlock_settings();
        if (pthread_join(save_thread, NULL) || pthread_mutex_lock(&settings_lock))
            abort();
        save_thread_started = false;
    }
    save_stopping = false;
    close_settings();
    free(menu_inputs);
    menu_inputs = NULL;
    input_capacity = 0;
    release_settings_picture();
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
    menu_chord = (SettingsChord){0};
    consume_until_release = redraw_pending = osk_pending = touching = menu_open_pending = false;
    pending_action = OVERLAY_MENU_CONTINUE;
    healthy_launch_recorded = false;
    settings_registry = NULL;
    unlock_settings();
    unlock_settings_poll();
    if (pthread_mutex_unlock(&picture_lock))
        abort();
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

static void apply_saved_menu_settings(const CarafeConfig *saved, CarafeConfigGraphics *graphics)
{
    *graphics = saved->graphics;
    bool new_hud_enabled = saved->graphics.hud != CARAFE_CONFIG_HUD_OFF;
    if (atomic_exchange_explicit(&hud_enabled, new_hud_enabled, memory_order_relaxed) != new_hud_enabled)
        reset_hud_measurement();
}

static RuntimeStatus save_live_menu_action(RuntimeContext *runtime, WindowingPadProfile *input,
                                          CarafeConfigGraphics *graphics)
{
    if (startup_settings_base_status != RUNTIME_STATUS_OK)
        return startup_settings_base_status;
    CarafeConfig *candidate = malloc(sizeof(*candidate));
    if (!candidate)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    *candidate = *current_settings;
    RuntimeStatus status = overlay_settings_menu_merge_live(settings_menu, candidate);
    if (status == RUNTIME_STATUS_OK)
        status = wine_frontend_pad_profile(&candidate->input, input);
    if (status == RUNTIME_STATUS_OK && !save_thread_started) {
        if (pthread_create(&save_thread, NULL, persist_live_settings, runtime))
            status = RUNTIME_STATUS_INTERNAL_ERROR;
        else
            save_thread_started = true;
    }
    if (status == RUNTIME_STATUS_OK) {
        *current_settings = *candidate;
        apply_saved_menu_settings(candidate, graphics);
        free(pending_save);
        pending_save = candidate;
        signal_save_change();
    } else
        free(candidate);
    return status;
}

static RuntimeStatus save_menu_action(OverlayMenuAction action, WindowingPadProfile *input,
                                      CarafeConfigGraphics *graphics)
{
    while (pending_save || save_in_progress)
        wait_for_save_change();
    if (save_stopping)
        return RUNTIME_STATUS_BUSY;
    const CarafeConfig *staged = overlay_settings_menu_config(settings_menu);
    RuntimeStatus status = wine_frontend_pad_profile(&staged->input, input);
    const bool trial_restart = action == OVERLAY_MENU_TRIAL_RESTART;
    const bool had_trial = current_settings->legacy_trial_pending;
    if (status == RUNTIME_STATUS_OK && trial_restart && settings_registry)
        status = registry_trial_snapshot(settings_registry);
    if (status == RUNTIME_STATUS_OK && trial_restart && !had_trial)
        status = config_save_trial_snapshot(current_settings);
    if (status == RUNTIME_STATUS_OK)
        status = config_save(NULL, staged);
    if (status == RUNTIME_STATUS_OK && settings_machine_key) {
        status = overlay_settings_menu_apply_registry(settings_menu);
        if (status == RUNTIME_STATUS_OK)
            status = registry_flush_key(settings_registry, settings_machine_key);
        if (status == RUNTIME_STATUS_OK)
            status = registry_flush_key(settings_registry, settings_user_key);
    }
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (action == OVERLAY_MENU_RESTART && had_trial) {
        status = settings_registry ? registry_trial_commit(settings_registry) : RUNTIME_STATUS_OK;
        if (status == RUNTIME_STATUS_OK)
            status = config_clear_trial();
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    *current_settings = *staged;
    current_settings->legacy_trial_pending = trial_restart || (had_trial && action != OVERLAY_MENU_RESTART);
    if (trial_restart)
        healthy_launch_recorded = true;
    apply_saved_menu_settings(staged, graphics);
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

void wine_bridge_quiesce_live_settings(void)
{
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    if (pthread_mutex_lock(&settings_lock))
        abort();
    save_stopping = true;
    signal_save_change();
    while (pending_save || save_in_progress)
        wait_for_save_change();
    unlock_settings();
#endif
}

void wine_bridge_display_settings_poll(RuntimeContext *runtime)
{
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    if (pthread_mutex_trylock(&settings_poll_lock))
        return;
    if (pthread_mutex_lock(&settings_lock)) {
        unlock_settings_poll();
        return;
    }
    if (save_stopping) {
        unlock_settings();
        unlock_settings_poll();
        return;
    }
    record_healthy_launch(runtime);
    bool opened_menu = false;
    if (menu_open_pending) {
        RuntimeStatus opened = open_settings(OVERLAY_MENU_FAILURE_NONE);
        opened_menu = opened == RUNTIME_STATUS_OK;
        report_settings_error(runtime, opened, "wine_bridge: could not open settings menu");
        if (opened_menu)
            redraw_settings();
    }
    size_t consumed = 0;
    while (settings_menu && consumed < input_count && pending_action == OVERLAY_MENU_CONTINUE)
        navigate_settings(runtime, &menu_inputs[consumed++]);
    if (consumed) {
        input_count -= consumed;
        memmove(menu_inputs, menu_inputs + consumed, input_count * sizeof(*menu_inputs));
    }
    OverlayMenuAction action = settings_menu ? pending_action : OVERLAY_MENU_CONTINUE;
    CarafeConfigGraphics graphics = {0};
    WindowingPadProfile input = {0};
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (action == OVERLAY_MENU_DISCARD) {
        close_settings();
        redraw_settings();
    } else if (action == OVERLAY_MENU_DEFER) {
        input_count = 0;
        deferred_settings_menu = settings_menu;
        settings_menu = NULL;
        touching = false;
        consume_until_release = true;
        redraw_settings();
    } else if (action == OVERLAY_MENU_LIVE_CHANGE) {
        status = save_live_menu_action(runtime, &input, &graphics);
    } else if (action != OVERLAY_MENU_CONTINUE) {
        status = save_menu_action(action, &input, &graphics);
    }
    bool redraw = redraw_pending;
    bool toggle_osk = osk_pending;
    pending_action = OVERLAY_MENU_CONTINUE;
    redraw_pending = osk_pending = menu_open_pending = false;
    unlock_settings();
    unlock_settings_poll();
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
    if (pthread_mutex_lock(&settings_poll_lock))
        return false;
    if (pthread_mutex_lock(&settings_lock))
        abort();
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
    unlock_settings_poll();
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

static void record_frame(bool vulkan)
{
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    if (!atomic_load_explicit(&hud_enabled, memory_order_relaxed) || pthread_mutex_lock(&settings_lock))
        return;
    if (vulkan_presenting != vulkan) {
        vulkan_presenting = vulkan;
        atomic_store_explicit(&dxvk_hud_visible, dxvk_hud_configured && vulkan, memory_order_relaxed);
        reset_hud_measurement();
        if (!settings_menu)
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
                if (!settings_menu)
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

#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
static RuntimeStatus draw_settings(const GraphicsFramebuffer *frame)
{
    size_t stride = frame->stride_pixels * sizeof(*frame->pixels);
    OverlaySurface surface = {(uint8_t *)frame->pixels, (int32_t)frame->width, (int32_t)frame->height,
                              stride, stride * frame->height};
    if (settings_menu)
        return overlay_settings_menu_render(settings_menu, settings_font, &surface);
    if (pthread_mutex_lock(&settings_lock))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    if (!current_settings || current_settings->graphics.hud == CARAFE_CONFIG_HUD_OFF ||
        (dxvk_hud_configured && vulkan_presenting)) {
        unlock_settings();
        return RUNTIME_STATUS_NOT_FOUND;
    }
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
    unlock_settings();
    return overlay_render_hud_metrics(&surface, settings_font, &metrics);
}

static RuntimeStatus render_settings_picture(uint32_t width, uint32_t height, uint32_t generation)
{
    if (settings_picture.width != width || settings_picture.height != height) {
        uint32_t *pixels = realloc(settings_picture.pixels, (size_t)width * height * sizeof(*pixels));
        if (!pixels)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        settings_picture.pixels = pixels;
        settings_picture.width = width;
        settings_picture.height = height;
        settings_picture.generation = 0;
    }
    if (settings_picture.generation == generation)
        return RUNTIME_STATUS_OK;
    const GraphicsFramebuffer frame = {settings_picture.pixels, width, height, width};
    memset(frame.pixels, 0, (size_t)width * height * sizeof(*frame.pixels));
    RuntimeStatus status = draw_settings(&frame);
    if (status == RUNTIME_STATUS_OK)
        settings_picture.generation = generation;
    return status;
}

enum { BLUE_RED_SHIFT = 16, BLUE_MASK = 0xff, RED_MASK = 0xff0000 };
static const uint32_t other_channels = UINT32_C(0xff00ff00);

static uint32_t swap_red_blue(uint32_t color)
{
    return (color & other_channels) | ((color & BLUE_MASK) << BLUE_RED_SHIFT) |
           ((color & RED_MASK) >> BLUE_RED_SHIFT);
}

static void copy_settings_picture(const GraphicsFramebuffer *frame, bool rgba)
{
    const uint32_t *source = settings_picture.pixels;
    for (uint32_t row = 0; row < frame->height; ++row, source += frame->width) {
        uint32_t *destination = frame->pixels + (size_t)row * frame->stride_pixels;
        if (rgba)
            memcpy(destination, source, (size_t)frame->width * sizeof(*source));
        else {
            uint32_t column = 0;
#ifdef __aarch64__
            enum { VECTOR_PIXELS = 4 };
            const uint32x4_t keep = vdupq_n_u32(other_channels);
            const uint32x4_t blue = vdupq_n_u32(BLUE_MASK);
            while (column < frame->width && (uintptr_t)(destination + column) % sizeof(uint32x4_t)) {
                destination[column] = swap_red_blue(source[column]);
                ++column;
            }
            for (; frame->width - column >= VECTOR_PIXELS; column += VECTOR_PIXELS) {
                uint32x4_t colors = vld1q_u32(source + column);
                uint32x4_t red = vandq_u32(vshrq_n_u32(colors, BLUE_RED_SHIFT), blue);
                uint32x4_t swapped = vorrq_u32(red, vshlq_n_u32(vandq_u32(colors, blue), BLUE_RED_SHIFT));
                vst1q_u32(destination + column, vorrq_u32(vandq_u32(colors, keep), swapped));
            }
#endif
            for (; column < frame->width; ++column)
                destination[column] = swap_red_blue(source[column]);
        }
    }
}
#endif

uint32_t wine_bridge_display_settings_copy(const GraphicsFramebuffer *frame, bool rgba)
{
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    if (!frame || !frame->pixels || !frame->width || !frame->height || frame->stride_pixels < frame->width ||
        frame->width > INT32_MAX || frame->height > INT32_MAX ||
        frame->stride_pixels > SIZE_MAX / sizeof(*frame->pixels) / frame->height ||
        !wine_bridge_display_settings_generation() || pthread_mutex_lock(&picture_lock))
        return 0;
    if (pthread_mutex_lock(&settings_poll_lock))
        abort();
    uint32_t generation = wine_bridge_display_settings_generation();
    if (generation) {
        RuntimeStatus status = render_settings_picture(frame->width, frame->height, generation);
        if (status != RUNTIME_STATUS_OK)
            generation = 0;
    }
    unlock_settings_poll();
    if (generation)
        copy_settings_picture(frame, rgba);
    if (!atomic_load_explicit(&settings_visible, memory_order_acquire))
        release_settings_picture();
    if (pthread_mutex_unlock(&picture_lock))
        abort();
    return generation;
#else
    (void)frame;
    (void)rgba;
    return 0;
#endif
}

bool wine_bridge_display_settings_draw(const GraphicsFramebuffer *frame)
{
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
    if (!wine_bridge_display_settings_generation() || pthread_mutex_lock(&settings_poll_lock))
        return false;
    RuntimeStatus status = draw_settings(frame);
    unlock_settings_poll();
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
