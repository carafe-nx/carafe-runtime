#include <stdlib.h>
#include <string.h>

#include "protocol_user_internal.h"

enum {
    WIRE_SWP_NO_ZORDER = 0x0004,
    WIRE_SWP_SHOW_WINDOW = 0x0040,
    WIRE_SWP_HIDE_WINDOW = 0x0080,
    WIRE_SWP_RECTANGLE_COUNT = 3,
    WIRE_DCX_WINDOW = 0x0001,
    WIRE_DCX_CLIP_CHILDREN = 0x0008,
    WIRE_DCX_CLIP_SIBLINGS = 0x0010,
    WIRE_DCX_PARENT_CLIP = 0x0020
};

#define WIRE_STATUS_BUFFER_OVERFLOW UINT32_C(0x80000005)
#define WIRE_STATUS_CLASS_ALREADY_EXISTS UINT32_C(0xc0010582)
#define WIRE_STATUS_CLASS_DOES_NOT_EXIST UINT32_C(0xc0010583)
#define WIRE_STATUS_CLASS_HAS_WINDOWS UINT32_C(0xc0010584)
#define WIRE_WINDOW_TOPMOST UINT32_MAX
#define WIRE_WINDOW_NOT_TOPMOST (UINT32_MAX - 1)

RuntimeStatus wire_user_optional_window(WireFrame *frame, uint32_t cookie, WindowingHandle *out_window)
{
    *out_window = 0;
    if (!cookie)
        return RUNTIME_STATUS_OK;
    return windowing_user_lookup(frame->connection->runtime, frame->connection->process, cookie, out_window);
}

RuntimeStatus wire_user_export_window(WireFrame *frame, WindowingHandle window, uint32_t *out_cookie)
{
    return windowing_user_export(frame->connection->runtime, frame->connection->process, window, out_cookie);
}

WineBridgeNtStatus wire_user_create_window(WireFrame *frame)
{
    const WireCreateWindowRequest *input = &frame->input.create_window;
    uint16_t *name;
    size_t units;
    RuntimeStatus status = wire_utf16(frame->data, &name, &units);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WindowingUserWindowRequest request = {
        .thread_id = frame->connection->thread_id, .parent = input->parent, .owner = input->owner,
        .atom = input->atom, .class_instance = input->class_instance, .instance = input->instance,
        .class_name = name, .class_name_units = units, .dpi_context = input->dpi_context,
        .style = input->style, .extended_style = input->ex_style, .ansi = input->ansi != 0,
        .dpi = {input->dpi.num, input->dpi.den}, .raw_dpi = {input->raw_dpi.num, input->raw_dpi.den}
    };
    WindowingUserWindowResult result;
    status = windowing_create_user_window(frame->connection->runtime, frame->connection->process, &request, &result);
    free(name);
    if (status == RUNTIME_STATUS_OK) {
        frame->output.create_window.handle = result.handle;
        frame->output.create_window.parent = result.parent;
        frame->output.create_window.owner = result.owner;
        frame->output.create_window.class_ptr = result.class_pointer;
    }
    return wire_status(status);
}

