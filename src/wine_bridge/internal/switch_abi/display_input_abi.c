#include <limits.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include <switch/arm/counter.h>
#include <switch/services/applet.h>
#include <switch/services/set.h>

#include "../horizon-wine/source/compositor.h"
#include "../horizon-wine/source/input_events.h"
#include "../horizon-wine/source/osk.h"
#include "../horizon-wine/source/thread_profile.h"
#include "../frontend_settings.h"

#include "logging.h"
#include "windowing.h"
#include "wine_bridge.h"
#include "display_settings_abi.h"
#include "lock_wait_abi.h"
#if CARAFE_ENABLE_OVERLAY
#include "overlay.h"
#endif

extern RuntimeContext *wine_bridge_active_runtime(void);
extern GuestProcess *wine_bridge_current_process(void);
extern void wine_nx_vk_displace_screen(uintptr_t window);
extern void horizon_trace(const char *format, ...);
void wine_nx_fb_present(void);

enum { WINE_NX_RESTACK_CAPACITY = 256 };

static atomic_bool applet_notified;
static atomic_uint startup_dialog_thread;
static atomic_uint picture_event_process;
static atomic_uintptr_t picture_event_handle;
static atomic_bool picture_pending;
static atomic_bool framebuffer_requested;
#if CARAFE_ENABLE_OVERLAY
static atomic_uint_fast64_t loading_start_tick;
extern void wine_bridge_loading_reads_begin(RuntimeContext *runtime);
extern uint64_t wine_bridge_loading_bytes_read(RuntimeContext *runtime);
static atomic_bool loading_drawn;
static atomic_bool loading_surface_drawn;
enum { LOADING_NANOSECONDS_PER_SECOND = 1000000000, LOADING_MARKER_CAPACITY = 128 };

static uint64_t loading_seconds(void)
{
    uint64_t started = atomic_load_explicit(&loading_start_tick, memory_order_relaxed);
    return started ? armTicksToNs(armGetSystemTick() - started) / LOADING_NANOSECONDS_PER_SECOND : 0;
}
#endif

_Static_assert(INPUT_KEY_EVENT_MAX == WINDOWING_DISPLAY_KEY_EVENTS, "Wine input event capacity");
_Static_assert(UINT_MAX == UINT32_MAX && INT_MAX == INT32_MAX, "Wine display ABI integer width");

static void report_display_error(RuntimeContext *runtime, RuntimeStatus status, const char *operation)
{
    if (runtime && status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND &&
        status != RUNTIME_STATUS_NOT_SUPPORTED && status != RUNTIME_STATUS_BUSY)
        (void)logging_write(runtime, operation);
}

static void notify_applet_running(void)
{
    if (!atomic_exchange_explicit(&applet_notified, true, memory_order_acq_rel))
        appletNotifyRunning(NULL);
}

static void display_frame_presented(void *context)
{
#if CARAFE_ENABLE_OVERLAY
    if (overlay_loading_active(context) &&
        atomic_load_explicit(&loading_surface_drawn, memory_order_acquire) &&
        !atomic_exchange_explicit(&loading_drawn, true, memory_order_acq_rel)) {
        horizon_trace("[CARAFE] loading screen drawn at %" PRIu64 " s, %ux%u", loading_seconds(),
                      GRAPHICS_DISPLAY_WIDTH, GRAPHICS_DISPLAY_HEIGHT);
        report_display_error(context, logging_flush(context), "wine_bridge: loading marker flush failed");
    }
    if (!overlay_loading_active(context))
        wine_bridge_display_settings_record_frame();
#else
    (void)context;
#endif
    notify_applet_running();
}

#if CARAFE_ENABLE_OVERLAY
static void loading_dismissed(RuntimeContext *runtime, const char *reason)
{
    char marker[LOADING_MARKER_CAPACITY];
    int length = snprintf(marker, sizeof(marker), "[CARAFE] loading screen hidden after %" PRIu64 " s: %s",
                          loading_seconds(), reason);
    RuntimeStatus status = length < 0 || (size_t)length >= sizeof(marker) ? RUNTIME_STATUS_INTERNAL_ERROR :
                           logging_publish(runtime, marker);
    report_display_error(runtime, status, "wine_bridge: first picture marker publication failed");
    report_display_error(runtime, logging_flush(runtime), "wine_bridge: first picture marker flush failed");
    wine_nx_fb_present();
}
#endif

