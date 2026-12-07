#include "graphics_internal.h"

#include <stdlib.h>

bool graphics_window_valid(GraphicsWindow window)
{
    return window.process && window.id;
}

bool graphics_windows_equal(GraphicsWindow first, GraphicsWindow second)
{
    return first.process == second.process && first.id == second.id;
}

GraphicsWindowReservation **graphics_reservation_link(GraphicsEngine *engine, GraphicsWindow window)
{
    GraphicsWindowReservation **link = &engine->reservations;
    while (*link && !graphics_windows_equal((*link)->request.window, window))
        link = &(*link)->next;
    return link;
}

RuntimeStatus graphics_claim_screen(GraphicsEngine *engine, const GraphicsWindowRequest *request,
                                     void *native_window, GraphicsSurfaceSource source)
{
    if (engine->screen_source != GRAPHICS_SURFACE_NONE) {
        return engine->screen_source == source && graphics_windows_equal(engine->screen.window, request->window)
            ? RUNTIME_STATUS_OK : RUNTIME_STATUS_BUSY;
    }

    if (engine->display.editing)
        return RUNTIME_STATUS_BUSY;
    GraphicsWindowSurfaceObserver *observer = &engine->surface_observer;
    if (observer->suspend_compositor) {
        RuntimeStatus status = observer->suspend_compositor(observer->context);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    graphics_display_detach(engine);
    RuntimeStatus status = engine->backend.acquire_window(engine->backend_context, native_window, request);
    if (status != RUNTIME_STATUS_OK) {
        if (observer->resume_compositor)
            observer->resume_compositor(observer->context);
        engine->display.dirty = true;
        graphics_request_frame(engine);
        return status;
    }
    engine->screen = *request;
    engine->native_window = native_window;
    engine->screen_source = source;
    return RUNTIME_STATUS_OK;
}

void graphics_yield_screen(GraphicsEngine *engine)
{
    if (engine->screen_source == GRAPHICS_SURFACE_NONE)
        return;
    engine->backend.release_window(engine->backend_context, engine->native_window, engine->screen_source);
    engine->native_window = NULL;
    engine->screen = (GraphicsWindowRequest){0};
    engine->screen_source = GRAPHICS_SURFACE_NONE;
    engine->display.dirty = true;
    graphics_request_frame(engine);
    if (engine->surface_observer.resume_compositor)
        engine->surface_observer.resume_compositor(engine->surface_observer.context);
}

void graphics_publish(GraphicsEngine *engine, GraphicsWindow window, GraphicsSurfaceSource source,
                      bool primary_image)
{
    if (!primary_image && engine->active.source == source && graphics_windows_equal(engine->active.window, window))
        return;
    engine->active = (GraphicsPublication){.window = window, .source = source};
    if (engine->surface_observer.published) {
        const GraphicsPublication publication = {.window = window, .source = source, .primary_image = primary_image};
        engine->surface_observer.published(engine->surface_observer.context, &publication);
    }
}

void graphics_publish_fallback(GraphicsEngine *engine)
{
    GraphicsSurfaceSource source = engine->last_gdi.process ? GRAPHICS_SURFACE_GDI : GRAPHICS_SURFACE_NONE;
    graphics_publish(engine, engine->last_gdi, source, false);
}

static RuntimeStatus retain_reservation(GraphicsWindowReservation *reservation, const GraphicsWindowRequest *request,
                                         void **out_native_window)
{
    if (reservation->request.width != request->width || reservation->request.height != request->height)
        return RUNTIME_STATUS_BUSY;
    if (reservation->references == SIZE_MAX)
        return RUNTIME_STATUS_LIMIT_REACHED;
    ++reservation->references;
    *out_native_window = reservation->native_window;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus create_reservation(GraphicsEngine *engine, GraphicsWindowReservation **link,
                                        const GraphicsWindowRequest *request, void **out_native_window)
{
    if (!engine->backend.get_window)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    GraphicsWindowReservation *reservation = calloc(1, sizeof(*reservation));
    if (!reservation)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    RuntimeStatus status = engine->backend.get_window(engine->backend_context, &reservation->native_window);
    if (status == RUNTIME_STATUS_OK && !reservation->native_window)
        status = RUNTIME_STATUS_INTERNAL_ERROR;
    if (status != RUNTIME_STATUS_OK) {
        free(reservation);
        return status;
    }
    reservation->request = *request;
    reservation->references = 1;
    *link = reservation;
    *out_native_window = reservation->native_window;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus graphics_reserve_window(RuntimeContext *runtime, const GraphicsWindowRequest *request,
                                       void **out_native_window)
{
    if (!request || !graphics_window_valid(request->window) || !request->width || !request->height ||
        !out_native_window)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;

    GraphicsWindowReservation **link = graphics_reservation_link(engine, request->window);
    status = *link ? retain_reservation(*link, request, out_native_window)
                   : create_reservation(engine, link, request, out_native_window);
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_take_window(RuntimeContext *runtime, GraphicsWindow window)
{
    if (!graphics_window_valid(window))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock_for_screen_claim(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GraphicsWindowReservation *reservation = *graphics_reservation_link(engine, window);
    status = reservation
        ? graphics_claim_screen(engine, &reservation->request, reservation->native_window, GRAPHICS_SURFACE_VULKAN)
        : RUNTIME_STATUS_NOT_FOUND;
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_release_window(RuntimeContext *runtime, GraphicsWindow window)
{
    if (!graphics_window_valid(window))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;

    GraphicsWindowReservation **link = graphics_reservation_link(engine, window);
    GraphicsWindowReservation *reservation = *link;
    if (!reservation) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (reservation->references > 1) {
        --reservation->references;
    } else if (graphics_window_has_swapchain(engine, reservation)) {
        status = RUNTIME_STATUS_BUSY;
    } else {
        *link = reservation->next;
        free(reservation);
        if (engine->screen_source == GRAPHICS_SURFACE_VULKAN && graphics_windows_equal(engine->screen.window, window)) {
            graphics_yield_screen(engine);
            graphics_publish_fallback(engine);
        }
    }
    graphics_unlock();
    return status;
}

static RuntimeStatus displace_window(GraphicsEngine *engine, GraphicsWindow window, bool publish_fallback)
{
    if (engine->screen_source != GRAPHICS_SURFACE_VULKAN || !graphics_windows_equal(engine->screen.window, window))
        return RUNTIME_STATUS_NOT_FOUND;
    GraphicsWindowReservation *reservation = *graphics_reservation_link(engine, window);
    RuntimeStatus status = graphics_retire_swapchains(engine, reservation);
    if (status == RUNTIME_STATUS_OK) {
        reservation->primary_pending = false;
        graphics_yield_screen(engine);
        if (publish_fallback)
            graphics_publish_fallback(engine);
    }
    return status;
}

RuntimeStatus graphics_displace_screen(RuntimeContext *runtime, GraphicsWindow window)
{
    if (!graphics_window_valid(window))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = displace_window(engine, window, true);
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_publish_gdi(RuntimeContext *runtime, GraphicsWindow window)
{
    if (!graphics_window_valid(window))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (engine->screen_source == GRAPHICS_SURFACE_VULKAN && graphics_windows_equal(engine->screen.window, window))
        status = displace_window(engine, window, false);
    if (status == RUNTIME_STATUS_OK || status == RUNTIME_STATUS_BUSY) {
        engine->last_gdi = window;
        if (engine->screen_source == GRAPHICS_SURFACE_NONE)
            graphics_publish(engine, window, GRAPHICS_SURFACE_GDI, false);
    }
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_active_surface(RuntimeContext *runtime, GraphicsPublication *out_publication)
{
    if (!out_publication)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    *out_publication = engine->active;
    graphics_unlock();
    return RUNTIME_STATUS_OK;
}

RuntimeStatus graphics_screen_source(RuntimeContext *runtime, GraphicsSurfaceSource *out_source)
{
    if (!out_source)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    *out_source = engine->screen_source;
    graphics_unlock();
    return RUNTIME_STATUS_OK;
}

void graphics_surface_cleanup(GraphicsEngine *engine, GuestProcess *process)
{
    if (!process || engine->last_gdi.process == process)
        engine->last_gdi = (GraphicsWindow){0};

    GraphicsWindowReservation **link = &engine->reservations;
    while (*link) {
        GraphicsWindowReservation *reservation = *link;
        if (process && reservation->request.window.process != process) {
            link = &reservation->next;
            continue;
        }
        graphics_forget_swapchains(engine, reservation);
        *link = reservation->next;
        free(reservation);
    }

    if (!process || engine->screen.window.process == process)
        graphics_yield_screen(engine);
    if (engine->screen_source == GRAPHICS_SURFACE_NONE || !process || engine->active.window.process == process)
        graphics_publish_fallback(engine);
}
