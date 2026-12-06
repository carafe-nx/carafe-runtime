#include "display_settings_abi.h"
#include "display_relaunch_abi.h"
#include "frontend_runtime_log.h"
#include "../wine_bridge_internal.h"

#if CARAFE_ENABLE_OVERLAY
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>

#include <switch/kernel/svc.h>
#include <switch/runtime/pad.h>
#include <switch/services/applet.h>

#include "file_system.h"
#include "logging.h"
#include "overlay.h"
#include "windowing.h"

#if CARAFE_ENABLE_CONFIG
#include "config.h"
#endif

enum { ERROR_INPUT_INTERVAL_NS = 16666667 };

typedef struct WineErrorPanel {
    OverlayErrorReport report;
    OverlayFont *font;
    OverlayCover *cover;
    size_t focus;
} WineErrorPanel;

static pthread_mutex_t error_lock = PTHREAD_MUTEX_INITIALIZER;
static WineErrorPanel *active_panel;
static atomic_uint error_generation;

static void set_error_panel(WineErrorPanel *panel)
{
    if (pthread_mutex_lock(&error_lock))
        abort();
    active_panel = panel;
    atomic_store_explicit(&error_generation, panel ? 1 : 0, memory_order_release);
    if (pthread_mutex_unlock(&error_lock))
        abort();
}

static void move_error_focus(WineErrorPanel *panel, bool next)
{
    if (pthread_mutex_lock(&error_lock))
        abort();
    if (next) {
        if (overlay_error_action(&panel->report, panel->focus + 1) != OVERLAY_ERROR_NO_ACTION)
            ++panel->focus;
    } else if (panel->focus) {
        --panel->focus;
    }
    atomic_fetch_add_explicit(&error_generation, 1, memory_order_relaxed);
    if (pthread_mutex_unlock(&error_lock))
        abort();
}

#if CARAFE_ENABLE_CONFIG
static RuntimeStatus finish_failed_trial(bool revert)
{
    if (revert) {
        CarafeConfig *previous = malloc(sizeof(*previous));
        if (!previous)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        RuntimeStatus status = config_load_trial_snapshot(previous);
        if (status == RUNTIME_STATUS_OK)
            status = config_save(NULL, previous);
        free(previous);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    RuntimeStatus status = wine_bridge_display_finish_registry_trial(revert);
    return status == RUNTIME_STATUS_OK ? config_clear_trial() : status;
}
#endif

static bool perform_error_action(RuntimeContext *runtime, RuntimeStatus failure, OverlayErrorAction action)
{
    switch (action) {
    case OVERLAY_ERROR_EXIT:
        return true;
    case OVERLAY_ERROR_RESTART:
        if (wine_bridge_display_restart(runtime) != RUNTIME_STATUS_OK)
            (void)logging_write(runtime, "wine_bridge: application restart failed");
        return false;
    case OVERLAY_ERROR_SETTINGS:
    case OVERLAY_ERROR_RECOMMENDED:
        (void)wine_bridge_display_settings_error_menu(runtime, failure);
        return false;
#if CARAFE_ENABLE_CONFIG
    case OVERLAY_ERROR_REVERT:
    case OVERLAY_ERROR_KEEP: {
        RuntimeStatus status = finish_failed_trial(action == OVERLAY_ERROR_REVERT);
        if (status == RUNTIME_STATUS_OK)
            status = wine_bridge_display_restart(runtime);
        if (status != RUNTIME_STATUS_OK)
            (void)logging_write(runtime, "wine_bridge: failed to complete trial recovery");
        return false;
    }
#endif
    default:
        return false;
    }
}

static void run_error_panel(RuntimeContext *runtime, RuntimeStatus failure, WineErrorPanel *panel)
{
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    padUpdate(&pad);
    while (!file_system_exit_requested(runtime)) {
        padUpdate(&pad);
        bool in_settings = wine_bridge_display_settings_menu_visible();
        if (in_settings) {
            RuntimeStatus input = windowing_poll_switch_pad(runtime);
            if (input != RUNTIME_STATUS_OK)
                break;
            wine_bridge_display_settings_poll(runtime);
        } else {
            uint64_t buttons = padGetButtonsDown(&pad);
            if (buttons & (HidNpadButton_Left | HidNpadButton_Right))
                move_error_focus(panel, (buttons & HidNpadButton_Right) != 0);
            if (buttons & HidNpadButton_B)
                break;
            if ((buttons & HidNpadButton_A) &&
                perform_error_action(runtime, failure, overlay_error_action(&panel->report, panel->focus)))
                break;
        }
        RuntimeStatus status = graphics_compositor_present_now(runtime);
        if (status != RUNTIME_STATUS_OK) {
            (void)logging_write(runtime, "wine_bridge: error screen presentation failed");
            break;
        }
        svcSleepThread(ERROR_INPUT_INTERVAL_NS);
    }
}
#endif

uint32_t wine_bridge_display_error_generation(void)
{
#if CARAFE_ENABLE_OVERLAY
    return atomic_load_explicit(&error_generation, memory_order_acquire);
#else
    return 0;
#endif
}

bool wine_bridge_display_draw_error(const GraphicsFramebuffer *frame)
{
#if CARAFE_ENABLE_OVERLAY
    if (!wine_bridge_display_error_generation() || pthread_mutex_lock(&error_lock))
        return false;
    size_t stride = frame->stride_pixels * sizeof(*frame->pixels);
    OverlaySurface surface = {(uint8_t *)frame->pixels, (int32_t)frame->width, (int32_t)frame->height,
                              stride, stride * frame->height};
    WineErrorPanel *panel = active_panel;
    RuntimeStatus status = panel ? overlay_render_error_report(&surface, panel->font,
        panel->cover ? overlay_cover_surface(panel->cover) : NULL, &panel->report, panel->focus) :
        RUNTIME_STATUS_NOT_FOUND;
    if (pthread_mutex_unlock(&error_lock))
        abort();
    return status == RUNTIME_STATUS_OK;
#else
    (void)frame;
    return false;
#endif
}

#if CARAFE_ENABLE_OVERLAY
static void show_error(const WineFrontendLaunch *launch, RuntimeStatus failure, uint32_t code,
                       const char *log_path, const WineDisplayRelaunch *native)
{
    if (appletGetAppletType() == AppletType_None)
        return;
    RuntimeContext *runtime = launch->runtime;
    WineErrorPanel panel = {.report = {.code = code ? code : wine_bridge_runtime_to_ntstatus(failure),
        .log_path = log_path, .game_title = launch->argc ? launch->argv[0] : "Carafe",
        .elapsed_seconds = wine_bridge_display_elapsed_seconds()}};
    if (native) {
        panel.report.code = native->code;
        panel.report.native_failure = true;
        panel.report.native_pc = native->pc;
        panel.report.elapsed_seconds = native->elapsed_seconds;
    }
#if CARAFE_ENABLE_CONFIG
    if (launch->config) {
        const CarafeConfig *config = launch->config;
        if (config->title[0])
            panel.report.game_title = config->title;
        panel.report.language = config->language;
        uint32_t count;
        if (config_record_failure(config->legacy_failure_count, &count) != RUNTIME_STATUS_OK)
            (void)logging_write(runtime, "wine_bridge: could not record failed launch");
        panel.report.repeated = count > 1;
        panel.report.trial = config->legacy_trial_pending;
#ifdef CARAFE_OVERLAY_HAS_CONFIG_MENU
        panel.report.settings_available = true;
#endif
    }
#endif
    RuntimeStatus status = overlay_font_load(NULL, &panel.font);
    if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND && status != RUNTIME_STATUS_NOT_SUPPORTED)
        (void)logging_write(runtime, "wine_bridge: could not load error screen font");
    status = overlay_cover_load(NULL, &panel.cover);
    if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND && status != RUNTIME_STATUS_NOT_SUPPORTED)
        (void)logging_write(runtime, "wine_bridge: could not load error screen cover");
    (void)overlay_finish_loading(runtime);
    wine_bridge_display_settings_mark_failed();
    set_error_panel(&panel);
    if (wine_bridge_display_start_compositor(runtime) == RUNTIME_STATUS_OK)
        run_error_panel(runtime, failure, &panel);
    set_error_panel(NULL);
    overlay_cover_destroy(panel.cover);
    overlay_font_destroy(panel.font);
}