static void dismiss_loading(RuntimeContext *runtime, const char *reason)
{
#if CARAFE_ENABLE_OVERLAY
    if (overlay_loading_active(runtime) && overlay_finish_loading(runtime))
        loading_dismissed(runtime, reason);
#else
    (void)runtime;
    (void)reason;
#endif
}

void wine_nx_compositor_restack(struct wine_nx_layer **layers, int count)
{
    if (count < 0 || count > WINE_NX_RESTACK_CAPACITY || (count && !layers))
        return;
    GraphicsLayer *ordered[WINE_NX_RESTACK_CAPACITY];
    for (int index = 0; index < count; ++index)
        ordered[index] = (GraphicsLayer *)layers[index];
    RuntimeContext *runtime = wine_bridge_active_runtime();
    report_display_error(runtime, graphics_compositor_restack(runtime, ordered, (size_t)count),
                         "wine_bridge: compositor restack failed");
}

void *wine_nx_fb_lock(int *width, int *height, int *stride_pixels)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    GraphicsFramebuffer frame;
    RuntimeStatus status = graphics_framebuffer_lock(runtime, &frame);
    if (status != RUNTIME_STATUS_OK) {
        report_display_error(runtime, status, "wine_bridge: framebuffer lock failed");
        return NULL;
    }
    if (width)
        *width = (int)frame.width;
    if (height)
        *height = (int)frame.height;
    if (stride_pixels)
        *stride_pixels = (int)frame.stride_pixels;
    return frame.pixels;
}

#if CARAFE_ENABLE_OVERLAY
static uint64_t loading_generation(RuntimeContext *runtime)
{
    report_display_error(runtime, overlay_loading_set_bytes_read(runtime, wine_bridge_loading_bytes_read(runtime)),
                         "wine_bridge: loading read progress update failed");
    return overlay_loading_generation(runtime);
}
#endif

static uint64_t overlay_generation(void *context)
{
#if CARAFE_ENABLE_OVERLAY
    uint32_t error = wine_bridge_display_error_generation();
    if (error)
        return (UINT64_C(1) << 63) | ((uint64_t)error << 32) | wine_bridge_display_settings_generation();
    if (overlay_loading_active(context))
        return (loading_generation(context) << 1) | 1;
#endif
    uint64_t generation = 0;
    RuntimeStatus status = windowing_display_generation(context, &generation);
    report_display_error(context, status, "wine_bridge: display overlay generation unavailable");
#if CARAFE_ENABLE_OVERLAY
    uint64_t settings = wine_bridge_display_settings_generation();
    return (generation << 33) | ((settings & UINT32_MAX) << 1);
#else
    return generation;
#endif
}

#if CARAFE_ENABLE_OVERLAY
static uint32_t loading_refresh_interval(void *context)
{
    enum { LOADING_REFRESH_MILLISECONDS = 100 };
    return overlay_loading_active(context) ? LOADING_REFRESH_MILLISECONDS : 0;
}
#endif

static void draw_overlay(void *context, const GraphicsFramebuffer *frame, GraphicsDisplayBounds *out_bounds)
{
#if CARAFE_ENABLE_OVERLAY
    if (wine_bridge_display_draw_error(frame)) {
        if (wine_bridge_display_settings_menu_visible())
            (void)wine_bridge_display_settings_draw(frame);
        if (out_bounds)
            *out_bounds = (GraphicsDisplayBounds){0, 0, frame->width, frame->height};
        return;
    }
    if (overlay_loading_active(context)) {
        size_t stride = frame->stride_pixels * sizeof(*frame->pixels);
        OverlaySurface surface = {(uint8_t *)frame->pixels, (int32_t)frame->width, (int32_t)frame->height,
                                  stride, stride * frame->height};
        RuntimeStatus status = overlay_render_runtime_loading(context, &surface);
        report_display_error(context, status, "wine_bridge: loading screen draw failed");
        if (status == RUNTIME_STATUS_OK) {
            atomic_store_explicit(&loading_surface_drawn, true, memory_order_release);
            if (out_bounds)
                *out_bounds = (GraphicsDisplayBounds){0, 0, frame->width, frame->height};
            return;
        }
    }
#endif
    WindowingRectangle bounds = {0};
    RuntimeStatus status = windowing_draw_display(context, frame->pixels, frame->width, frame->height,
                                                  frame->stride_pixels, out_bounds ? &bounds : NULL);
    report_display_error(context, status, "wine_bridge: display overlay draw failed");
    if (wine_bridge_display_settings_draw(frame)) {
        if (out_bounds)
            *out_bounds = (GraphicsDisplayBounds){0, 0, frame->width, frame->height};
    } else if (out_bounds)
        *out_bounds = (GraphicsDisplayBounds){(uint32_t)bounds.left, (uint32_t)bounds.top,
                                             (uint32_t)bounds.right, (uint32_t)bounds.bottom};
}

