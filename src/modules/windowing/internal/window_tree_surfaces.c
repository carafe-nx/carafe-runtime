#include "window_tree_internal.h"

static void unlink_publication(WindowingPublication *publication)
{
    if (publication->previous_link) {
        *publication->previous_link = publication->next;
        if (publication->next) {
            publication->next->previous_link = publication->previous_link;
        }
        publication->previous_link = NULL;
        publication->next = NULL;
    }
}

void windowing_tree_drop_surfaces_locked(WindowingWindow *window)
{
    for (size_t backend = 0; backend < WINDOWING_SURFACE_VULKAN; ++backend) {
        unlink_publication(&window->publications[backend]);
    }
}

static bool valid_surface_kind(WindowingSurfaceKind kind)
{
    return kind >= WINDOWING_SURFACE_GDI && kind <= WINDOWING_SURFACE_VULKAN;
}

RuntimeStatus windowing_publish_surface(RuntimeContext *context, GuestProcess *process, WindowingHandle handle,
                                        WindowingSurfaceKind kind, uint64_t token, uint64_t *out_publication)
{
    if (!valid_surface_kind(kind) || !token || !out_publication) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingState *state = guest->state;
    WindowingWindow *window = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_WINDOW);
    if (!window) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (state->next_publication == UINT64_MAX) {
        status = RUNTIME_STATUS_LIMIT_REACHED;
    } else {
        WindowingPublication *publication = &window->publications[kind - WINDOWING_SURFACE_GDI];
        unlink_publication(publication);
        publication->window = window;
        publication->surface = (WindowingSurface){ guest->process_id, handle, kind, token, ++state->next_publication };
        publication->next = state->publications;
        publication->previous_link = &state->publications;
        if (state->publications) {
            state->publications->previous_link = &publication->next;
        }
        state->publications = publication;
        *out_publication = publication->surface.publication;
    }
    windowing_unlock_state(state);
    return status;
}

RuntimeStatus windowing_withdraw_surface(RuntimeContext *context, GuestProcess *process, const WindowingSurface *surface)
{
    if (!surface || !valid_surface_kind(surface->kind) || !surface->token || !surface->publication) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingWindow *window = windowing_lookup_handle(guest, surface->window, WINDOWING_OBJECT_WINDOW);
    WindowingPublication *publication = window ? &window->publications[surface->kind - WINDOWING_SURFACE_GDI] : NULL;
    if (!publication || !publication->previous_link || publication->surface.publication != surface->publication ||
        publication->surface.token != surface->token || surface->process_id != guest->process_id) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        unlink_publication(publication);
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_active_surface(RuntimeContext *context, WindowingSurface *out_surface)
{
    if (!out_surface) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(context, &state);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingPublication *publication = state->publications;
    while (publication && !windowing_window_visible(publication->window)) {
        publication = publication->next;
    }
    if (publication) {
        *out_surface = publication->surface;
    } else {
        status = RUNTIME_STATUS_NOT_FOUND;
    }
    windowing_unlock_state(state);
    return status;
}
