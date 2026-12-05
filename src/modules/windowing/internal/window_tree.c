#include "windowing_internal.h"

static bool empty_rectangle(WindowingRectangle bounds)
{
    return bounds.left >= bounds.right || bounds.top >= bounds.bottom;
}

static bool valid_bounds(WindowingRectangle bounds)
{
    return bounds.left <= bounds.right && bounds.top <= bounds.bottom;
}

typedef struct WindowingOffset {
    int64_t horizontal, vertical;
} WindowingOffset;

static bool translate_bounds(WindowingRectangle source, WindowingOffset offset, WindowingRectangle *out_bounds)
{
    int64_t left = source.left + offset.horizontal;
    int64_t top = source.top + offset.vertical;
    int64_t right = source.right + offset.horizontal;
    int64_t bottom = source.bottom + offset.vertical;
    if (left < INT32_MIN || top < INT32_MIN || right > INT32_MAX || bottom > INT32_MAX) {
        return false;
    }
    *out_bounds = (WindowingRectangle){ (int32_t)left, (int32_t)top, (int32_t)right, (int32_t)bottom };
    return true;
}

static WindowingRectangle intersect(WindowingRectangle first, WindowingRectangle second)
{
    return (WindowingRectangle){
        first.left > second.left ? first.left : second.left,
        first.top > second.top ? first.top : second.top,
        first.right < second.right ? first.right : second.right,
        first.bottom < second.bottom ? first.bottom : second.bottom
    };
}

static WindowingRectangle combine(WindowingRectangle first, WindowingRectangle second)
{
    return (WindowingRectangle){
        first.left < second.left ? first.left : second.left,
        first.top < second.top ? first.top : second.top,
        first.right > second.right ? first.right : second.right,
        first.bottom > second.bottom ? first.bottom : second.bottom
    };
}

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
    window->visible = request->visible;
    link_window(guest, window, parent);
    *out_window = window;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_create_window(RuntimeContext *context, GuestProcess *process,
                                     const WindowingCreateWindow *request, WindowingHandle *out_window)
{
    if (!request || !out_window || !valid_bounds(request->bounds)) {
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

static WindowingHandle handle_of(const WindowingWindow *window)
{
    return window ? window->object.handle : SERVER_HANDLE_INVALID;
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
            .window = { window->thread->thread_id, handle_of(window->parent), window->bounds, window->visible },
            .desktop = window->thread->desktop->object.handle,
            .first_child = handle_of(window->children),
            .next_sibling = handle_of(window->sibling)
        };
    } else {
        status = RUNTIME_STATUS_NOT_FOUND;
    }
    windowing_unlock_state(guest->state);
    return status;
}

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

