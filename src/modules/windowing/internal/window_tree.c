#include <string.h>

#include "window_tree_internal.h"

bool windowing_window_visible(const WindowingWindow *window)
{
    for (; window; window = window->parent) {
        if (!window->visible) {
            return false;
        }
    }
    return true;
}

bool windowing_is_descendant(const WindowingWindow *window, const WindowingWindow *ancestor)
{
    for (; window; window = window->parent) {
        if (window == ancestor) {
            return true;
        }
    }
    return false;
}

WindowingWindow *windowing_tree_next_in_subtree_locked(WindowingWindow *root, WindowingWindow *window,
                                                       bool descend)
{
    if (descend && window->children) {
        return window->children;
    }
    while (window != root) {
        if (window->sibling) {
            return window->sibling;
        }
        window = window->parent;
    }
    return NULL;
}

static void link_sibling(WindowingWindow *window, WindowingWindow **head)
{
    window->sibling_link = head;
    window->sibling = *head;
    if (*head) {
        (*head)->sibling_link = &window->sibling;
    }
    *head = window;
}

static void unlink_sibling(WindowingWindow *window)
{
    *window->sibling_link = window->sibling;
    if (window->sibling) {
        window->sibling->sibling_link = window->sibling_link;
    }
}

RuntimeStatus windowing_reparent_locked(WindowingWindow *window, WindowingWindow *parent)
{
    if (!window->parent || window->system_window ||
        (parent && (parent->thread->desktop != window->thread->desktop ||
                    windowing_is_descendant(parent, window))))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (window->parent != parent) {
        windowing_attach_parent_thread_locked(window, false);
        unlink_sibling(window);
        window->parent = parent;
        link_sibling(window, parent ? &parent->children : &window->thread->desktop->roots);
        windowing_attach_parent_thread_locked(window, true);
        windowing_queue_refresh(window->thread, 0);
    }
    return RUNTIME_STATUS_OK;
}

static void link_window(WindowingGuest *guest, WindowingWindow *window, WindowingWindow *parent)
{
    window->parent = parent;
    link_sibling(window, parent ? &parent->children : &window->thread->desktop->roots);
    window->previous_link = &guest->windows;
    window->next = guest->windows;
    if (window->next) {
        window->next->previous_link = &window->next;
    }
    guest->windows = window;
    ++window->thread->window_count;
}

RuntimeStatus windowing_create_window_locked(WindowingGuest *guest, const WindowingCreateWindow *request,
                                             WindowingWindow **out_window)
{
    WindowingWindow *parent = NULL;
    if (request->parent) {
        parent = windowing_lookup_handle(guest, request->parent, WINDOWING_OBJECT_WINDOW);
        if (!parent) {
            return RUNTIME_STATUS_NOT_FOUND;
        }
    }
    WindowingThread *thread;
    RuntimeStatus status = windowing_thread_get(guest, request->thread_id, &thread);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (parent && parent->thread->desktop != thread->desktop) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    WindowingWindow *window = calloc(1, sizeof(*window));
    if (!window) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    status = windowing_allocate_handle(guest, &window->object, WINDOWING_OBJECT_WINDOW);
    if (status != RUNTIME_STATUS_OK) {
        free(window);
        return status;
    }
    window->thread = thread;
    window->bounds = request->bounds;
    window->client_bounds = request->bounds;
    window->visible_bounds = request->bounds;
    window->surface_bounds = request->bounds;
    window->visible = request->visible;
    link_window(guest, window, parent);
    windowing_attach_parent_thread_locked(window, true);
    *out_window = window;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_create_window(RuntimeContext *context, GuestProcess *process,
                                     const WindowingCreateWindow *request, WindowingHandle *out_window)
{
    if (!request || !out_window || !windowing_tree_valid_bounds(request->bounds)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        WindowingWindow *window;
        status = windowing_create_window_locked(guest, request, &window);
        if (status == RUNTIME_STATUS_OK)
            *out_window = window->object.handle;
        windowing_unlock_state(guest->state);
    }
    return status;
}

RuntimeStatus windowing_get_window(RuntimeContext *context, GuestProcess *process, WindowingHandle handle,
                                  WindowingWindowInfo *out_window)
{
    if (!out_window) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingWindow *window = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_WINDOW);
    if (window) {
        *out_window = (WindowingWindowInfo){
            .window = { window->thread->thread_id, windowing_tree_handle(window->parent),
                        window->bounds, window->visible },
            .desktop = window->thread->desktop->object.handle,
            .first_child = windowing_tree_handle(window->children),
            .next_sibling = windowing_tree_handle(window->sibling)
        };
    } else {
        status = RUNTIME_STATUS_NOT_FOUND;
    }
    windowing_unlock_state(guest->state);
    return status;
}