static GraphicsDisplayOverlay display_overlay(RuntimeContext *runtime)
{
    return (GraphicsDisplayOverlay){.generation = overlay_generation, .draw = draw_overlay, .context = runtime,
                                    .presented = display_frame_presented,
#if CARAFE_ENABLE_OVERLAY
                                    .refresh_interval_ms = loading_refresh_interval
#endif
    };
}

void wine_bridge_present_loading(RuntimeContext *runtime, bool start)
{
#if CARAFE_ENABLE_OVERLAY
    if (start) {
        atomic_store_explicit(&loading_start_tick, armGetSystemTick(), memory_order_relaxed);
        wine_bridge_loading_reads_begin(runtime);
        atomic_store_explicit(&loading_drawn, false, memory_order_relaxed);
        atomic_store_explicit(&loading_surface_drawn, false, memory_order_relaxed);
        const GraphicsDisplayOverlay overlay = display_overlay(runtime);
        RuntimeStatus status = graphics_compositor_start(runtime, &overlay);
        if (status != RUNTIME_STATUS_OK) {
            report_display_error(runtime, status, "wine_bridge: loading compositor startup failed");
            return;
        }
    }
    report_display_error(runtime, graphics_compositor_present_now(runtime),
                         "wine_bridge: loading screen presentation failed");
#else
    (void)runtime;
    (void)start;
#endif
}

uint32_t wine_bridge_display_elapsed_seconds(void)
{
#if CARAFE_ENABLE_OVERLAY
    uint64_t elapsed = loading_seconds();
    return elapsed > UINT32_MAX ? UINT32_MAX : (uint32_t)elapsed;
#else
    return 0;
#endif
}

RuntimeStatus wine_bridge_display_start_compositor(RuntimeContext *runtime)
{
    const GraphicsDisplayOverlay overlay = display_overlay(runtime);
    RuntimeStatus status = graphics_compositor_start(runtime, &overlay);
    report_display_error(runtime, status, "wine_bridge: compositor startup failed");
    return status;
}

int wine_nx_compositor_enabled(void)
{
    if (atomic_load_explicit(&framebuffer_requested, memory_order_relaxed))
        return 0;
    return wine_bridge_display_start_compositor(wine_bridge_active_runtime()) == RUNTIME_STATUS_OK;
}

void wine_bridge_set_window_output(const CarafeConfig *config)
{
    bool framebuffer = false;
#if CARAFE_ENABLE_CONFIG
    framebuffer = config && config->window_output == CARAFE_CONFIG_WINDOW_FRAMEBUFFER;
#else
    (void)config;
#endif
    atomic_store_explicit(&framebuffer_requested, framebuffer, memory_order_relaxed);
}

void wine_nx_fb_present(void)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    const GraphicsDisplayOverlay overlay = display_overlay(runtime);
    report_display_error(runtime, graphics_framebuffer_present(runtime, &overlay),
                         "wine_bridge: framebuffer present failed");
}

void wine_nx_fb_unlock(void)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    report_display_error(runtime, graphics_framebuffer_unlock(runtime), "wine_bridge: framebuffer unlock failed");
}

struct wine_nx_layer *wine_nx_layer_create(int width, int height)
{
    if (width <= 0 || height <= 0)
        return NULL;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    GraphicsLayer *layer = NULL;
    RuntimeStatus status = graphics_layer_create(runtime, (uint32_t)width, (uint32_t)height, &layer);
    report_display_error(runtime, status, "wine_bridge: compositor layer allocation failed");
    return (struct wine_nx_layer *)layer;
}