static void destroy_window(WindowingWindow *window)
{
    for (size_t backend = 0; backend < WINDOWING_SURFACE_VULKAN; ++backend) {
        unlink_publication(&window->publications[backend]);
    }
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

bool windowing_paint_pending(const WindowingWindow *window)
{
    return window->paint.has_bounds || (window->paint.flags & WINDOWING_PAINT_INTERNAL);
}

static bool paint_blocked(const WindowingWindow *window, const WindowingWindow *filter)
{
    if (window == filter) {
        return false;
    }
    for (const WindowingWindow *parent = window->parent; parent; parent = parent->parent) {
        if (parent->thread == window->thread && windowing_paint_pending(parent)) {
            return true;
        }
        if (parent == filter) {
            break;
        }
    }
    return false;
}

WindowingWindow *windowing_find_paint(const WindowingThread *thread, WindowingHandle requested)
{
    WindowingWindow *filter = NULL;
    if (requested) {
        filter = windowing_lookup_handle(thread->guest, requested, WINDOWING_OBJECT_WINDOW);
        if (!filter) {
            return NULL;
        }
    }
    for (WindowingWindow *window = thread->guest->windows; window; window = window->next) {
        if (window->thread == thread && windowing_paint_pending(window) && windowing_window_visible(window) &&
            (!filter || windowing_is_descendant(window, filter)) && !paint_blocked(window, filter)) {
            return window;
        }
    }
    return NULL;
}

static void mark_paint(WindowingWindow *window, WindowingRectangle bounds, uint32_t flags)
{
    if (window->system_window)
        return;
    bool has_bounds = !empty_rectangle(bounds);
    if (has_bounds) {
        window->paint.bounds = window->paint.has_bounds ? combine(window->paint.bounds, bounds) : bounds;
        window->paint.flags |= flags & (WINDOWING_PAINT_ERASE | WINDOWING_PAINT_FRAME);
        window->paint.has_bounds = true;
    }
    window->paint.flags |= flags & WINDOWING_PAINT_INTERNAL;
    if ((has_bounds || (flags & WINDOWING_PAINT_INTERNAL)) && windowing_window_visible(window)) {
        windowing_queue_refresh(window->thread, WINDOWING_QUEUE_PAINT);
    }
}

static WindowingWindow *next_in_subtree(WindowingWindow *root, WindowingWindow *window, bool descend)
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

static WindowingRectangle clip_to_ancestors(const WindowingWindow *window, WindowingRectangle dirty)
{
    for (; window && !empty_rectangle(dirty); window = window->parent) {
        dirty = intersect(dirty, window->bounds);
    }
    return dirty;
}

static void invalidate_window(WindowingWindow *root, WindowingRectangle dirty, uint32_t flags)
{
    dirty = clip_to_ancestors(root, dirty);
    mark_paint(root, dirty, flags);
    if (!(flags & WINDOWING_PAINT_CHILDREN) || empty_rectangle(dirty)) {
        return;
    }
    WindowingWindow *child = root->children;
    while (child) {
        WindowingRectangle child_dirty = clip_to_ancestors(child, dirty);
        bool exposed = child->visible && !empty_rectangle(child_dirty);
        if (exposed) {
            mark_paint(child, child_dirty, WINDOWING_PAINT_ERASE | WINDOWING_PAINT_FRAME);
        }
        child = next_in_subtree(root, child, exposed);
    }
}

static bool can_translate_children(WindowingWindow *window, WindowingOffset offset)
{
    for (WindowingWindow *child = window->children; child; child = next_in_subtree(window, child, true)) {
        WindowingRectangle translated;
        if (!translate_bounds(child->bounds, offset, &translated)) {
            return false;
        }
    }
    return true;
}

static void reset_paint_bounds(WindowingWindow *window)
{
    window->paint = (WindowingPaint){ .flags = window->paint.flags & WINDOWING_PAINT_INTERNAL };
}

static RuntimeStatus move_window(WindowingWindow *window, WindowingRectangle bounds, bool visible)
{
    WindowingRectangle old_bounds = window->bounds;
    WindowingOffset offset = { (int64_t)bounds.left - old_bounds.left, (int64_t)bounds.top - old_bounds.top };
    if (offset.horizontal || offset.vertical) {
        if (!can_translate_children(window, offset)) {
            return RUNTIME_STATUS_LIMIT_REACHED;
        }
        for (WindowingWindow *child = window->children; child; child = next_in_subtree(window, child, true)) {
            if (!translate_bounds(child->bounds, offset, &child->bounds)) {
                abort();
            }
            reset_paint_bounds(child);
        }
    }
    reset_paint_bounds(window);
    window->bounds = bounds;
    window->visible = visible;
    if (window->parent) {
        invalidate_window(window->parent, old_bounds, WINDOWING_PAINT_ERASE | WINDOWING_PAINT_CHILDREN);
    }
    if (visible) {
        invalidate_window(window, bounds, WINDOWING_PAINT_FRAME | WINDOWING_PAINT_ERASE | WINDOWING_PAINT_CHILDREN);
    }
    for (WindowingWindow *changed = window; changed; changed = next_in_subtree(window, changed, true)) {
        windowing_queue_refresh(changed->thread, 0);
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_position_window(RuntimeContext *context, GuestProcess *process, WindowingHandle handle,
                                       WindowingRectangle bounds, bool visible)
{
    if (!valid_bounds(bounds)) {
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
        status = move_window(window, bounds, visible);
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_invalidate(RuntimeContext *context, GuestProcess *process, const WindowingInvalidation *request)
{
    uint32_t supported_flags = WINDOWING_PAINT_ERASE | WINDOWING_PAINT_FRAME |
                               WINDOWING_PAINT_INTERNAL | WINDOWING_PAINT_CHILDREN;
    if (!request || (request->flags & ~supported_flags) ||
        (!request->whole_window && !valid_bounds(request->bounds))) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingWindow *window = windowing_lookup_handle(guest, request->window, WINDOWING_OBJECT_WINDOW);
    if (window) {
        invalidate_window(window, request->whole_window ? window->bounds : request->bounds, request->flags);
    } else {
        status = RUNTIME_STATUS_NOT_FOUND;
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_take_paint(RuntimeContext *context, GuestProcess *process, WindowingHandle handle,
                                  WindowingPaint *out_paint)
{
    if (!out_paint) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingWindow *window = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_WINDOW);
    if (window) {
        *out_paint = window->paint;
        window->paint = (WindowingPaint){0};
        windowing_queue_refresh(window->thread, 0);
    } else {
        status = RUNTIME_STATUS_NOT_FOUND;
    }
    windowing_unlock_state(guest->state);
    return status;
}

static uint32_t update_bits(const WindowingPaint *paint)
{
    return paint->flags | (paint->has_bounds ? WINDOWING_PAINT_BOUNDS : 0);
}

RuntimeStatus windowing_query_paint(RuntimeContext *context, GuestProcess *process, WindowingHandle handle,
                                    WindowingHandle after, uint32_t requested, bool children, bool consume,
                                    bool can_return_bounds, WindowingHandle *out_window, WindowingPaint *out_paint)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    *out_window = 0;
    *out_paint = (WindowingPaint){0};
    WindowingWindow *root = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_WINDOW);
    WindowingWindow *previous = after ? windowing_lookup_handle(guest, after, WINDOWING_OBJECT_WINDOW) : NULL;
    if (!root || (after && !previous)) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (previous && !windowing_is_descendant(previous, root)) {
        status = RUNTIME_STATUS_INVALID_ARGUMENT;
    } else {
        WindowingWindow *window = previous ? next_in_subtree(root, previous, children) : root;
        while (window && !(update_bits(&window->paint) & requested))
            window = children ? next_in_subtree(root, window, true) : NULL;
        if (window) {
            *out_window = window->object.handle;
            *out_paint = window->paint;
            if (consume && window->paint.has_bounds && !can_return_bounds) {
                status = RUNTIME_STATUS_LIMIT_REACHED;
            } else if (consume && (requested & (WINDOWING_PAINT_BOUNDS | WINDOWING_PAINT_INTERNAL))) {
                window->paint = (WindowingPaint){0};
                windowing_queue_refresh(window->thread, 0);
            } else if (consume) {
                window->paint.flags &= ~requested;
            }
        } else if (!previous && consume && root->paint.has_bounds) {
            *out_window = root->object.handle;
            *out_paint = (WindowingPaint){.bounds = root->paint.bounds, .has_bounds = true};
            if (!can_return_bounds)
                status = RUNTIME_STATUS_LIMIT_REACHED;
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

static WindowingRectangle client_dirty(WindowingWindow *window, const WindowingRectangle *rectangles, size_t count)
{
    WindowingRectangle dirty = {0};
    WindowingOffset offset = {window->bounds.left, window->bounds.top};
    for (size_t index = 0; index < count; ++index) {
        WindowingRectangle screen;
        if (translate_bounds(rectangles[index], offset, &screen)) {
            WindowingRectangle clipped = intersect(screen, window->bounds);
            if (!empty_rectangle(clipped))
                dirty = empty_rectangle(dirty) ? clipped : combine(dirty, clipped);
        }
    }
    return count ? dirty : window->bounds;
}

RuntimeStatus windowing_redraw_client(RuntimeContext *context, GuestProcess *process, WindowingHandle handle,
                                      uint32_t flags, bool invalidate, bool validate, bool clear_internal,
                                      bool clear_erase, bool clear_frame, const WindowingRectangle *rectangles,
                                      size_t count)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingWindow *window = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_WINDOW);
    if (window) {
        if (validate)
            window->paint = (WindowingPaint){0};
        if (clear_internal)
            window->paint.flags &= ~WINDOWING_PAINT_INTERNAL;
        if (clear_erase)
            window->paint.flags &= ~WINDOWING_PAINT_ERASE;
        if (clear_frame)
            window->paint.flags &= ~WINDOWING_PAINT_FRAME;
        if (invalidate || (flags & WINDOWING_PAINT_INTERNAL))
            invalidate_window(window, invalidate ? client_dirty(window, rectangles, count) : (WindowingRectangle){0},
                              flags);
        windowing_queue_refresh(window->thread, 0);
    } else {
        status = RUNTIME_STATUS_NOT_FOUND;
    }
    windowing_unlock_state(guest->state);
    return status;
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
