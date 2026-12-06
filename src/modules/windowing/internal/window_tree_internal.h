#ifndef CARAFE_WINDOW_TREE_INTERNAL_H
#define CARAFE_WINDOW_TREE_INTERNAL_H

#include "windowing_internal.h"

enum { WINDOWING_STYLE_MINIMIZED = 0x20000000 };

static inline bool windowing_tree_empty_rectangle(WindowingRectangle bounds)
{
    return bounds.left >= bounds.right || bounds.top >= bounds.bottom;
}

static inline bool windowing_tree_valid_bounds(WindowingRectangle bounds)
{
    return bounds.left <= bounds.right && bounds.top <= bounds.bottom;
}

typedef struct WindowingOffset {
    int64_t horizontal, vertical;
} WindowingOffset;

static inline bool windowing_tree_translate_bounds(WindowingRectangle source, WindowingOffset offset,
                                                   WindowingRectangle *out_bounds)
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

static inline WindowingRectangle windowing_tree_intersect_rectangles(WindowingRectangle first,
                                                                     WindowingRectangle second)
{
    return (WindowingRectangle){
        first.left > second.left ? first.left : second.left,
        first.top > second.top ? first.top : second.top,
        first.right < second.right ? first.right : second.right,
        first.bottom < second.bottom ? first.bottom : second.bottom
    };
}

static inline WindowingHandle windowing_tree_handle(const WindowingWindow *window)
{
    return window ? window->object.handle : SERVER_HANDLE_INVALID;
}

__attribute__((visibility("hidden")))
WindowingWindow *windowing_tree_next_in_subtree_locked(WindowingWindow *root, WindowingWindow *window,
                                                       bool descend);
__attribute__((visibility("hidden")))
WindowingWindow *windowing_tree_clipping_window_locked(WindowingWindow *window);
__attribute__((visibility("hidden")))
bool windowing_tree_shape_rectangle_locked(const WindowingWindow *window, size_t index, WindowingRectangle *bounds);
__attribute__((visibility("hidden")))
RuntimeStatus windowing_tree_invalidate_locked(WindowingWindow *root, WindowingRectangle dirty, uint32_t flags);
__attribute__((visibility("hidden")))
void windowing_tree_reset_paint_bounds_locked(WindowingWindow *window);
__attribute__((visibility("hidden")))
void windowing_tree_drop_surfaces_locked(WindowingWindow *window);

#endif