void wine_nx_layer_destroy(struct wine_nx_layer *layer)
{
    if (!layer)
        return;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    report_display_error(runtime, graphics_layer_destroy(runtime, (GraphicsLayer *)layer),
                         "wine_bridge: compositor layer destruction failed");
}

void wine_nx_layer_place(struct wine_nx_layer *layer, int x, int y, int width, int height)
{
    if (!layer)
        return;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    RuntimeStatus status = graphics_layer_place(runtime, (GraphicsLayer *)layer, x, y,
                                                width > 0 ? (uint32_t)width : 0,
                                                height > 0 ? (uint32_t)height : 0);
    report_display_error(runtime, status, "wine_bridge: compositor layer placement failed");
}

void wine_nx_layer_update(struct wine_nx_layer *layer, const uint32_t *pixels, int stride,
                          int left, int top, int right, int bottom)
{
    if (!layer || stride <= 0)
        return;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    RuntimeStatus status = graphics_layer_update(runtime, (GraphicsLayer *)layer, pixels, (uint32_t)stride,
                                                 left, top, right, bottom);
    report_display_error(runtime, status, "wine_bridge: compositor layer update failed");
}

static GraphicsWindow current_window(uintptr_t window)
{
    return (GraphicsWindow){.process = wine_bridge_current_process(), .id = window};
}

static GraphicsWindowRequest display_window(uintptr_t window)
{
    return (GraphicsWindowRequest){.window = current_window(window),
                                   .width = GRAPHICS_DISPLAY_WIDTH, .height = GRAPHICS_DISPLAY_HEIGHT};
}

void *wine_nx_gl_acquire_window(uintptr_t window)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    void *native_window = NULL;
    const GraphicsWindowRequest request = display_window(window);
    RuntimeStatus status = graphics_gl_acquire_window(runtime, &request, &native_window);
    report_display_error(runtime, status, "wine_bridge: OpenGL display acquisition failed");
    return native_window;
}

void wine_nx_gl_release_window(uintptr_t window)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    RuntimeStatus status = graphics_gl_release_window(runtime, current_window(window));
    report_display_error(runtime, status, "wine_bridge: OpenGL display release failed");
    if (status == RUNTIME_STATUS_OK)
        wine_nx_fb_present();
}

void *wine_nx_vk_reserve_window(uintptr_t window)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    const GraphicsWindowRequest request = display_window(window);
    void *native_window = NULL;
    RuntimeStatus status = graphics_reserve_window(runtime, &request, &native_window);
    report_display_error(runtime, status, "wine_bridge: Vulkan display reservation failed");
    return native_window;
}

void wine_nx_vk_release_window(uintptr_t window)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    RuntimeStatus status = graphics_release_window(runtime, current_window(window));
    report_display_error(runtime, status, "wine_bridge: Vulkan reservation release failed");
}

int wine_nx_vk_take_window(uintptr_t window)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    RuntimeStatus status = graphics_take_window(runtime, current_window(window));
    report_display_error(runtime, status, "wine_bridge: Vulkan display acquisition failed");
    return status == RUNTIME_STATUS_OK;
}

void wine_nx_vk_cancel_take(uintptr_t window)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    RuntimeStatus status = graphics_cancel_window_take(runtime, current_window(window));
    report_display_error(runtime, status, "wine_bridge: Vulkan display rollback failed");
}

uint64_t wine_nx_vk_swapchain_made(uintptr_t window, uint64_t native_swapchain)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    GraphicsSwapchain swapchain = 0;
    RuntimeStatus status = graphics_observe_swapchain(runtime, current_window(window), native_swapchain, &swapchain);
    report_display_error(runtime, status, "wine_bridge: Vulkan swapchain registration failed");
    return swapchain;
}

void wine_nx_vk_swapchain_gone(uintptr_t window, uint64_t swapchain)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    RuntimeStatus status = graphics_forget_swapchain(runtime, current_window(window), swapchain);
    report_display_error(runtime, status, "wine_bridge: Vulkan swapchain removal failed");
}