static void destroy_window(WindowingWindow *window)
{
    windowing_attach_parent_thread_locked(window, false);
    windowing_tree_drop_surfaces_locked(window);
    unlink_sibling(window);
    *window->previous_link = window->next;
    if (window->next) {
        window->next->previous_link = window->previous_link;
    }
    --window->thread->window_count;
    windowing_clipboard_drop_window(window);
    windowing_queue_drop_window(window);
    windowing_drop_user_window(window);
    windowing_close_handle(&window->object);
    free(window->paint_rectangles);
    free(window);
}

void windowing_destroy_window_tree(WindowingWindow *root)
{
    WindowingWindow *window = root;
    for (;;) {
        if (window->children) {
            window = window->children;
            continue;
        }
        bool last = window == root;
        WindowingWindow *parent = window->parent;
        destroy_window(window);
        if (last) {
            return;
        }
        window = parent;
    }
}

void windowing_detach_foreign_children(WindowingWindow *window)
{
    for (WindowingWindow *child = window->children; child;) {
        WindowingWindow *next = child->sibling;
        if (child->thread != window->thread) {
            windowing_attach_parent_thread_locked(child, false);
            unlink_sibling(child);
            child->parent = NULL;
            link_sibling(child, &child->thread->desktop->roots);
            windowing_queue_refresh(child->thread, 0);
        }
        child = next;
    }
}

RuntimeStatus windowing_destroy_window(RuntimeContext *context, GuestProcess *process, WindowingHandle handle)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingWindow *window = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_WINDOW);
    if (window) {
        windowing_destroy_window_tree(window);
    } else {
        status = RUNTIME_STATUS_NOT_FOUND;
    }
    windowing_unlock_state(guest->state);
    return status;
}

static bool translate_window_geometry(WindowingWindowGeometry *geometry, WindowingOffset offset)
{
    return windowing_tree_translate_bounds(geometry->window, offset, &geometry->window) &&
           windowing_tree_translate_bounds(geometry->client, offset, &geometry->client) &&
           windowing_tree_translate_bounds(geometry->visible, offset, &geometry->visible) &&
           windowing_tree_translate_bounds(geometry->surface, offset, &geometry->surface);
}

static WindowingWindowGeometry window_geometry(const WindowingWindow *window)
{
    return (WindowingWindowGeometry){window->bounds, window->client_bounds, window->visible_bounds,
                                    window->surface_bounds, window->surface_flags};
}

static void set_window_geometry(WindowingWindow *window, WindowingWindowGeometry geometry)
{
    window->bounds = geometry.window;
    window->client_bounds = geometry.client;
    window->visible_bounds = geometry.visible;
    window->surface_bounds = geometry.surface;
    window->surface_flags = geometry.surface_flags;
}

static RuntimeStatus move_window(WindowingWindow *window, WindowingWindowGeometry geometry, bool visible)
{
    WindowingRectangle old_bounds = window->bounds;
    WindowingOffset offset = {(int64_t)geometry.client.left - window->client_bounds.left,
                              (int64_t)geometry.client.top - window->client_bounds.top};
    if (offset.horizontal || offset.vertical) {
        for (WindowingWindow *child = window->children; child;
             child = windowing_tree_next_in_subtree_locked(window, child, true)) {
            WindowingWindowGeometry translated = window_geometry(child);
            if (!translate_window_geometry(&translated, offset))
                return RUNTIME_STATUS_LIMIT_REACHED;
        }
        for (WindowingWindow *child = window->children; child;
             child = windowing_tree_next_in_subtree_locked(window, child, true)) {
            WindowingWindowGeometry translated = window_geometry(child);
            if (!translate_window_geometry(&translated, offset))
                abort();
            set_window_geometry(child, translated);
            windowing_tree_reset_paint_bounds_locked(child);
        }
    }
    windowing_tree_reset_paint_bounds_locked(window);
    set_window_geometry(window, geometry);
    window->visible = visible;
    window->style = (window->style & ~WINDOWING_STYLE_VISIBLE) | (visible ? WINDOWING_STYLE_VISIBLE : 0);
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (window->parent)
        status = windowing_tree_invalidate_locked(window->parent, old_bounds,
                                                  WINDOWING_PAINT_ERASE | WINDOWING_PAINT_CHILDREN);
    if (visible && status == RUNTIME_STATUS_OK)
        status = windowing_tree_invalidate_locked(window, geometry.window,
                                                  WINDOWING_PAINT_FRAME | WINDOWING_PAINT_ERASE | WINDOWING_PAINT_CHILDREN);
    for (WindowingWindow *changed = window; changed;
         changed = windowing_tree_next_in_subtree_locked(window, changed, true)) {
        if (!visible) {
            changed->paint.flags = 0;
            windowing_tree_reset_paint_bounds_locked(changed);
        }
        windowing_queue_refresh(changed->thread, 0);
    }
    return status;
}

RuntimeStatus windowing_change_visibility(WindowingWindow *window, bool visible)
{
    if (window->visible == visible)
        return RUNTIME_STATUS_OK;
    return move_window(window, window_geometry(window), visible);
}

