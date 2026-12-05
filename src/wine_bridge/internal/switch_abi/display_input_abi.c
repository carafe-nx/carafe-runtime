#include <limits.h>

#include "../horizon-wine/source/compositor.h"
#include "../horizon-wine/source/input_events.h"
#include "../horizon-wine/source/osk.h"
#include "../horizon-wine/source/thread_profile.h"

#include "logging.h"
#include "windowing.h"
#include "wine_bridge.h"

extern RuntimeContext *wine_bridge_active_runtime(void);
extern GuestProcess *wine_bridge_current_process(void);

enum { WINE_NX_RESTACK_CAPACITY = 256 };

_Static_assert(INPUT_KEY_EVENT_MAX == WINDOWING_DISPLAY_KEY_EVENTS, "Wine input event capacity");
_Static_assert(UINT_MAX == UINT32_MAX && INT_MAX == INT32_MAX, "Wine display ABI integer width");

static void report_display_error(RuntimeContext *runtime, RuntimeStatus status, const char *operation)
{
    if (runtime && status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND &&
        status != RUNTIME_STATUS_NOT_SUPPORTED && status != RUNTIME_STATUS_BUSY)
        (void)logging_write(runtime, operation);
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

static uint64_t overlay_generation(void *context)
{
    uint64_t generation = 0;
    RuntimeStatus status = windowing_display_generation(context, &generation);
    report_display_error(context, status, "wine_bridge: display overlay generation unavailable");
    return generation;
}

static void draw_overlay(void *context, const GraphicsFramebuffer *frame, GraphicsDisplayBounds *out_bounds)
{
    WindowingRectangle bounds = {0};
    RuntimeStatus status = windowing_draw_display(context, frame->pixels, frame->width, frame->height,
                                                  frame->stride_pixels, out_bounds ? &bounds : NULL);
    report_display_error(context, status, "wine_bridge: display overlay draw failed");
    if (out_bounds)
        *out_bounds = (GraphicsDisplayBounds){(uint32_t)bounds.left, (uint32_t)bounds.top,
                                             (uint32_t)bounds.right, (uint32_t)bounds.bottom};
}

static GraphicsDisplayOverlay display_overlay(RuntimeContext *runtime)
{
    return (GraphicsDisplayOverlay){.generation = overlay_generation, .draw = draw_overlay, .context = runtime};
}

int wine_nx_compositor_enabled(void)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    const GraphicsDisplayOverlay overlay = display_overlay(runtime);
    RuntimeStatus status = graphics_compositor_start(runtime, &overlay);
    report_display_error(runtime, status, "wine_bridge: compositor startup failed");
    return status == RUNTIME_STATUS_OK;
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

void *wine_nx_gl_acquire_window(void)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    void *window = NULL;
    RuntimeStatus status = graphics_gl_acquire_display(runtime, wine_bridge_current_process(), &window);
    report_display_error(runtime, status, "wine_bridge: OpenGL display acquisition failed");
    return window;
}

void wine_nx_gl_release_window(void)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    RuntimeStatus status = graphics_gl_release_display(runtime, wine_bridge_current_process());
    report_display_error(runtime, status, "wine_bridge: OpenGL display release failed");
    if (status == RUNTIME_STATUS_OK)
        wine_nx_fb_present();
}

void wine_nx_cursor_show(int visible)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    RuntimeStatus status = windowing_set_cursor_visible(runtime, visible != 0);
    report_display_error(runtime, status, "wine_bridge: cursor visibility update failed");
    if (status == RUNTIME_STATUS_OK)
        wine_nx_fb_present();
}

void wine_nx_input_take(struct input_snapshot *out)
{
    if (!out)
        return;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    WindowingDisplayInput input;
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

unsigned int wine_nx_osk_copy(int screen_width, int screen_height, void *pixels, int stride, int rgba)
{
    if (screen_width <= 0 || screen_height <= 0 || stride <= 0)
        return 0;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    uint32_t generation = 0;
    RuntimeStatus status = windowing_osk_copy(runtime, (uint32_t)screen_width, (uint32_t)screen_height,
                                              pixels, (size_t)stride, rgba != 0, &generation);
    report_display_error(runtime, status, "wine_bridge: on-screen keyboard copy failed");
    return generation;
}

int wine_nx_osk_frame(int screen_width, int screen_height, struct wine_nx_osk_frame *frame)
{
    if (!frame || screen_width <= 0 || screen_height <= 0)
        return 0;
    WindowingOskFrame overlay;
    if (windowing_osk_frame(wine_bridge_active_runtime(), (uint32_t)screen_width, (uint32_t)screen_height,
                            &overlay) != RUNTIME_STATUS_OK)
        return 0;
    *frame = (struct wine_nx_osk_frame){overlay.x, overlay.y, (int)overlay.width, (int)overlay.height,
                                      overlay.generation};
    return 1;
}

int wine_nx_osk_visible(void)
{
    WindowingOskState state;
    return windowing_get_osk(wine_bridge_active_runtime(), &state) == RUNTIME_STATUS_OK && state.visible;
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
    RuntimeStatus status = orchestrator_current_pipeline_begin(runtime, &token);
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
    report_display_error(runtime, orchestrator_current_pipeline_end(runtime, token),
                         "wine_bridge: pipeline affinity restoration failed");
#else
    (void)token;
#endif
}