void wine_nx_bind_picture_event(unsigned int process, uintptr_t handle)
{
    atomic_store_explicit(&picture_pending, false, memory_order_relaxed);
    atomic_store_explicit(&picture_event_handle, handle, memory_order_relaxed);
    atomic_store_explicit(&picture_event_process, process, memory_order_release);
}

void wine_nx_picture_event_signaled(unsigned int process, uintptr_t handle)
{
    if (process == atomic_load_explicit(&picture_event_process, memory_order_acquire) &&
        handle && handle == atomic_load_explicit(&picture_event_handle, memory_order_relaxed))
        atomic_store_explicit(&picture_pending, true, memory_order_release);
}

void wine_nx_window_picture_presented(uintptr_t window, unsigned int process, int submitted)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    const GraphicsWindow owner = current_window(window);
    if (!graphics_vulkan_owns_window(runtime, owner))
        return;
    if (!submitted)
        wine_bridge_display_settings_record_vulkan_frame();
    bool primary = process == atomic_load_explicit(&picture_event_process, memory_order_acquire) &&
                   atomic_exchange_explicit(&picture_pending, false, memory_order_acq_rel);
    if (submitted && !primary)
        return;
    RuntimeStatus status = graphics_publish_external_frame(runtime, owner, GRAPHICS_SURFACE_VULKAN, primary);
    report_display_error(runtime, status, "wine_bridge: Vulkan picture publication failed");
    if (status == RUNTIME_STATUS_OK) {
        if (!submitted) {
#if CARAFE_ENABLE_OVERLAY
            if (overlay_loading_active(runtime) && overlay_loading_vulkan_frame_presented(runtime))
                loading_dismissed(runtime, "Vulkan frames");
#endif
            notify_applet_running();
        }
    } else if (primary)
        atomic_store_explicit(&picture_pending, true, memory_order_release);
}

void wine_nx_gl_picture_presented(uintptr_t window)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    RuntimeStatus status = graphics_publish_external_frame(runtime, current_window(window), GRAPHICS_SURFACE_OPENGL,
                                                            false);
    report_display_error(runtime, status, "wine_bridge: OpenGL picture publication failed");
    if (status == RUNTIME_STATUS_OK) {
#if CARAFE_ENABLE_OVERLAY
        if (overlay_loading_active(runtime))
            (void)overlay_advance_loading(runtime, OVERLAY_LOADING_FIRST_PICTURE);
#endif
        dismiss_loading(runtime, "the game drew its picture");
        display_frame_presented(runtime);
    }
}

int wine_nx_screen_wants_pictures(uintptr_t window)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    GraphicsWindow owner = current_window(window);
    GraphicsPublication publication;
    if (graphics_vulkan_owns_window(runtime, owner))
        return 1;
    return graphics_active_surface(runtime, &publication) == RUNTIME_STATUS_OK &&
           (publication.source == GRAPHICS_SURFACE_NONE ||
            (publication.source == GRAPHICS_SURFACE_GDI &&
             (publication.window.process != owner.process || publication.window.id != owner.id)));
}

void wine_nx_screen_prepare_gdi(uintptr_t window)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    if (graphics_vulkan_owns_window(runtime, current_window(window)))
        wine_nx_vk_displace_screen(window);
}

void wine_nx_screen_picture_drawn(uintptr_t window)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    GraphicsWindow owner = current_window(window);
    RuntimeStatus status = graphics_publish_gdi(runtime, owner);
    report_display_error(runtime, status, "wine_bridge: GDI picture publication failed");
    GraphicsPublication publication;
    if (status == RUNTIME_STATUS_OK && graphics_active_surface(runtime, &publication) == RUNTIME_STATUS_OK &&
        publication.source == GRAPHICS_SURFACE_GDI && publication.window.process == owner.process &&
        publication.window.id == owner.id)
        dismiss_loading(runtime, "the game drew its picture");
}

void wine_nx_screen_dialog_shown(unsigned int thread)
{
    atomic_store_explicit(&startup_dialog_thread, thread, memory_order_release);
}

