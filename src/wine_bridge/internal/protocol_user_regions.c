#include <stdlib.h>
#include <string.h>

#include "protocol_user_internal.h"

enum {
    WIRE_REDRAW_INVALIDATE = 0x0001,
    WIRE_REDRAW_INTERNAL = 0x0002,
    WIRE_REDRAW_ERASE = 0x0004,
    WIRE_REDRAW_VALIDATE = 0x0008,
    WIRE_REDRAW_NO_INTERNAL = 0x0010,
    WIRE_REDRAW_NO_ERASE = 0x0020,
    WIRE_REDRAW_ALL_CHILDREN = 0x0080,
    WIRE_REDRAW_FRAME = 0x0400,
    WIRE_REDRAW_NO_FRAME = 0x0800,
    WIRE_UPDATE_NONCLIENT = 0x001,
    WIRE_UPDATE_ERASE = 0x002,
    WIRE_UPDATE_PAINT = 0x004,
    WIRE_UPDATE_INTERNAL = 0x008,
    WIRE_UPDATE_ALL_CHILDREN = 0x010,
    WIRE_UPDATE_NO_CHILDREN = 0x020,
    WIRE_UPDATE_NO_REGION = 0x040,
    WIRE_UPDATE_DELAYED_ERASE = 0x080,
    WIRE_UPDATE_CLIP_CHILDREN = 0x100
};

#define WIRE_STATUS_BUFFER_OVERFLOW UINT32_C(0x80000005)

WineBridgeNtStatus wire_user_redraw_window(WireFrame *frame)
{
    const WireRedrawWindowRequest *request = &frame->input.redraw_window;
    uint32_t flags = request->flags;
    if (frame->data.size % sizeof(WireRectangle))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    uint32_t paint_flags = (flags & WIRE_REDRAW_INTERNAL ? WINDOWING_PAINT_INTERNAL : 0) |
                           (flags & WIRE_REDRAW_ERASE ? WINDOWING_PAINT_ERASE : 0) |
                           (flags & WIRE_REDRAW_FRAME ? WINDOWING_PAINT_FRAME : 0) |
                           (flags & WIRE_REDRAW_ALL_CHILDREN ? WINDOWING_PAINT_CHILDREN : 0);
    WindowingHandle window;
    RuntimeStatus status = wire_user_optional_window(frame, request->window, &window);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    size_t count = frame->data.size / sizeof(WireRectangle);
    WindowingRectangle *rectangles = count ? malloc(count * sizeof(*rectangles)) : NULL;
    if (count && !rectangles)
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    for (size_t index = 0; index < count; ++index) {
        WireRectangle rectangle;
        memcpy(&rectangle, (const uint8_t *)frame->data.data + index * sizeof(rectangle), sizeof(rectangle));
        rectangles[index] = (WindowingRectangle){rectangle.left, rectangle.top, rectangle.right, rectangle.bottom};
    }
    status = windowing_redraw_client(frame->connection->runtime, frame->connection->process, window, paint_flags,
        flags & WIRE_REDRAW_INVALIDATE, flags & WIRE_REDRAW_VALIDATE, flags & WIRE_REDRAW_NO_INTERNAL,
        flags & WIRE_REDRAW_NO_ERASE, flags & WIRE_REDRAW_NO_FRAME, rectangles, count);
    free(rectangles);
    return wire_status(status);
}

WineBridgeNtStatus wire_user_set_window_text(WireFrame *frame)
{
    uint16_t *text;
    size_t units;
    RuntimeStatus status = wire_utf16(frame->data, &text, &units);
    if (status == RUNTIME_STATUS_OK) {
        status = windowing_user_set_window_text(frame->connection->runtime, frame->connection->process,
                                                 frame->input.set_window_text.window, text, units);
        free(text);
    }
    return wire_status(status);
}

WineBridgeNtStatus wire_user_get_window_text(WireFrame *frame)
{
    size_t length;
    RuntimeStatus status = windowing_user_get_window_text(frame->connection->runtime, frame->connection->process,
        frame->input.get_window_text.window, frame->reply->data, frame->reply->capacity, &frame->reply->size, &length);
    if (status == RUNTIME_STATUS_OK)
        frame->output.get_window_text.length = (uint32_t)length;
    return wire_status(status);
}

WineBridgeNtStatus wire_user_get_window_region(WireFrame *frame)
{
    const WireGetWindowRegionRequest *request = &frame->input.get_window_region;
    WireGetWindowRegionReply *reply = &frame->output.get_window_region;
    WindowingRectangle visible;
    size_t total = 0;
    _Static_assert(sizeof(WireRectangle) == sizeof(WindowingRectangle), "region rectangle");
    RuntimeStatus status = windowing_user_get_window_region(frame->connection->runtime, frame->connection->process,
        request->window, request->surface != 0, &visible, frame->reply->data, frame->reply->capacity, &total);
    reply->total_size = (uint32_t)total;
    if (status == RUNTIME_STATUS_LIMIT_REACHED)
        return WIRE_STATUS_BUFFER_OVERFLOW;
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    reply->visible = (WireRectangle){visible.left, visible.top, visible.right, visible.bottom};
    frame->reply->size = total;
    return WINE_BRIDGE_STATUS_SUCCESS;
}