static WineDisplayRelaunch take_relaunch(void)
{
    WineDisplayRelaunch launch = {0};
    AppletStorage storage;
    if (R_FAILED(appletPopLaunchParameter(&storage, AppletLaunchParameterKind_UserChannel)))
        return launch;
    s64 size;
    if (R_FAILED(appletStorageGetSize(&storage, &size)) || size != sizeof(launch) ||
        R_FAILED(appletStorageRead(&storage, 0, &launch, sizeof(launch))) ||
        launch.magic != WINE_DISPLAY_RELAUNCH_MAGIC)
        launch = (WineDisplayRelaunch){0};
    appletStorageClose(&storage);
    return launch;
}
#endif

void wine_bridge_display_show_error(const WineFrontendLaunch *launch, RuntimeStatus failure,
                                    uint32_t code, const char *log_path)
{
#if CARAFE_ENABLE_OVERLAY
    show_error(launch, failure, code, log_path, NULL);
#else
    (void)launch;
    (void)failure;
    (void)code;
    (void)log_path;
#endif
}

bool wine_bridge_display_recover_launch(const WineFrontendLaunch *launch)
{
#if CARAFE_ENABLE_OVERLAY
    if (appletGetAppletType() == AppletType_None)
        return false;
    const WineDisplayRelaunch relaunch = take_relaunch();
    bool crashed_trial = false;
#if CARAFE_ENABLE_CONFIG
    crashed_trial = launch->config && launch->config->legacy_trial_pending &&
                    relaunch.kind != WINE_DISPLAY_RELAUNCH_TRIAL;
#endif
    bool native_failure = relaunch.kind == WINE_DISPLAY_RELAUNCH_NATIVE_FAULT;
    if (!native_failure && !crashed_trial)
        return false;
    RuntimeStatus status = wine_frontend_locate_runtime_log();
    const char *log_path = status == RUNTIME_STATUS_OK ? wine_frontend_runtime_log_path() : NULL;
    (void)wine_bridge_display_settings_start(launch->runtime, launch->config);
    show_error(launch, RUNTIME_STATUS_IO_ERROR, 0, log_path, native_failure ? &relaunch : NULL);
    return true;
#else
    (void)launch;
    return false;
#endif
}