void wine_nx_screen_input_waits(unsigned int thread)
{
    if (thread && atomic_compare_exchange_strong_explicit(&startup_dialog_thread, &thread, 0,
                                                           memory_order_acq_rel, memory_order_acquire)) {
        RuntimeContext *runtime = wine_bridge_active_runtime();
        GraphicsSurfaceSource source;
        RuntimeStatus status = graphics_screen_source(runtime, &source);
        report_display_error(runtime, status, "wine_bridge: dialog screen source unavailable");
        if (status == RUNTIME_STATUS_OK && source == GRAPHICS_SURFACE_NONE)
            dismiss_loading(runtime, "the game is drawing its windows");
    }
}

void wine_nx_cursor_clip(int left, int top, int right, int bottom)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    const WindowingRectangle bounds = {left, top, right, bottom};
    RuntimeStatus status = windowing_set_display_cursor_bounds(runtime, &bounds);
    report_display_error(runtime, status, "wine_bridge: display cursor clipping failed");
    if (status == RUNTIME_STATUS_OK)
        wine_nx_fb_present();
}

const char *carafeWindowsLocale(void)
{
    const char *configured = wine_bridge_display_settings_locale();
    if (configured)
        return configured;
    static const char *const locales[SetLanguage_Total] = {
        [SetLanguage_JA] = "ja-JP", [SetLanguage_ENUS] = "en-US", [SetLanguage_FR] = "fr-FR",
        [SetLanguage_DE] = "de-DE", [SetLanguage_IT] = "it-IT", [SetLanguage_ES] = "es-ES",
        [SetLanguage_ZHCN] = "zh-CN", [SetLanguage_KO] = "ko-KR", [SetLanguage_NL] = "nl-NL",
        [SetLanguage_PT] = "pt-PT", [SetLanguage_RU] = "ru-RU", [SetLanguage_ZHTW] = "zh-TW",
        [SetLanguage_ENGB] = "en-GB", [SetLanguage_FRCA] = "fr-CA", [SetLanguage_ES419] = "es-MX",
        [SetLanguage_ZHHANS] = "zh-CN", [SetLanguage_ZHHANT] = "zh-TW", [SetLanguage_PTBR] = "pt-BR"
    };
    static pthread_mutex_t locale_mutex = PTHREAD_MUTEX_INITIALIZER;
    static const char *cached_locale;
    pthread_mutex_lock(&locale_mutex);
    if (!cached_locale) {
        const char *resolved = locales[SetLanguage_ENUS];
        if (R_SUCCEEDED(setInitialize())) {
            uint64_t code;
            SetLanguage language;
            Result status = setGetLanguageCode(&code);
            if (R_SUCCEEDED(status))
                status = setMakeLanguage(code, &language);
            setExit();
            if (R_SUCCEEDED(status) && (unsigned int)language < SetLanguage_Total && locales[language])
                resolved = locales[language];
        }
        cached_locale = resolved;
    }
    const char *result = cached_locale;
    pthread_mutex_unlock(&locale_mutex);
    return result;
}

int wine_nx_cursor_shown(void)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    bool shown = true;
    RuntimeStatus status = windowing_cursor_shown(runtime, &shown);
    if (status != RUNTIME_STATUS_OK)
        return 1;
    return shown ? 1 : 0;
}

int wine_nx_gyro_aim(float *vx, float *vy)
{
    if (!vx || !vy)
        return 0;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    float x = 0.0f;
    float y = 0.0f;
    if (windowing_gyro_aim(runtime, &x, &y) != RUNTIME_STATUS_OK)
        return 0;
    *vx = x;
    *vy = y;
    return 1;
}

void wine_nx_cursor_show(int visible)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    RuntimeStatus status = windowing_set_cursor_visible(runtime, visible != 0);
    report_display_error(runtime, status, "wine_bridge: cursor visibility update failed");
    if (status == RUNTIME_STATUS_OK)
        wine_nx_fb_present();
}

int wine_nx_cursor_frame(int *x, int *y, uint32_t *argb)
{
    if (!x || !y || !argb)
        return 0;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    WindowingCursorFrame frame;
    RuntimeStatus status = windowing_cursor_frame(runtime, &frame);
    if (status == RUNTIME_STATUS_NOT_FOUND)
        return 0;
    if (status != RUNTIME_STATUS_OK) {
        report_display_error(runtime, status, "wine_bridge: cursor frame query failed");
        return 0;
    }
    *x = (int)frame.x;
    *y = (int)frame.y;
    memcpy(argb, frame.pixels, sizeof(frame.pixels));
    return 1;
}