WineBridgeNtStatus wire_user_destroy_window(WireFrame *frame)
{
    uint32_t cookie = frame->input.destroy_window.handle;
    WindowingHandle handle;
    RuntimeStatus status = wire_user_optional_window(frame, cookie, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    return wire_call(frame, false, WINDOWING_DESTROY_WINDOW, &handle, sizeof(handle), NULL, 0, NULL);
}

WineBridgeNtStatus wire_user_get_window_tree(WireFrame *frame)
{
    WindowingHandle handle;
    RuntimeStatus status = wire_user_optional_window(frame, frame->input.get_window_tree.handle, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WindowingWindowInfo info;
    WineBridgeNtStatus answer = wire_call(frame, false, WINDOWING_GET_WINDOW_TREE, &handle,
                                          sizeof(handle), &info, sizeof(info), NULL);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    WireGetWindowTreeReply *output = &frame->output.get_window_tree;
    status = wire_user_export_window(frame, info.window.parent, &output->parent);
    if (status == RUNTIME_STATUS_OK)
        status = wire_user_export_window(frame, info.next_sibling, &output->next_sibling);
    if (status == RUNTIME_STATUS_OK)
        status = wire_user_export_window(frame, info.first_child, &output->first_child);
    return wire_status(status);
}

WineBridgeNtStatus wire_user_get_windows_at_point(WireFrame *frame)
{
    const WireGetWindowsAtPointRequest *request = &frame->input.get_windows_at_point;
    WindowingHandle parent;
    RuntimeStatus status = wire_user_optional_window(frame, request->parent, &parent);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    const WindowingRatio dpi = {request->dpi.num, request->dpi.den};
    size_t count;
    status = windowing_user_windows_at_point(frame->connection->runtime, frame->connection->process,
                                            parent, request->x, request->y, dpi, frame->reply->data,
                                            frame->reply->capacity, &count);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (count > INT32_MAX)
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    frame->output.get_windows_at_point.count = (int32_t)count;
    const size_t capacity = frame->reply->capacity / sizeof(uint32_t);
    frame->reply->size = (count < capacity ? count : capacity) * sizeof(uint32_t);
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static WindowingRectangle windowing_rectangle(WireRectangle rectangle)
{
    return (WindowingRectangle){rectangle.left, rectangle.top, rectangle.right, rectangle.bottom};
}

static WireRectangle wire_rectangle(WindowingRectangle rectangle)
{
    return (WireRectangle){rectangle.left, rectangle.top, rectangle.right, rectangle.bottom};
}

static RuntimeStatus window_stack_order(WireFrame *frame, const WireSetWindowPosRequest *request,
                                       WindowingStackOrder *out_order, WindowingHandle *out_after)
{
    *out_after = 0;
    if (request->swp_flags & WIRE_SWP_NO_ZORDER)
        *out_order = WINDOWING_STACK_UNCHANGED;
    else switch (request->previous) {
    case 0: *out_order = WINDOWING_STACK_TOP; break;
    case 1: *out_order = WINDOWING_STACK_BOTTOM; break;
    case WIRE_WINDOW_TOPMOST: *out_order = WINDOWING_STACK_TOPMOST; break;
    case WIRE_WINDOW_NOT_TOPMOST: *out_order = WINDOWING_STACK_NOT_TOPMOST; break;
    default:
        *out_order = WINDOWING_STACK_AFTER;
        return wire_user_optional_window(frame, request->previous, out_after);
    }
    return RUNTIME_STATUS_OK;
}

WineBridgeNtStatus wire_user_position_window(WireFrame *frame)
{
    const WireSetWindowPosRequest *input = &frame->input.set_window_pos;
    WireRectangle extra[WIRE_SWP_RECTANGLE_COUNT];
    if (frame->data.size > sizeof(extra) || frame->data.size % sizeof(WireRectangle))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    if (frame->data.size)
        memcpy(extra, frame->data.data, frame->data.size);
    WindowingHandle handle, surface, after;
    WindowingStackOrder order;
    RuntimeStatus status = wire_user_optional_window(frame, input->handle, &handle);
    if (status == RUNTIME_STATUS_OK)
        status = window_stack_order(frame, input, &order, &after);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    RuntimeContext *runtime = frame->connection->runtime;
    GuestProcess *process = frame->connection->process;
    WindowingRectangle visible = windowing_rectangle(frame->data.size ? extra[0] : input->window);
    const WindowingWindowGeometry geometry = {
        .window = windowing_rectangle(input->window),
        .client = windowing_rectangle(input->client),
        .visible = visible,
        .surface = frame->data.size >= 2 * sizeof(*extra) ? windowing_rectangle(extra[1]) : visible,
        .surface_flags = input->paint_flags
    };
    status = windowing_position_user_window(runtime, process, handle, geometry,
        (input->swp_flags & WIRE_SWP_SHOW_WINDOW) != 0, (input->swp_flags & WIRE_SWP_HIDE_WINDOW) != 0, order, after,
        &surface);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WireSetWindowPosReply *reply = &frame->output.set_window_pos;
    status = windowing_user_window_styles(runtime, process, handle, false, &reply->new_style, &reply->new_ex_style);
    if (status == RUNTIME_STATUS_OK)
        status = wire_user_export_window(frame, surface, &reply->surface_win);
    return wire_status(status);
}

WineBridgeNtStatus wire_user_get_visible_region(WireFrame *frame)
{
    const WireGetVisibleRegionRequest *request = &frame->input.get_visible_region;
    WireGetVisibleRegionReply *reply = &frame->output.get_visible_region;
    WindowingHandle window;
    RuntimeStatus status = wire_user_optional_window(frame, request->window, &window);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    uint32_t flags = (request->flags & WIRE_DCX_WINDOW ? WINDOWING_DC_WINDOW : 0) |
                     (request->flags & WIRE_DCX_CLIP_CHILDREN ? WINDOWING_DC_CLIP_CHILDREN : 0) |
                     (request->flags & WIRE_DCX_CLIP_SIBLINGS ? WINDOWING_DC_CLIP_SIBLINGS : 0) |
                     (request->flags & WIRE_DCX_PARENT_CLIP ? WINDOWING_DC_PARENT_CLIP : 0);
    WindowingWindowDc dc;
    size_t size;
    status = windowing_get_window_dc(frame->connection->runtime, frame->connection->process, window, flags,
                                     &dc, frame->reply->data, frame->reply->capacity, &size);
    if (size > UINT32_MAX)
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    reply->total_size = (uint32_t)size;
    if (status == RUNTIME_STATUS_LIMIT_REACHED)
        return WIRE_STATUS_BUFFER_OVERFLOW;
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    status = wire_user_export_window(frame, dc.surface_window, &reply->top_window);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    reply->top_rectangle = wire_rectangle(dc.surface);
    reply->window_rectangle = wire_rectangle(dc.window);
    reply->paint_flags = dc.surface_flags;
    frame->reply->size = size;
    return WINE_BRIDGE_STATUS_SUCCESS;
}

WineBridgeNtStatus wire_user_window_search(WireFrame *frame, bool classes)
{
    WineBridgeConnection *connection = frame->connection;
    const size_t capacity = frame->reply->capacity / sizeof(uint32_t);
    size_t count = 0;
    RuntimeStatus status;
    if (classes) {
        const WireGetClassWindowsRequest *input = &frame->input.get_class_windows;
        WindowingClassWindows search = {.parent = input->parent, .child = input->child, .atom = input->atom};
        uint16_t *name = NULL;
        status = wire_utf16(frame->data, &name, &search.units);
        if (status == RUNTIME_STATUS_OK) {
            search.name = name;
            status = windowing_class_windows(connection->runtime, connection->process, connection->thread_id,
                                             &search, frame->reply->data, capacity, &count);
        }
        free(name);
    } else {
        status = windowing_user_parents(connection->runtime, connection->process, frame->input.get_window_parents.handle,
                                       frame->reply->data, capacity, &count);
    }
    if (status != RUNTIME_STATUS_OK)
        return status == RUNTIME_STATUS_NOT_FOUND ? WIRE_STATUS_INVALID_WINDOW_HANDLE : wire_status(status);
    frame->output.user_handle_list.count = (uint32_t)count;
    if (classes && count > capacity)
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    frame->reply->size = (count < capacity ? count : capacity) * sizeof(uint32_t);
    return WINE_BRIDGE_STATUS_SUCCESS;
}

WineBridgeNtStatus wire_user_get_windows_offset(WireFrame *frame)
{
    const WireGetWindowsOffsetRequest *input = &frame->input.get_windows_offset;
    WireGetWindowsOffsetReply *output = &frame->output.get_windows_offset;
    bool mirror = false;
    RuntimeStatus status = windowing_user_offset(frame->connection->runtime, frame->connection->process,
        input->from, input->to, (WindowingRatio){input->dpi.num, input->dpi.den}, &output->x, &output->y, &mirror);
    output->mirror = mirror;
    return status == RUNTIME_STATUS_NOT_FOUND ? WIRE_STATUS_INVALID_WINDOW_HANDLE : wire_status(status);
}

WineBridgeNtStatus wire_user_get_window_rectangles(WireFrame *frame)
{
    const WireGetWindowRectanglesRequest *input = &frame->input.get_window_rectangles;
    WindowingUserRectangles result;
    RuntimeStatus status = windowing_user_rectangles(frame->connection->runtime, frame->connection->process,
        input->handle, input->relative, (WindowingRatio){input->dpi.num, input->dpi.den}, &result);
    if (status == RUNTIME_STATUS_OK) {
        WireGetWindowRectanglesReply *output = &frame->output.get_window_rectangles;
        memcpy(output->window, &result.window, sizeof(output->window));
        memcpy(output->client, &result.client, sizeof(output->client));
        memcpy(output->visible, &result.visible, sizeof(output->visible));
    }
    return status == RUNTIME_STATUS_NOT_FOUND ? WIRE_STATUS_INVALID_WINDOW_HANDLE : wire_status(status);
}

WineBridgeNtStatus wire_user_class_registration(WireFrame *frame, bool create)
{
    WindowingClassRegistration request = {0};
    WineBridgeBytes data = frame->data;
    if (create) {
        const WireCreateClassRequest *input = &frame->input.create_class;
        if (data.size < sizeof(request.info))
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        memcpy(&request.info, data.data, sizeof(request.info));
        data.data = (const unsigned char *)data.data + sizeof(request.info);
        data.size -= sizeof(request.info);
        request.atom = input->atom;
        request.function_id = input->function_id;
        request.ansi = input->ansi != 0;
        request.client_pointer = input->client_pointer;
        request.name_offset = input->name_offset;
    } else {
        request.atom = frame->input.destroy_class.atom;
        request.info.instance = frame->input.destroy_class.instance;
    }
    uint16_t *name;
    RuntimeStatus status = wire_utf16(data, &name, &request.name_units);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    request.name = name;
    RuntimeContext *runtime = frame->connection->runtime;
    GuestProcess *process = frame->connection->process;
    if (create) {
        WindowingDesktopLocator locator;
        WireCreateClassReply *output = &frame->output.create_class;
        status = windowing_register_class(runtime, process, &request, &output->atom, &locator);
        if (status == RUNTIME_STATUS_OK)
            output->locator = (WireObjLocator){locator.id, locator.offset};
    } else {
        WindowingClassResources resources;
        status = windowing_unregister_class(runtime, process, &request, &resources);
        if (status == RUNTIME_STATUS_OK) {
            frame->output.destroy_class.client_pointer = resources.client_pointer;
            frame->output.destroy_class.background = resources.background;
            frame->output.destroy_class.menu_name = resources.menu_name;
        }
    }
    free(name);
    switch (status) {
    case RUNTIME_STATUS_ALREADY_EXISTS: return WIRE_STATUS_CLASS_ALREADY_EXISTS;
    case RUNTIME_STATUS_NOT_FOUND: return WIRE_STATUS_CLASS_DOES_NOT_EXIST;
    case RUNTIME_STATUS_BUSY: return WIRE_STATUS_CLASS_HAS_WINDOWS;
    default: return wire_status(status);
    }
}

WineBridgeNtStatus wire_user_class_value(WireFrame *frame, bool set)
{
    const WireSetClassInfoRequest *change = &frame->input.set_class_info;
    const WireGetClassInfoRequest *query = &frame->input.get_class_info;
    WindowingUserValue value = {
        .set = set, .offset = set ? change->offset : query->offset, .size = set ? change->size : query->size,
        .value = set ? change->value : 0, .ansi = set && change->ansi
    };
    return wire_status(windowing_user_class_value(frame->connection->runtime, frame->connection->process,
        set ? change->window : query->window, &value,
        set ? &frame->output.set_class_info.old_value : &frame->output.get_class_info.value));
}

WineBridgeNtStatus wire_user_window_value(WireFrame *frame, bool set)
{
    const WireSetWindowInfoRequest *change = &frame->input.set_window_info;
    const WireGetWindowInfoRequest *query = &frame->input.get_window_info;
    WindowingUserValue value = {
        .set = set, .offset = set ? change->offset : query->offset, .size = set ? change->size : query->size,
        .value = set ? change->value : 0, .ansi = set && change->ansi, .internal = set && change->internal
    };
    uint32_t handle = set ? change->handle : query->handle;
    bool old_ansi;
    RuntimeStatus status = windowing_user_window_value(frame->connection->runtime, frame->connection->process,
        handle, &value, set ? &frame->output.set_window_info.old_value : &frame->output.get_window_info.value,
        &old_ansi);
    if (status == RUNTIME_STATUS_OK) {
        if (set)
            frame->output.set_window_info.old_ansi = old_ansi;
        else
            frame->output.get_window_info.last_active = handle;
    }
    return wire_status(status);
}

WineBridgeNtStatus wire_user_initialize_window(WireFrame *frame)
{
    const WireInitWindowInfoRequest *input = &frame->input.init_window_info;
    WindowingHandle handle;
    RuntimeStatus status = wire_user_optional_window(frame, input->handle, &handle);
    uint32_t style = input->style, extended_style = input->extended_style;
    if (status == RUNTIME_STATUS_OK)
        status = windowing_user_window_styles(frame->connection->runtime, frame->connection->process,
                                              handle, true, &style, &extended_style);
    return wire_status(status);
}

WineBridgeNtStatus wire_user_shared_thread_object(WireFrame *frame, bool input)
{
    WineBridgeConnection *connection = frame->connection;
    uint32_t thread_id = input ? frame->input.get_thread_input.thread_id : connection->thread_id;
    WindowingDesktopLocator locator = {0};
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (input)
        status = windowing_input_locator(connection->runtime, connection->process, connection->thread_id,
                                         thread_id, &locator);
    else if (thread_id)
        status = windowing_queue_locator(connection->runtime, connection->process, thread_id, &locator);
    if (status == RUNTIME_STATUS_OK) {
        WireObjLocator *output = input ? &frame->output.get_thread_input.locator :
                                        &frame->output.get_msg_queue.locator;
        *output = (WireObjLocator){locator.id, locator.offset};
    }
    return wire_status(status);
}

WineBridgeNtStatus wire_user_window_property(WireFrame *frame, WindowingPropertyOperation operation)
{
    uint32_t handle, atom;
    uint64_t value = 0, old_value;
    if (operation == WINDOWING_SET_PROPERTY) {
        handle = frame->input.set_window_property.window;
        atom = frame->input.set_window_property.atom;
        value = frame->input.set_window_property.value;
    } else {
        handle = frame->input.get_window_property.window;
        atom = frame->input.get_window_property.atom;
    }
    uint16_t *name;
    size_t units;
    RuntimeStatus status = wire_utf16(frame->data, &name, &units);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    status = windowing_user_window_property(frame->connection->runtime, frame->connection->process,
                                            handle, operation, atom, name, units, value, &old_value);
    free(name);
    if (status == RUNTIME_STATUS_OK && operation != WINDOWING_SET_PROPERTY) {
        if (operation == WINDOWING_REMOVE_PROPERTY)
            frame->output.remove_window_property.value = old_value;
        else
            frame->output.get_window_property.value = old_value;
    }
    return wire_status(status);
}
