#include "window_tree_internal.h"

bool windowing_tree_shape_rectangle_locked(const WindowingWindow *window, size_t index, WindowingRectangle *bounds)
{
    WindowingOffset origin = {window->bounds.left, window->bounds.top};
    WindowingRectangle shape = window->region[index];
    if (!windowing_tree_valid_bounds(shape) || !windowing_tree_translate_bounds(shape, origin, &shape))
        return false;
    *bounds = windowing_tree_intersect_rectangles(shape, window->visible_bounds);
    return !windowing_tree_empty_rectangle(*bounds);
}

enum {
    WINDOWING_STYLE_DISABLED = 0x08000000,
    WINDOWING_STYLE_CHILD = 0x40000000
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
        if (windowing_tree_shape_rectangle_locked(window, index, &bounds) && rectangle_contains_point(bounds, point))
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
