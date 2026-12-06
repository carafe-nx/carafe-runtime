#include "display_settings_abi.h"
#include "../wine_bridge_internal.h"

#if CARAFE_ENABLE_OVERLAY
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>

#include <switch/kernel/svc.h>
#include <switch/runtime/pad.h>
#include <switch/services/applet.h>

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
    while (appletMainLoop()) {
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

void wine_bridge_display_show_error(const WineFrontendLaunch *launch, RuntimeStatus failure,
                                    uint32_t code, const char *log_path)
{
#if CARAFE_ENABLE_OVERLAY
    if (appletGetAppletType() == AppletType_None)
        return;
    RuntimeContext *runtime = launch->runtime;
    WineErrorPanel panel = {.report = {.code = code ? code : wine_bridge_runtime_to_ntstatus(failure),
        .log_path = log_path, .game_title = launch->argc ? launch->argv[0] : "Carafe",
        .elapsed_seconds = wine_bridge_display_elapsed_seconds()}};
#if CARAFE_ENABLE_CONFIG
    if (launch->config) {
        const CarafeConfig *config = launch->config;
        if (config->title[0])
            panel.report.game_title = config->title;
        panel.report.language = config->language;
        panel.report.repeated = config->legacy_failure_count > 1;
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
    set_error_panel(&panel);
    if (wine_bridge_display_start_compositor(runtime) == RUNTIME_STATUS_OK)
        run_error_panel(runtime, failure, &panel);
    set_error_panel(NULL);
    overlay_cover_destroy(panel.cover);
    overlay_font_destroy(panel.font);
#else
    (void)launch;
    (void)failure;
    (void)code;
    (void)log_path;
#endif
}
