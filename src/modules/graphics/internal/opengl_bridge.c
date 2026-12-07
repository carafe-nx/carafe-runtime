#include "graphics_internal.h"

static RuntimeStatus acquire_window(RuntimeContext *runtime, const GraphicsWindowRequest *request,
                                    void **out_native_window)
{
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock_for_screen_claim(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;

    void *native_window = NULL;
    if (!engine->backend.get_window) {
        status = RUNTIME_STATUS_NOT_SUPPORTED;
    } else if (engine->screen_source != GRAPHICS_SURFACE_NONE) {
        status = RUNTIME_STATUS_BUSY;
    } else {
        status = engine->backend.get_window(engine->backend_context, &native_window);
        if (status == RUNTIME_STATUS_OK && !native_window)
            status = RUNTIME_STATUS_INTERNAL_ERROR;
        if (status == RUNTIME_STATUS_OK)
            status = graphics_claim_screen(engine, request, native_window, GRAPHICS_SURFACE_OPENGL);
        if (status == RUNTIME_STATUS_OK)
            *out_native_window = native_window;
    }
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_gl_acquire_window(RuntimeContext *runtime, const GraphicsWindowRequest *request,
                                         void **out_native_window)
{
    if (!request || !graphics_window_valid(request->window) || !request->width || !request->height ||
        !out_native_window)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return acquire_window(runtime, request, out_native_window);
}

RuntimeStatus graphics_gl_acquire_display(RuntimeContext *runtime, GuestProcess *process, void **out_native_window)
{
    if (!process || !out_native_window)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    const GraphicsWindowRequest request = {
        .window = {.process = process}, .width = GRAPHICS_DISPLAY_WIDTH, .height = GRAPHICS_DISPLAY_HEIGHT
    };
    return acquire_window(runtime, &request, out_native_window);
}

static RuntimeStatus release_window(RuntimeContext *runtime, GraphicsWindow window)
{
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (engine->screen_source != GRAPHICS_SURFACE_OPENGL || !graphics_windows_equal(engine->screen.window, window)) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (engine->presenting) {
        status = RUNTIME_STATUS_BUSY;
    } else {
        graphics_yield_screen(engine);
        graphics_publish_fallback(engine);
    }
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_gl_release_window(RuntimeContext *runtime, GraphicsWindow window)
{
    return graphics_window_valid(window) ? release_window(runtime, window) : RUNTIME_STATUS_INVALID_ARGUMENT;
}

RuntimeStatus graphics_gl_release_display(RuntimeContext *runtime, GuestProcess *process)
{
    return process ? release_window(runtime, (GraphicsWindow){.process = process}) : RUNTIME_STATUS_INVALID_ARGUMENT;
}