WineBridgeNtStatus wire_user_set_window_region(WireFrame *frame)
{
    if (frame->data.size % sizeof(WireRectangle))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    WindowingHandle window;
    uint32_t cookie = frame->input.set_window_region.window;
    RuntimeStatus status = windowing_user_set_window_region(frame->connection->runtime, frame->connection->process,
        cookie, frame->data.data, frame->data.size / sizeof(WireRectangle));
    if (status == RUNTIME_STATUS_OK && frame->input.set_window_region.redraw) {
        status = wire_user_optional_window(frame, cookie, &window);
        if (status == RUNTIME_STATUS_OK) {
            WindowingInvalidation invalidate = {.window = window, .whole_window = true,
                .flags = WINDOWING_PAINT_FRAME | WINDOWING_PAINT_ERASE | WINDOWING_PAINT_CHILDREN};
            status = windowing_invalidate(frame->connection->runtime, frame->connection->process, &invalidate);
        }
    }
    return wire_status(status);
}

WineBridgeNtStatus wire_user_update_region(WireFrame *frame)
{
    const WireGetUpdateRegionRequest *request = &frame->input.get_update_region;
    WireGetUpdateRegionReply *reply = &frame->output.get_update_region;
    WindowingHandle window, after, updated;
    RuntimeStatus status = wire_user_optional_window(frame, request->window, &window);
    if (status == RUNTIME_STATUS_OK)
        status = wire_user_optional_window(frame, request->from_child, &after);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    uint32_t flags = request->flags;
    uint32_t requested = (flags & WIRE_UPDATE_NONCLIENT ? WINDOWING_PAINT_FRAME : 0) |
                         (flags & WIRE_UPDATE_ERASE ? WINDOWING_PAINT_ERASE : 0) |
                         (flags & WIRE_UPDATE_PAINT ? WINDOWING_PAINT_BOUNDS : 0) |
                         (flags & WIRE_UPDATE_INTERNAL ? WINDOWING_PAINT_INTERNAL : 0) |
                         (flags & WIRE_UPDATE_NO_CHILDREN ? WINDOWING_PAINT_NO_CHILDREN : 0) |
                         (flags & WIRE_UPDATE_DELAYED_ERASE ? WINDOWING_PAINT_DELAYED_ERASE : 0) |
                         (flags & WIRE_UPDATE_CLIP_CHILDREN ? WINDOWING_PAINT_CLIP_CHILDREN : 0);
    bool region = !(flags & WIRE_UPDATE_NO_REGION);
    WindowingPaint paint;
    size_t region_bytes;
    _Static_assert(sizeof(WindowingRectangle) == sizeof(WireRectangle), "update region rectangle");
    status = windowing_query_paint(frame->connection->runtime, frame->connection->process, window, after, requested,
        flags & WIRE_UPDATE_ALL_CHILDREN, region, frame->reply->data, frame->reply->capacity,
        &region_bytes, &updated, &paint);
    if (status == RUNTIME_STATUS_LIMIT_REACHED && region_bytes) {
        reply->total_size = (uint32_t)region_bytes;
        return WIRE_STATUS_BUFFER_OVERFLOW;
    }
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    status = wire_user_export_window(frame, updated, &reply->child);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    reply->flags = (paint.flags & WINDOWING_PAINT_FRAME ? WIRE_UPDATE_NONCLIENT : 0) |
                   (paint.flags & WINDOWING_PAINT_ERASE ? WIRE_UPDATE_ERASE : 0) |
                   (paint.flags & WINDOWING_PAINT_INTERNAL ? WIRE_UPDATE_INTERNAL : 0) |
                   (paint.flags & WINDOWING_PAINT_BOUNDS ? WIRE_UPDATE_PAINT : 0) |
                   (paint.flags & WINDOWING_PAINT_DELAYED_ERASE ? WIRE_UPDATE_DELAYED_ERASE : 0);
    reply->total_size = (uint32_t)region_bytes;
    frame->reply->size = region_bytes;
    return WINE_BRIDGE_STATUS_SUCCESS;
}

WineBridgeNtStatus wire_user_get_window_list(WireFrame *frame)
{
    const WireGetWindowListRequest *input = &frame->input.get_window_list;
    WineBridgeConnection *connection = frame->connection;
    WindowingUserWindowList request = {
        .window = input->window, .thread_id = input->thread, .children = input->children != 0
    };
    if (input->thread && input->thread != connection->thread_id) {
        SynchronizationThread *thread;
        RuntimeStatus status = processes_guest_thread_synchronization(connection->runtime, input->thread, &thread);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
    }
    if (input->desktop) {
        WireHandle desktop;
        RuntimeStatus status = wire_lookup(frame, input->desktop, WIRE_HANDLE_DESKTOP, &desktop);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
        request.desktop = desktop.native;
    }
    size_t count;
    RuntimeStatus status = windowing_list_user_windows(connection->runtime, connection->process,
        connection->thread_id, &request, frame->reply->data, frame->reply->capacity / sizeof(uint32_t), &count);
    frame->output.get_window_list.count = (uint32_t)count;
    if (status == RUNTIME_STATUS_LIMIT_REACHED)
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    if (status == RUNTIME_STATUS_OK)
        frame->reply->size = count * sizeof(uint32_t);
    return wire_status(status);
}