void wine_nx_input_take(struct input_snapshot *out)
{
    if (!out)
        return;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    WindowingDisplayInput input;
    wine_bridge_display_settings_poll(runtime);
    RuntimeStatus status = windowing_take_display_input(runtime, &input);
    if (status != RUNTIME_STATUS_OK) {
        *out = (struct input_snapshot){0};
        report_display_error(runtime, status, "wine_bridge: input drain failed");
        return;
    }
    for (uint32_t index = 0; index < input.key_count; ++index)
        out->keys[index] = (struct input_key_event){input.keys[index].code, input.keys[index].down};
    out->key_count = input.key_count;
    out->buttons = input.buttons;
    out->pressed = input.pressed;
    out->released = input.released;
    out->x = input.x;
    out->y = input.y;
    out->dx = input.dx;
    out->dy = input.dy;
    out->moved = input.moved;
    out->placed = input.placed;
    out->wheel = input.wheel;
    out->hwheel = input.horizontal_wheel;
}

#if CARAFE_ENABLE_OVERLAY
static bool loading_uses_osk(RuntimeContext *runtime)
{
    if (!overlay_loading_active(runtime) || wine_bridge_display_settings_menu_visible())
        return false;
    GraphicsSurfaceSource source;
    RuntimeStatus status = graphics_screen_source(runtime, &source);
    report_display_error(runtime, status, "wine_bridge: loading screen source unavailable");
    return status == RUNTIME_STATUS_OK && source == GRAPHICS_SURFACE_VULKAN;
}

static uint32_t loading_osk_generation(uint64_t revision)
{
    const uint32_t loading_namespace = UINT32_C(1) << 30;
    return revision ? loading_namespace | ((uint32_t)revision & (loading_namespace - 1)) : 0;
}
#endif

static unsigned int copy_full_screen_osk(RuntimeContext *runtime, int width, int height, void *pixels,
                                         size_t stride, bool rgba)
{
    extern uint32_t wine_bridge_display_settings_copy(const GraphicsFramebuffer *frame, bool rgba);
    if (stride / sizeof(uint32_t) < (size_t)width || stride % sizeof(uint32_t) ||
        stride > SIZE_MAX / (size_t)height)
        return 0;
#if CARAFE_ENABLE_OVERLAY
    if (loading_uses_osk(runtime)) {
        OverlaySurface surface = {pixels, width, height, stride, stride * (size_t)height};
        uint64_t revision;
        RuntimeStatus status = overlay_copy_loading_picture(runtime, &surface, rgba, &revision);
        if (status == RUNTIME_STATUS_OK)
            return loading_osk_generation(revision);
        report_display_error(runtime, status, "wine_bridge: loading overlay copy failed");
    }
#else
    (void)runtime;
#endif
    if (!wine_bridge_display_settings_generation())
        return 0;
    const GraphicsFramebuffer frame = {pixels, (uint32_t)width, (uint32_t)height,
                                       (uint32_t)(stride / sizeof(uint32_t))};
    return wine_bridge_display_settings_copy(&frame, rgba);
}

unsigned int wine_nx_osk_copy(int screen_width, int screen_height, void *pixels, int stride, int rgba)
{
    if (screen_width <= 0 || screen_height <= 0 || stride <= 0 || !pixels)
        return 0;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    uint32_t generation = 0;
    RuntimeStatus status = windowing_osk_copy(runtime, (uint32_t)screen_width, (uint32_t)screen_height,
                                              pixels, (size_t)stride, rgba != 0, &generation);
    if (status == RUNTIME_STATUS_NOT_FOUND)
        return copy_full_screen_osk(runtime, screen_width, screen_height, pixels, (size_t)stride, rgba != 0);
    report_display_error(runtime, status, "wine_bridge: on-screen keyboard copy failed");
    return generation;
}

