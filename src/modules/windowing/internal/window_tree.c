#include <string.h>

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

RuntimeStatus windowing_reparent_locked(WindowingWindow *window, WindowingWindow *parent)
{
    if (!window->parent || window->system_window ||
        (parent && (parent->thread->desktop != window->thread->desktop ||
                    windowing_is_descendant(parent, window))))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (window->parent != parent) {
        unlink_sibling(window);
        window->parent = parent;
        link_sibling(window, parent ? &parent->children : &window->thread->desktop->roots);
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

enum { WINDOWING_INLINE_CLIP_RECTANGLES = 8 };

typedef struct WindowingClipRegion {
    WindowingRectangle inline_rectangles[WINDOWING_INLINE_CLIP_RECTANGLES];
    WindowingRectangle *rectangles;
    size_t count, capacity;
} WindowingClipRegion;

static RuntimeStatus append_clip_rectangle(WindowingClipRegion *region, WindowingRectangle rectangle)
{
    if (empty_rectangle(rectangle))
        return RUNTIME_STATUS_OK;
    if (!region->capacity) {
        region->rectangles = region->inline_rectangles;
        region->capacity = WINDOWING_INLINE_CLIP_RECTANGLES;
    } else if (region->count == region->capacity) {
        if (region->capacity > SIZE_MAX / sizeof(rectangle) / 2)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        size_t capacity = region->capacity * 2;
        WindowingRectangle *expanded = malloc(capacity * sizeof(rectangle));
        if (!expanded)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        memcpy(expanded, region->rectangles, region->count * sizeof(rectangle));
        if (region->rectangles != region->inline_rectangles)
            free(region->rectangles);
        region->rectangles = expanded;
        region->capacity = capacity;
    }
    region->rectangles[region->count++] = rectangle;
    return RUNTIME_STATUS_OK;
}

static void intersect_clip_rectangle(WindowingClipRegion *region, WindowingRectangle bounds)
{
    size_t written = 0;
    for (size_t index = 0; index < region->count; ++index) {
        WindowingRectangle clipped = intersect(region->rectangles[index], bounds);
        if (!empty_rectangle(clipped))
            region->rectangles[written++] = clipped;
    }
    region->count = written;
}

static void release_clip_rectangles(WindowingClipRegion *region)
{
    if (region->rectangles != region->inline_rectangles)
        free(region->rectangles);
}

static RuntimeStatus subtract_clip_rectangle(WindowingClipRegion *region, WindowingRectangle bounds);

static const WindowingRectangle *paint_rectangles(const WindowingWindow *window)
{
    return window->paint_rectangles ? window->paint_rectangles : &window->paint.bounds;
}

static RuntimeStatus store_paint_region(WindowingWindow *window, const WindowingClipRegion *region)
{
    WindowingRectangle *rectangles = NULL;
    if (region->count > 1) {
        rectangles = malloc(region->count * sizeof(*rectangles));
        if (!rectangles)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        memcpy(rectangles, region->rectangles, region->count * sizeof(*rectangles));
    }
    free(window->paint_rectangles);
    window->paint_rectangles = rectangles;
    window->paint_rectangle_count = region->count;
    window->paint.has_bounds = region->count != 0;
    window->paint.bounds = region->count ? region->rectangles[0] : (WindowingRectangle){0};
    for (size_t index = 1; index < region->count; ++index)
        window->paint.bounds = combine(window->paint.bounds, region->rectangles[index]);
    if (!region->count)
        window->paint.flags &= WINDOWING_PAINT_INTERNAL;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus add_paint_rectangle(WindowingWindow *window, WindowingRectangle bounds)
{
    WindowingRectangle overlap = intersect(window->paint.bounds, bounds);
    if (!window->paint.has_bounds || !memcmp(&overlap, &window->paint.bounds, sizeof(overlap))) {
        free(window->paint_rectangles);
        window->paint_rectangles = NULL;
        window->paint_rectangle_count = 1;
        window->paint.bounds = bounds;
        window->paint.has_bounds = true;
        return RUNTIME_STATUS_OK;
    }
    WindowingClipRegion region = {0};
    RuntimeStatus status = append_clip_rectangle(&region, bounds);
    const WindowingRectangle *existing = paint_rectangles(window);
    for (size_t index = 0; index < window->paint_rectangle_count && region.count && status == RUNTIME_STATUS_OK; ++index)
        status = subtract_clip_rectangle(&region, existing[index]);
    if (region.count && status == RUNTIME_STATUS_OK) {
        for (size_t index = 0; index < window->paint_rectangle_count && status == RUNTIME_STATUS_OK; ++index)
            status = append_clip_rectangle(&region, existing[index]);
        if (status == RUNTIME_STATUS_OK)
            status = store_paint_region(window, &region);
    }
    release_clip_rectangles(&region);
    return status;
}

static RuntimeStatus mark_paint(WindowingWindow *window, WindowingRectangle bounds, uint32_t flags)
{
    if (window->system_window)
        return RUNTIME_STATUS_OK;
    bool has_bounds = !empty_rectangle(bounds);
    if (has_bounds) {
        RuntimeStatus status = add_paint_rectangle(window, bounds);
        if (status != RUNTIME_STATUS_OK)
            return status;
        window->paint.flags |= flags & (WINDOWING_PAINT_ERASE | WINDOWING_PAINT_FRAME);
    }
    window->paint.flags |= flags & WINDOWING_PAINT_INTERNAL;
    if ((has_bounds || (flags & WINDOWING_PAINT_INTERNAL)) && windowing_window_visible(window)) {
        windowing_queue_refresh(window->thread, WINDOWING_QUEUE_PAINT);
    }
    return RUNTIME_STATUS_OK;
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

static RuntimeStatus invalidate_window(WindowingWindow *root, WindowingRectangle dirty, uint32_t flags)
{
    dirty = clip_to_ancestors(root, dirty);
    RuntimeStatus status = mark_paint(root, dirty, flags);
    if (status != RUNTIME_STATUS_OK || !(flags & WINDOWING_PAINT_CHILDREN) || empty_rectangle(dirty))
        return status;
    WindowingWindow *child = root->children;
    while (child) {
        WindowingRectangle child_dirty = clip_to_ancestors(child, dirty);
        bool exposed = child->visible && !empty_rectangle(child_dirty);
        if (exposed) {
            status = mark_paint(child, child_dirty, WINDOWING_PAINT_ERASE | WINDOWING_PAINT_FRAME);
            if (status != RUNTIME_STATUS_OK)
                return status;
        }
        child = next_in_subtree(root, child, exposed);
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus set_layered_attributes(WindowingWindow *window, const WindowingLayeredAttributes *attributes)
{
    enum { LAYERED_ALPHA = 0x02 };
    if (!(window->extended_style & WINDOWING_STYLE_LAYERED))
        return RUNTIME_STATUS_NOT_FOUND;
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (!window->has_layered_attributes)
        status = invalidate_window(window, window->bounds,
                                   WINDOWING_PAINT_CHILDREN | WINDOWING_PAINT_ERASE | WINDOWING_PAINT_FRAME);
    if (status == RUNTIME_STATUS_OK) {
        uint32_t alpha = attributes->flags & LAYERED_ALPHA ? attributes->alpha : window->layered.alpha;
        window->layered = (WindowingLayeredAttributes){attributes->color_key, alpha, attributes->flags};
        window->has_layered_attributes = true;
    }
    return status;
}

RuntimeStatus windowing_layered_attributes(RuntimeContext *context, GuestProcess *process, WindowingHandle handle,
                                          bool set, WindowingLayeredAttributes *attributes)
{
    if (!attributes)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingWindow *window = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_WINDOW);
    if (!window || (!set && !window->has_layered_attributes))
        status = RUNTIME_STATUS_NOT_FOUND;
    else if (set)
        status = set_layered_attributes(window, attributes);
    else
        *attributes = window->layered;
    windowing_unlock_state(guest->state);
    return status;
}

static bool translate_window_geometry(WindowingWindowGeometry *geometry, WindowingOffset offset)
{
    return translate_bounds(geometry->window, offset, &geometry->window) &&
           translate_bounds(geometry->client, offset, &geometry->client) &&
           translate_bounds(geometry->visible, offset, &geometry->visible) &&
           translate_bounds(geometry->surface, offset, &geometry->surface);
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

static void reset_paint_bounds(WindowingWindow *window)
{
    free(window->paint_rectangles);
    window->paint_rectangles = NULL;
    window->paint_rectangle_count = 0;
    window->paint = (WindowingPaint){ .flags = window->paint.flags & WINDOWING_PAINT_INTERNAL };
}

static RuntimeStatus move_window(WindowingWindow *window, WindowingWindowGeometry geometry, bool visible)
{
    WindowingRectangle old_bounds = window->bounds;
    WindowingOffset offset = {(int64_t)geometry.client.left - window->client_bounds.left,
                              (int64_t)geometry.client.top - window->client_bounds.top};
    if (offset.horizontal || offset.vertical) {
        for (WindowingWindow *child = window->children; child; child = next_in_subtree(window, child, true)) {
            WindowingWindowGeometry translated = window_geometry(child);
            if (!translate_window_geometry(&translated, offset))
                return RUNTIME_STATUS_LIMIT_REACHED;
        }
        for (WindowingWindow *child = window->children; child; child = next_in_subtree(window, child, true)) {
            WindowingWindowGeometry translated = window_geometry(child);
            if (!translate_window_geometry(&translated, offset))
                abort();
            set_window_geometry(child, translated);
            reset_paint_bounds(child);
        }
    }
    reset_paint_bounds(window);
    set_window_geometry(window, geometry);
    window->visible = visible;
    window->style = (window->style & ~WINDOWING_STYLE_VISIBLE) | (visible ? WINDOWING_STYLE_VISIBLE : 0);
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (window->parent)
        status = invalidate_window(window->parent, old_bounds, WINDOWING_PAINT_ERASE | WINDOWING_PAINT_CHILDREN);
    if (visible && status == RUNTIME_STATUS_OK)
        status = invalidate_window(window, geometry.window,
                                   WINDOWING_PAINT_FRAME | WINDOWING_PAINT_ERASE | WINDOWING_PAINT_CHILDREN);
    for (WindowingWindow *changed = window; changed; changed = next_in_subtree(window, changed, true)) {
        if (!visible) {
            changed->paint.flags = 0;
            reset_paint_bounds(changed);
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
        status = move_window(window, (WindowingWindowGeometry){bounds, bounds, bounds, bounds, 0}, visible);
    }
    windowing_unlock_state(guest->state);
    return status;
}

static WindowingWindow *clipping_window(WindowingWindow *window)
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
    if (!surface || !valid_bounds(geometry.window) || !valid_bounds(geometry.client) ||
        !valid_bounds(geometry.visible) || !valid_bounds(geometry.surface) ||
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
                status = invalidate_window(window, geometry.window,
                                           WINDOWING_PAINT_FRAME | WINDOWING_PAINT_ERASE | WINDOWING_PAINT_CHILDREN);
            if (status == RUNTIME_STATUS_OK)
                restack_window(window, order, previous);
            WindowingWindow *top = clipping_window(window);
            if (status == RUNTIME_STATUS_OK && (top->surface_flags & WINDOWING_WINDOW_PAINT_SURFACE) &&
                windowing_window_visible(top))
                *surface = handle_of(top);
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

enum { WINDOWING_STYLE_CLIP_SIBLINGS = 0x04000000 };

static bool window_shape_rectangle(const WindowingWindow *window, size_t index, WindowingRectangle *bounds)
{
    WindowingOffset origin = {window->bounds.left, window->bounds.top};
    WindowingRectangle shape = window->region[index];
    if (!valid_bounds(shape) || !translate_bounds(shape, origin, &shape))
        return false;
    *bounds = intersect(shape, window->visible_bounds);
    return !empty_rectangle(*bounds);
}

enum {
    WINDOWING_STYLE_DISABLED = 0x08000000,
    WINDOWING_STYLE_MINIMIZED = 0x20000000,
    WINDOWING_STYLE_CHILD = 0x40000000,
    WINDOWING_STYLE_CLIP_CHILDREN = 0x02000000
};

#define WINDOWING_STYLE_POPUP UINT32_C(0x80000000)
#define WINDOWING_STYLE_LAYERED UINT32_C(0x00080000)
#define WINDOWING_STYLE_TRANSPARENT UINT32_C(0x00000020)

typedef struct WindowingScreenPoint {
    int64_t x, y;
} WindowingScreenPoint;

static int64_t scale_screen_coordinate(int32_t value, WindowingRatio dpi)
{
    if (!dpi.numerator)
        return value;
    int64_t scaled = (int64_t)value * WINDOWING_DEFAULT_DPI * dpi.denominator;
    int64_t rounding = dpi.numerator / 2;
    return (scaled + (scaled < 0 ? -rounding : rounding)) / dpi.numerator;
}

static bool rectangle_contains_point(WindowingRectangle rectangle, WindowingScreenPoint point)
{
    return point.x >= rectangle.left && point.x < rectangle.right &&
           point.y >= rectangle.top && point.y < rectangle.bottom;
}

static bool window_contains_point(const WindowingWindow *window, WindowingScreenPoint point)
{
    const uint32_t disabled_child = WINDOWING_STYLE_CHILD | WINDOWING_STYLE_DISABLED;
    const uint32_t layered_transparent = WINDOWING_STYLE_LAYERED | WINDOWING_STYLE_TRANSPARENT;
    if (!window->visible || (window->style & (disabled_child | WINDOWING_STYLE_POPUP)) == disabled_child ||
        (window->extended_style & layered_transparent) == layered_transparent ||
        !rectangle_contains_point(window->visible_bounds, point))
        return false;
    if (!window->region_count)
        return true;
    for (size_t index = 0; index < window->region_count; ++index) {
        WindowingRectangle bounds;
        if (window_shape_rectangle(window, index, &bounds) && rectangle_contains_point(bounds, point))
            return true;
    }
    return false;
}

static const WindowingWindow *sibling_at_point(const WindowingWindow *window, WindowingScreenPoint point)
{
    while (window && !window_contains_point(window, point))
        window = window->sibling;
    return window;
}

static const WindowingWindow *child_at_point(const WindowingWindow *parent, WindowingScreenPoint point)
{
    if ((parent->style & (WINDOWING_STYLE_DISABLED | WINDOWING_STYLE_MINIMIZED)) ||
        !rectangle_contains_point(parent->client_bounds, point))
        return NULL;
    return sibling_at_point(parent->children, point);
}

WindowingWindow *windowing_pointer_target(WindowingDesktop *desktop, int32_t x, int32_t y)
{
    WindowingScreenPoint point = {x, y};
    for (WindowingWindow *root = desktop->roots; root; root = root->sibling) {
        if (!root->visible)
            continue;
        WindowingWindow *first = root->system_window ? root->children : root;
        for (WindowingWindow *window = first; window; window = root->system_window ? window->sibling : NULL)
            if (window_contains_point(window, point))
                return window;
    }
    return NULL;
}

static size_t list_windows_at_point(const WindowingWindow *root, WindowingScreenPoint point, void *output,
                                    size_t capacity)
{
    size_t count = 0;
    const WindowingWindow *window = root;
    for (;;) {
        const WindowingWindow *child = child_at_point(window, point);
        if (child) {
            window = child;
            continue;
        }
        for (;;) {
            if (window->user_handle) {
                if (count < capacity / sizeof(window->user_handle))
                    memcpy((uint8_t *)output + count * sizeof(window->user_handle),
                           &window->user_handle, sizeof(window->user_handle));
                ++count;
            }
            if (window == root)
                return count;
            const WindowingWindow *sibling = sibling_at_point(window->sibling, point);
            if (sibling) {
                window = sibling;
                break;
            }
            window = window->parent;
        }
    }
}

RuntimeStatus windowing_user_windows_at_point(RuntimeContext *runtime, GuestProcess *process, WindowingHandle root,
                                              int32_t x, int32_t y, WindowingRatio dpi,
                                              void *out_handles, size_t capacity, size_t *out_count)
{
    if (!out_count || (capacity && !out_handles) || (dpi.numerator && !dpi.denominator))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_count = 0;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(runtime, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingWindow *window = windowing_lookup_handle(guest, root, WINDOWING_OBJECT_WINDOW);
    WindowingScreenPoint point = {scale_screen_coordinate(x, dpi), scale_screen_coordinate(y, dpi)};
    if (!window)
        status = RUNTIME_STATUS_NOT_FOUND;
    else if (windowing_window_visible(window) && window_contains_point(window, point))
        *out_count = list_windows_at_point(window, point, out_handles, capacity);
    windowing_unlock_state(guest->state);
    return status;
}

static RuntimeStatus intersect_window_shape(WindowingClipRegion *region, const WindowingWindow *window)
{
    if (!window->region_count)
        return RUNTIME_STATUS_OK;
    WindowingClipRegion intersection = {0};
    RuntimeStatus status = RUNTIME_STATUS_OK;
    for (size_t piece = 0; piece < window->region_count && status == RUNTIME_STATUS_OK; ++piece) {
        WindowingRectangle shape;
        if (!window_shape_rectangle(window, piece, &shape))
            continue;
        for (size_t index = 0; index < region->count && status == RUNTIME_STATUS_OK; ++index)
            status = append_clip_rectangle(&intersection, intersect(region->rectangles[index], shape));
    }
    if (status == RUNTIME_STATUS_OK) {
        release_clip_rectangles(region);
        *region = intersection;
        if (intersection.rectangles == intersection.inline_rectangles)
            region->rectangles = region->inline_rectangles;
    } else {
        release_clip_rectangles(&intersection);
    }
    return status;
}

static RuntimeStatus subtract_clip_rectangle(WindowingClipRegion *region, WindowingRectangle bounds)
{
    size_t original_count = region->count;
    for (size_t index = 0; index < original_count; ++index) {
        WindowingRectangle rectangle = region->rectangles[index];
        WindowingRectangle overlap = intersect(rectangle, bounds);
        if (empty_rectangle(overlap))
            continue;
        region->rectangles[index] = (WindowingRectangle){rectangle.left, rectangle.top, rectangle.right, overlap.top};
        WindowingRectangle remainder[] = {
            {rectangle.left, overlap.bottom, rectangle.right, rectangle.bottom},
            {rectangle.left, overlap.top, overlap.left, overlap.bottom},
            {overlap.right, overlap.top, rectangle.right, overlap.bottom}
        };
        for (size_t piece = 0; piece < sizeof(remainder) / sizeof(*remainder); ++piece) {
            RuntimeStatus status = append_clip_rectangle(region, remainder[piece]);
            if (status != RUNTIME_STATUS_OK)
                return status;
        }
    }
    size_t written = 0;
    for (size_t index = 0; index < region->count; ++index)
        if (!empty_rectangle(region->rectangles[index]))
            region->rectangles[written++] = region->rectangles[index];
    region->count = written;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus exclude_window(WindowingClipRegion *region, const WindowingWindow *window)
{
    if (!window->visible)
        return RUNTIME_STATUS_OK;
    if (!window->region_count)
        return subtract_clip_rectangle(region, window->visible_bounds);
    for (size_t piece = 0; piece < window->region_count && region->count; ++piece) {
        WindowingRectangle shape;
        if (!window_shape_rectangle(window, piece, &shape))
            continue;
        RuntimeStatus status = subtract_clip_rectangle(region, shape);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus exclude_siblings(WindowingClipRegion *region, const WindowingWindow *window)
{
    const WindowingWindow *first = window->parent ? window->parent->children : window->thread->desktop->roots;
    for (const WindowingWindow *sibling = first; sibling && sibling != window; sibling = sibling->sibling) {
        RuntimeStatus status = exclude_window(region, sibling);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus clip_window_dc(WindowingClipRegion *region, WindowingWindow *window, uint32_t flags)
{
    if (!windowing_window_visible(window))
        return RUNTIME_STATUS_OK;
    bool parent_clip = (flags & WINDOWING_DC_PARENT_CLIP) && window->parent && !window->parent->system_window;
    WindowingRectangle bounds = parent_clip ? window->parent->client_bounds :
        (flags & WINDOWING_DC_WINDOW ? window->visible_bounds : window->client_bounds);
    RuntimeStatus status = append_clip_rectangle(region, bounds);
    for (WindowingWindow *ancestor = window; ancestor && region->count && status == RUNTIME_STATUS_OK;
         ancestor = ancestor->parent) {
        if (!parent_clip || ancestor != window) {
            intersect_clip_rectangle(region, ancestor == window ? ancestor->visible_bounds : ancestor->client_bounds);
            status = intersect_window_shape(region, ancestor);
        }
        bool clip_siblings = ancestor == window ? (flags & WINDOWING_DC_CLIP_SIBLINGS) && !parent_clip :
                                                    (ancestor->style & WINDOWING_STYLE_CLIP_SIBLINGS) != 0;
        if (status == RUNTIME_STATUS_OK && clip_siblings)
            status = exclude_siblings(region, ancestor);
    }
    if ((flags & WINDOWING_DC_CLIP_CHILDREN) && !parent_clip) {
        for (const WindowingWindow *child = window->children; child && region->count && status == RUNTIME_STATUS_OK;
             child = child->sibling)
            status = exclude_window(region, child);
    }
    return status;
}

RuntimeStatus windowing_get_window_dc(RuntimeContext *context, GuestProcess *process, WindowingHandle handle,
                                       uint32_t flags, WindowingWindowDc *out_dc, void *rectangles,
                                       size_t capacity, size_t *size)
{
    if (!out_dc || !size || (!rectangles && capacity))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *size = 0;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingWindow *window = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_WINDOW);
    if (window) {
        WindowingWindow *top = clipping_window(window);
        *out_dc = (WindowingWindowDc){handle_of(top),
            flags & WINDOWING_DC_WINDOW ? window->bounds : window->client_bounds, top->surface_bounds,
            window->surface_flags};
        WindowingClipRegion region = {0};
        status = clip_window_dc(&region, window, flags);
        if (status == RUNTIME_STATUS_OK) {
            *size = region.count * sizeof(*region.rectangles);
            if (*size > capacity)
                status = RUNTIME_STATUS_LIMIT_REACHED;
            else if (*size)
                memcpy(rectangles, region.rectangles, *size);
        }
        release_clip_rectangles(&region);
    } else {
        status = RUNTIME_STATUS_NOT_FOUND;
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
        status = invalidate_window(window, request->whole_window ? window->bounds : request->bounds, request->flags);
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
        window->paint.flags = 0;
        reset_paint_bounds(window);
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

static bool search_paint_children(const WindowingWindow *window, uint32_t requested, bool all_children)
{
    return window->visible && !(window->style & WINDOWING_STYLE_MINIMIZED) &&
           !(requested & WINDOWING_PAINT_NO_CHILDREN) &&
           (all_children || (window->style & WINDOWING_STYLE_CLIP_CHILDREN));
}

static RuntimeStatus read_paint_region(WindowingWindow *window, bool clip_children, void *rectangles,
                                       size_t capacity, size_t *out_bytes)
{
    WindowingClipRegion region = {0};
    const WindowingRectangle *source = paint_rectangles(window);
    size_t count = window->paint_rectangle_count;
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (clip_children && (window->style & WINDOWING_STYLE_CLIP_CHILDREN) && window->children) {
        for (size_t index = 0; index < count && status == RUNTIME_STATUS_OK; ++index)
            status = append_clip_rectangle(&region, source[index]);
        for (WindowingWindow *child = window->children; child && region.count && status == RUNTIME_STATUS_OK;
             child = child->sibling)
            status = exclude_window(&region, child);
        source = region.rectangles;
        count = region.count;
    }
    if (status == RUNTIME_STATUS_OK) {
        *out_bytes = count * sizeof(*source);
        if (*out_bytes > capacity)
            status = RUNTIME_STATUS_LIMIT_REACHED;
        else if (*out_bytes)
            memcpy(rectangles, source, *out_bytes);
    }
    release_clip_rectangles(&region);
    return status;
}

RuntimeStatus windowing_query_paint(RuntimeContext *context, GuestProcess *process, WindowingHandle handle,
                                    WindowingHandle after, uint32_t requested, bool children, bool read_region,
                                    void *rectangles, size_t capacity, size_t *out_bytes, WindowingHandle *out_window,
                                    WindowingPaint *out_paint)
{
    if (!out_bytes || !out_window || !out_paint || (read_region && capacity && !rectangles))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    *out_window = 0;
    *out_bytes = 0;
    *out_paint = (WindowingPaint){0};
    WindowingWindow *root = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_WINDOW);
    WindowingWindow *previous = after ? windowing_lookup_handle(guest, after, WINDOWING_OBJECT_WINDOW) : NULL;
    if (!root || (after && !previous)) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (previous && !windowing_is_descendant(previous, root)) {
        status = RUNTIME_STATUS_INVALID_ARGUMENT;
    } else if (windowing_window_visible(root)) {
        if (requested & WINDOWING_PAINT_DELAYED_ERASE) {
            WindowingWindow *erased = previous ? previous : root;
            if (erased->paint.has_bounds)
                erased->paint.flags |= WINDOWING_PAINT_DELAYED_ERASE;
        }
        bool traverse = search_paint_children(root, requested, children);
        WindowingWindow *window = previous ? (traverse ? next_in_subtree(root, previous,
            search_paint_children(previous, requested, children)) : NULL) : root;
        uint32_t matched = 0;
        for (; window; window = traverse ? next_in_subtree(root, window,
             search_paint_children(window, requested, children)) : NULL) {
            matched = windowing_window_visible(window) ? update_bits(&window->paint) & requested &
                      ~WINDOWING_PAINT_DELAYED_ERASE : 0;
            if (matched)
                break;
        }
        if (!window)
            window = root;
        *out_window = window->object.handle;
        *out_paint = window->paint;
        out_paint->flags = matched | (matched & (WINDOWING_PAINT_BOUNDS | WINDOWING_PAINT_INTERNAL) ?
                                     window->paint.flags & WINDOWING_PAINT_DELAYED_ERASE : 0);
        if (read_region) {
            status = read_paint_region(window, (requested & WINDOWING_PAINT_CLIP_CHILDREN) != 0,
                                       rectangles, capacity, out_bytes);
            if (status == RUNTIME_STATUS_OK && (matched & (WINDOWING_PAINT_BOUNDS | WINDOWING_PAINT_INTERNAL))) {
                window->paint.flags = 0;
                reset_paint_bounds(window);
                windowing_queue_refresh(window->thread, 0);
            } else if (status == RUNTIME_STATUS_OK) {
                window->paint.flags &= ~(matched | (matched & WINDOWING_PAINT_ERASE ?
                                                     WINDOWING_PAINT_DELAYED_ERASE : 0));
            }
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

static WindowingRectangle redraw_rectangle(WindowingWindow *window, WindowingRectangle rectangle,
                                            WindowingRectangle clip)
{
    WindowingOffset offset = {window->client_bounds.left, window->client_bounds.top};
    WindowingRectangle screen;
    if (!valid_bounds(rectangle) || !translate_bounds(rectangle, offset, &screen))
        return (WindowingRectangle){0};
    return intersect(screen, clip);
}

static RuntimeStatus validate_paint_region(WindowingWindow *window, const WindowingRectangle *rectangles, size_t count)
{
    if (!count) {
        reset_paint_bounds(window);
        return RUNTIME_STATUS_OK;
    }
    WindowingClipRegion region = {0};
    RuntimeStatus status = RUNTIME_STATUS_OK;
    const WindowingRectangle *existing = paint_rectangles(window);
    for (size_t index = 0; index < window->paint_rectangle_count && status == RUNTIME_STATUS_OK; ++index)
        status = append_clip_rectangle(&region, existing[index]);
    for (size_t index = 0; index < count && region.count && status == RUNTIME_STATUS_OK; ++index) {
        WindowingRectangle valid = redraw_rectangle(window, rectangles[index], window->bounds);
        if (!empty_rectangle(valid))
            status = subtract_clip_rectangle(&region, valid);
    }
    if (status == RUNTIME_STATUS_OK)
        status = store_paint_region(window, &region);
    release_clip_rectangles(&region);
    return status;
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
            status = validate_paint_region(window, rectangles, count);
        if (clear_internal)
            window->paint.flags &= ~WINDOWING_PAINT_INTERNAL;
        if (clear_erase)
            window->paint.flags &= ~(WINDOWING_PAINT_ERASE | WINDOWING_PAINT_DELAYED_ERASE);
        if (clear_frame)
            window->paint.flags &= ~WINDOWING_PAINT_FRAME;
        WindowingRectangle clip = flags & WINDOWING_PAINT_FRAME ? window->bounds : window->client_bounds;
        if (status == RUNTIME_STATUS_OK && (invalidate || (flags & WINDOWING_PAINT_INTERNAL))) {
            if (!invalidate || !count) {
                status = invalidate_window(window, invalidate ? clip : (WindowingRectangle){0}, flags);
            } else {
                for (size_t index = 0; index < count && status == RUNTIME_STATUS_OK; ++index)
                    status = invalidate_window(window, redraw_rectangle(window, rectangles[index], clip), flags);
            }
        }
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
