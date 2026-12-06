#include <string.h>

#include "window_tree_internal.h"

static WindowingRectangle combine(WindowingRectangle first, WindowingRectangle second)
{
    return (WindowingRectangle){
        first.left < second.left ? first.left : second.left,
        first.top < second.top ? first.top : second.top,
        first.right > second.right ? first.right : second.right,
        first.bottom > second.bottom ? first.bottom : second.bottom
    };
}

void windowing_tree_reset_paint_bounds_locked(WindowingWindow *window)
{
    free(window->paint_rectangles);
    window->paint_rectangles = NULL;
    window->paint_rectangle_count = 0;
    window->paint = (WindowingPaint){ .flags = window->paint.flags & WINDOWING_PAINT_INTERNAL };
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
    if (windowing_tree_empty_rectangle(rectangle))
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
        WindowingRectangle clipped = windowing_tree_intersect_rectangles(region->rectangles[index], bounds);
        if (!windowing_tree_empty_rectangle(clipped))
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
    WindowingRectangle overlap = windowing_tree_intersect_rectangles(window->paint.bounds, bounds);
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
    bool has_bounds = !windowing_tree_empty_rectangle(bounds);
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

static WindowingRectangle clip_to_ancestors(const WindowingWindow *window, WindowingRectangle dirty)
{
    for (; window && !windowing_tree_empty_rectangle(dirty); window = window->parent) {
        dirty = windowing_tree_intersect_rectangles(dirty, window->bounds);
    }
    return dirty;
}

RuntimeStatus windowing_tree_invalidate_locked(WindowingWindow *root, WindowingRectangle dirty, uint32_t flags)
{
    dirty = clip_to_ancestors(root, dirty);
    RuntimeStatus status = mark_paint(root, dirty, flags);
    if (status != RUNTIME_STATUS_OK || !(flags & WINDOWING_PAINT_CHILDREN) || windowing_tree_empty_rectangle(dirty))
        return status;
    WindowingWindow *child = root->children;
    while (child) {
        WindowingRectangle child_dirty = clip_to_ancestors(child, dirty);
        bool exposed = child->visible && !windowing_tree_empty_rectangle(child_dirty);
        if (exposed) {
            status = mark_paint(child, child_dirty, WINDOWING_PAINT_ERASE | WINDOWING_PAINT_FRAME);
            if (status != RUNTIME_STATUS_OK)
                return status;
        }
        child = windowing_tree_next_in_subtree_locked(root, child, exposed);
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
        status = windowing_tree_invalidate_locked(window, window->bounds,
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

enum { WINDOWING_STYLE_CLIP_CHILDREN = 0x02000000, WINDOWING_STYLE_CLIP_SIBLINGS = 0x04000000 };

static RuntimeStatus intersect_window_shape(WindowingClipRegion *region, const WindowingWindow *window)
{
    if (!window->region_count)
        return RUNTIME_STATUS_OK;
    WindowingClipRegion intersection = {0};
    RuntimeStatus status = RUNTIME_STATUS_OK;
    for (size_t piece = 0; piece < window->region_count && status == RUNTIME_STATUS_OK; ++piece) {
        WindowingRectangle shape;
        if (!windowing_tree_shape_rectangle_locked(window, piece, &shape))
            continue;
        for (size_t index = 0; index < region->count && status == RUNTIME_STATUS_OK; ++index)
            status = append_clip_rectangle(&intersection,
                                           windowing_tree_intersect_rectangles(region->rectangles[index], shape));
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
        WindowingRectangle overlap = windowing_tree_intersect_rectangles(rectangle, bounds);
        if (windowing_tree_empty_rectangle(overlap))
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
        if (!windowing_tree_empty_rectangle(region->rectangles[index]))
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
        if (!windowing_tree_shape_rectangle_locked(window, piece, &shape))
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
        WindowingWindow *top = windowing_tree_clipping_window_locked(window);
        *out_dc = (WindowingWindowDc){windowing_tree_handle(top),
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
        (!request->whole_window && !windowing_tree_valid_bounds(request->bounds))) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingWindow *window = windowing_lookup_handle(guest, request->window, WINDOWING_OBJECT_WINDOW);
    if (window) {
        status = windowing_tree_invalidate_locked(window, request->whole_window ? window->bounds : request->bounds,
                                                  request->flags);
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
        windowing_tree_reset_paint_bounds_locked(window);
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
        WindowingWindow *window = previous ? (traverse ? windowing_tree_next_in_subtree_locked(root, previous,
            search_paint_children(previous, requested, children)) : NULL) : root;
        uint32_t matched = 0;
        for (; window; window = traverse ? windowing_tree_next_in_subtree_locked(root, window,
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
                windowing_tree_reset_paint_bounds_locked(window);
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
    if (!windowing_tree_valid_bounds(rectangle) || !windowing_tree_translate_bounds(rectangle, offset, &screen))
        return (WindowingRectangle){0};
    return windowing_tree_intersect_rectangles(screen, clip);
}

static RuntimeStatus validate_paint_region(WindowingWindow *window, const WindowingRectangle *rectangles, size_t count)
{
    if (!count) {
        windowing_tree_reset_paint_bounds_locked(window);
        return RUNTIME_STATUS_OK;
    }
    WindowingClipRegion region = {0};
    RuntimeStatus status = RUNTIME_STATUS_OK;
    const WindowingRectangle *existing = paint_rectangles(window);
    for (size_t index = 0; index < window->paint_rectangle_count && status == RUNTIME_STATUS_OK; ++index)
        status = append_clip_rectangle(&region, existing[index]);
    for (size_t index = 0; index < count && region.count && status == RUNTIME_STATUS_OK; ++index) {
        WindowingRectangle valid = redraw_rectangle(window, rectangles[index], window->bounds);
        if (!windowing_tree_empty_rectangle(valid))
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
                status = windowing_tree_invalidate_locked(window, invalidate ? clip : (WindowingRectangle){0}, flags);
            } else {
                for (size_t index = 0; index < count && status == RUNTIME_STATUS_OK; ++index)
                    status = windowing_tree_invalidate_locked(window, redraw_rectangle(window, rectangles[index], clip),
                                                              flags);
            }
        }
        windowing_queue_refresh(window->thread, 0);
    } else {
        status = RUNTIME_STATUS_NOT_FOUND;
    }
    windowing_unlock_state(guest->state);
    return status;
}