int wine_nx_osk_frame(int screen_width, int screen_height, struct wine_nx_osk_frame *frame)
{
    if (!frame || screen_width <= 0 || screen_height <= 0)
        return 0;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    WindowingOskFrame overlay;
    if (windowing_osk_frame(runtime, (uint32_t)screen_width, (uint32_t)screen_height, &overlay) == RUNTIME_STATUS_OK) {
        dismiss_loading(runtime, "the program opened the keyboard");
        *frame = (struct wine_nx_osk_frame){overlay.x, overlay.y, (int)overlay.width, (int)overlay.height,
                                          overlay.generation};
        return 1;
    }
    uint32_t generation = 0;
#if CARAFE_ENABLE_OVERLAY
    if (loading_uses_osk(runtime))
        generation = loading_osk_generation(loading_generation(runtime));
#endif
    if (!generation)
        generation = wine_bridge_display_settings_generation();
    if (!generation)
        return 0;
    *frame = (struct wine_nx_osk_frame){0, 0, screen_width, screen_height, generation};
    return 1;
}

int wine_nx_osk_visible(void)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
#if CARAFE_ENABLE_OVERLAY
    if (loading_uses_osk(runtime))
        return 1;
#endif
    WindowingOskState state;
    return wine_bridge_display_settings_generation() != 0 ||
           (windowing_get_osk(runtime, &state) == RUNTIME_STATUS_OK && state.visible);
}

int wine_nx_osk_translucent(void)
{
    return wine_nx_osk_visible();
}

unsigned int wine_nx_osk_blend_copy(int width, int height, void *pixels, int stride, int full_size)
{
    if (width <= 0 || height <= 0 || stride <= 0)
        return 0;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    uint32_t generation = 0;
    RuntimeStatus status = windowing_osk_copy_blended(runtime, (uint32_t)width, (uint32_t)height,
                                                      pixels, (size_t)stride, full_size != 0, &generation);
    if (status == RUNTIME_STATUS_NOT_FOUND)
        return copy_full_screen_osk(runtime, width, height, pixels, (size_t)stride, false);
    report_display_error(runtime, status, "wine_bridge: translucent on-screen keyboard copy failed");
    return generation;
}

void wine_nx_pointer_follow(int x, int y)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    report_display_error(runtime, windowing_pointer_follow(runtime, x, y), "wine_bridge: pointer follow failed");
}

int wine_nx_pointer_poll(int *x, int *y, unsigned int *buttons)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    WindowingPointer pointer = {0};
    RuntimeStatus status = windowing_pointer_poll(runtime, &pointer);
    report_display_error(runtime, status, "wine_bridge: pointer poll failed");
    wine_bridge_display_settings_poll(runtime);
    if (x)
        *x = pointer.x;
    if (y)
        *y = pointer.y;
    if (buttons)
        *buttons = pointer.buttons;
    return pointer.moved;
}

void wine_nx_pointer_set_pos(int x, int y)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    RuntimeStatus status = windowing_pointer_set_position(runtime, x, y);
    report_display_error(runtime, status, "wine_bridge: pointer warp failed");
    if (status == RUNTIME_STATUS_OK)
        wine_nx_fb_present();
}

unsigned int wine_nx_thread_pipeline_begin(void)
{
#if CARAFE_ENABLE_ORCHESTRATOR
    RuntimeContext *runtime = wine_bridge_active_runtime();
    uint32_t token = 0;
    bool suppressed = wine_bridge_suppress_lock_wait_tracking(true);
    RuntimeStatus status = orchestrator_current_pipeline_begin(runtime, &token);
    (void)wine_bridge_suppress_lock_wait_tracking(suppressed);
    report_display_error(runtime, status, "wine_bridge: pipeline affinity acquisition failed");
    return token;
#else
    return 0;
#endif
}

void wine_nx_thread_pipeline_end(unsigned int token)
{
#if CARAFE_ENABLE_ORCHESTRATOR
    RuntimeContext *runtime = wine_bridge_active_runtime();
    bool suppressed = wine_bridge_suppress_lock_wait_tracking(true);
    RuntimeStatus status = orchestrator_current_pipeline_end(runtime, token);
    (void)wine_bridge_suppress_lock_wait_tracking(suppressed);
    report_display_error(runtime, status, "wine_bridge: pipeline affinity restoration failed");
#else
    (void)token;
#endif
}