RuntimeStatus windowing_position_window(RuntimeContext *context, GuestProcess *process, WindowingHandle handle,
                                       WindowingRectangle bounds, bool visible)
{
    if (!windowing_tree_valid_bounds(bounds)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingWindow *window = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_WINDOW);
    if (!window) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (window->visible != visible || window->bounds.left != bounds.left ||
               window->bounds.right != bounds.right || window->bounds.top != bounds.top ||
               window->bounds.bottom != bounds.bottom) {
        status = move_window(window, (WindowingWindowGeometry){bounds, bounds, bounds, bounds, 0}, visible);
    }
    windowing_unlock_state(guest->state);
    return status;
}

WindowingWindow *windowing_tree_clipping_window_locked(WindowingWindow *window)
{
    while (!(window->surface_flags & WINDOWING_WINDOW_PAINT_SURFACE) &&
           window->parent && !window->parent->system_window)
        window = window->parent;
    return window;
}

static void restack_window(WindowingWindow *window, WindowingStackOrder order, WindowingWindow *previous)
{
    enum { WINDOWING_STYLE_TOPMOST = 0x00000008 };
    if (order == WINDOWING_STACK_UNCHANGED || previous == window)
        return;
    if (order == WINDOWING_STACK_NOT_TOPMOST && !(window->extended_style & WINDOWING_STYLE_TOPMOST))
        return;
    WindowingWindow **siblings = window->parent ? &window->parent->children : &window->thread->desktop->roots;
    unlink_sibling(window);
    if (order == WINDOWING_STACK_TOPMOST)
        window->extended_style |= WINDOWING_STYLE_TOPMOST;
    if (order == WINDOWING_STACK_NOT_TOPMOST || order == WINDOWING_STACK_BOTTOM)
        window->extended_style &= ~WINDOWING_STYLE_TOPMOST;
    if (previous) {
        siblings = &previous->sibling;
        if (!(previous->extended_style & WINDOWING_STYLE_TOPMOST))
            window->extended_style &= ~WINDOWING_STYLE_TOPMOST;
        else if (*siblings && ((*siblings)->extended_style & WINDOWING_STYLE_TOPMOST))
            window->extended_style |= WINDOWING_STYLE_TOPMOST;
    } else {
        while (*siblings && (order == WINDOWING_STACK_BOTTOM ||
               (!(window->extended_style & WINDOWING_STYLE_TOPMOST) &&
                ((*siblings)->extended_style & WINDOWING_STYLE_TOPMOST))))
            siblings = &(*siblings)->sibling;
    }
    link_sibling(window, siblings);
}

RuntimeStatus windowing_position_user_window(RuntimeContext *context, GuestProcess *process, WindowingHandle handle,
                                            WindowingWindowGeometry geometry, bool show, bool hide,
                                            WindowingStackOrder order, WindowingHandle after, WindowingHandle *surface)
{
    if (!surface || !windowing_tree_valid_bounds(geometry.window) || !windowing_tree_valid_bounds(geometry.client) ||
        !windowing_tree_valid_bounds(geometry.visible) || !windowing_tree_valid_bounds(geometry.surface) ||
        order < WINDOWING_STACK_UNCHANGED || order > WINDOWING_STACK_AFTER)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *surface = SERVER_HANDLE_INVALID;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingWindow *window = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_WINDOW);
    WindowingWindow *previous = order == WINDOWING_STACK_AFTER ?
        windowing_lookup_handle(guest, after, WINDOWING_OBJECT_WINDOW) : NULL;
    if (!window || (order == WINDOWING_STACK_AFTER && !previous)) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (previous && (previous->parent != window->parent || previous->thread->desktop != window->thread->desktop)) {
        status = RUNTIME_STATUS_INVALID_ARGUMENT;
    } else {
        WindowingRectangle parent = window->parent ? window->parent->client_bounds : (WindowingRectangle){0};
        if (!translate_window_geometry(&geometry, (WindowingOffset){parent.left, parent.top})) {
            status = RUNTIME_STATUS_LIMIT_REACHED;
        } else {
            WindowingWindowGeometry old = window_geometry(window);
            bool visible = !hide && (show || window->visible);
            if (visible != window->visible || memcmp(&old, &geometry, sizeof(old)))
                status = move_window(window, geometry, visible);
            else if (show && visible)
                status = windowing_tree_invalidate_locked(window, geometry.window,
                                                          WINDOWING_PAINT_FRAME | WINDOWING_PAINT_ERASE | WINDOWING_PAINT_CHILDREN);
            if (status == RUNTIME_STATUS_OK)
                restack_window(window, order, previous);
            WindowingWindow *top = windowing_tree_clipping_window_locked(window);
            if (status == RUNTIME_STATUS_OK && (top->surface_flags & WINDOWING_WINDOW_PAINT_SURFACE) &&
                windowing_window_visible(top))
                *surface = windowing_tree_handle(top);
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}
