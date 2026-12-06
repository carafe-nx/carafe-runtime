#include <stdlib.h>
#include <string.h>

#include "protocol_internal.h"
#include "windowing.h"
#include "hid_devices.h"

enum {
    WIRE_MESSAGE_POSTED = 6,
    WIRE_MESSAGE_HARDWARE = 7,
    WIRE_MESSAGE_REMOVE = 1,
    WIRE_MESSAGE_QUEUE_SHIFT = 16,
    WIRE_INPUT_MOUSE = 0,
    WIRE_INPUT_KEYBOARD = 1,
    WIRE_INPUT_DEVICE_KEYBOARD = 1,
    WIRE_INPUT_DEVICE_MOUSE = 2,
    WIRE_RAW_INPUT_HID = 2,
    WIRE_HID_GENERIC_PAGE = 0x00010000,
    WIRE_HID_GAMEPAD_USAGE = 0x00010005,
    WIRE_RAW_INPUT_EXCLUDE = 0x10,
    WIRE_RAW_INPUT_PAGE_ONLY = 0x20,
    WIRE_RAW_INPUT_SINK = 0x100,
    WIRE_HWMSG_INJECTED = 1,
    WIRE_KEY_EXTENDED = 1,
    WIRE_KEY_UP = 2,
    WIRE_KEY_UNICODE = 4,
    WIRE_SWP_NO_ZORDER = 0x0004,
    WIRE_SWP_SHOW_WINDOW = 0x0040,
    WIRE_SWP_HIDE_WINDOW = 0x0080,
    WIRE_SWP_RECTANGLE_COUNT = 3,
    WIRE_DCX_WINDOW = 0x0001,
    WIRE_DCX_CLIP_CHILDREN = 0x0008,
    WIRE_DCX_CLIP_SIBLINGS = 0x0010,
    WIRE_DCX_PARENT_CLIP = 0x0020,
    WIRE_USER_OBJECT_SET_FLAGS = 1,
    WIRE_CARET_POSITION = 0x01,
    WIRE_CARET_HIDE = 0x02,
    WIRE_CARET_STATE = 0x04,
    WIRE_CAPTURE_MENU = 0x01,
    WIRE_CAPTURE_MOVE_SIZE = 0x02,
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
#define WIRE_STATUS_OBJECT_NAME_NOT_FOUND UINT32_C(0xc0000034)
#define WIRE_STATUS_CLASS_ALREADY_EXISTS UINT32_C(0xc0010582)
#define WIRE_STATUS_CLASS_DOES_NOT_EXIST UINT32_C(0xc0010583)
#define WIRE_STATUS_CLASS_HAS_WINDOWS UINT32_C(0xc0010584)
#define WIRE_STATUS_INVALID_WINDOW_HANDLE UINT32_C(0xc0010578)
#define WIRE_STATUS_INVALID_OBJECT_NAME UINT32_C(0xc0000033)
#define WIRE_WINDOW_TOPMOST UINT32_MAX
#define WIRE_WINDOW_NOT_TOPMOST (UINT32_MAX - 1)

_Static_assert(sizeof(WindowingMonitor) == 44, "monitor_info wire size");

static RuntimeStatus optional_window(WireFrame *frame, uint32_t cookie, WindowingHandle *out_window)
{
    *out_window = 0;
    if (!cookie)
        return RUNTIME_STATUS_OK;
    return windowing_user_lookup(frame->connection->runtime, frame->connection->process, cookie, out_window);
}

static RuntimeStatus export_window(WireFrame *frame, WindowingHandle window, uint32_t *out_cookie)
{
    return windowing_user_export(frame->connection->runtime, frame->connection->process, window, out_cookie);
}

static WineBridgeNtStatus named_scope(WireFrame *frame, bool station, bool create)
{
    WireAttributes attributes = {.name = frame->data};
    RuntimeStatus status = create ? wire_attributes(frame->data, &attributes) : RUNTIME_STATUS_OK;
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (attributes.remaining.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    uint32_t root = create ? attributes.value.rootdir : station ? frame->input.open_winstation.rootdir :
                                                                  frame->input.open_desktop.winsta;
    WindowingServerNamedRequest request = {0};
    if (root) {
        if (station)
            return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
        WireHandle handle;
        status = wire_lookup(frame, root, WIRE_HANDLE_STATION, &handle);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
        request.station = handle.native;
    }
    char *name;
    status = wire_utf8(attributes.name, &name);
    if (status != RUNTIME_STATUS_OK || !name)
        return status == RUNTIME_STATUS_OK ? WINE_BRIDGE_STATUS_INVALID_PARAMETER : wire_status(status);
    request.name = name;
    WindowingHandle native;
    size_t written;
    WineBridgeNtStatus result = wire_call(frame, false, frame->header->opcode, &request, sizeof(request),
                                          &native, sizeof(native), &written);
    free(name);
    if (result != WINE_BRIDGE_STATUS_SUCCESS && !(create && result == WINE_BRIDGE_STATUS_NAME_COLLISION))
        return result;
    if (written != sizeof(native))
        return WINE_BRIDGE_STATUS_UNSUCCESSFUL;
    uint32_t *output = station ? (create ? &frame->output.create_winstation.handle : &frame->output.open_winstation.handle) :
                                 (create ? &frame->output.create_desktop.handle : &frame->output.open_desktop.handle);
    WireHandle handle = {.native = native, .kind = station ? WIRE_HANDLE_STATION : WIRE_HANDLE_DESKTOP};
    return wire_status(wire_publish(frame, handle, false, output));
}

static RuntimeStatus locate_desktop(WireFrame *frame, WindowingHandle desktop, WireObjLocator *out_locator)
{
    WineBridgeConnection *connection = frame->connection;
    if (!connection->session.desktop_locator)
        return RUNTIME_STATUS_OK;
    WineBridgeDesktopLocator location;
    RuntimeStatus status = connection->session.desktop_locator(connection->session_context, connection->process,
                                                               desktop, &location);
    if (status == RUNTIME_STATUS_OK)
        *out_locator = (WireObjLocator){.id = location.id, .offset = location.offset};
    return status;
}

static WineBridgeNtStatus get_scope(WireFrame *frame, bool desktop)
{
    uint32_t thread_id = frame->input.get_thread_desktop.tid;
    WindowingServerThreadRequest request = {.thread_id = thread_id ? thread_id : frame->connection->thread_id};
    WindowingHandle native;
    WineBridgeNtStatus status = wire_call(frame, false, frame->header->opcode,
        desktop ? &request : NULL, desktop ? sizeof(request) : 0, &native, sizeof(native), NULL);
    if (status != WINE_BRIDGE_STATUS_SUCCESS)
        return status;
    if (desktop) {
        RuntimeStatus located = locate_desktop(frame, native, &frame->output.get_thread_desktop.locator);
        if (located != RUNTIME_STATUS_OK)
            return wire_status(located);
    }
    WireHandle handle = {.native = native, .kind = desktop ? WIRE_HANDLE_DESKTOP : WIRE_HANDLE_STATION};
    return wire_status(wire_publish(frame, handle, true, desktop ? &frame->output.get_thread_desktop.handle :
                                                                   &frame->output.get_process_winstation.handle));
}

static WineBridgeNtStatus set_scope(WireFrame *frame, uint32_t cookie, bool desktop)
{
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, cookie, desktop ? WIRE_HANDLE_DESKTOP : WIRE_HANDLE_STATION, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WireObjLocator location = {0};
    if (desktop) {
        status = locate_desktop(frame, handle.native, &location);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
    }
    WindowingServerThreadRequest request = {.thread_id = frame->connection->thread_id, .handle = handle.native};
    WineBridgeNtStatus result = wire_call(frame, false, frame->header->opcode,
                                           desktop ? (const void *)&request : &handle.native,
                                           desktop ? sizeof(request) : sizeof(handle.native), NULL, 0, NULL);
    if (desktop && result == WINE_BRIDGE_STATUS_SUCCESS)
        frame->output.set_thread_desktop.locator = location;
    return result;
}

static WineBridgeNtStatus close_scope(WireFrame *frame, uint32_t cookie, WireHandleKind kind)
{
    WireHandle handle;
    return wire_status(wire_remove(frame, cookie, kind, &handle));
}

static WineBridgeNtStatus create_window(WireFrame *frame)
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

static WineBridgeNtStatus destroy_window(WireFrame *frame)
{
    uint32_t cookie = frame->input.destroy_window.handle;
    WindowingHandle handle;
    RuntimeStatus status = optional_window(frame, cookie, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    return wire_call(frame, false, WINDOWING_DESTROY_WINDOW, &handle, sizeof(handle), NULL, 0, NULL);
}

static WineBridgeNtStatus get_window_tree(WireFrame *frame)
{
    WindowingHandle handle;
    RuntimeStatus status = optional_window(frame, frame->input.get_window_tree.handle, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WindowingWindowInfo info;
    WineBridgeNtStatus answer = wire_call(frame, false, WINDOWING_GET_WINDOW_TREE, &handle,
                                          sizeof(handle), &info, sizeof(info), NULL);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    WireGetWindowTreeReply *output = &frame->output.get_window_tree;
    status = export_window(frame, info.window.parent, &output->parent);
    if (status == RUNTIME_STATUS_OK)
        status = export_window(frame, info.next_sibling, &output->next_sibling);
    if (status == RUNTIME_STATUS_OK)
        status = export_window(frame, info.first_child, &output->first_child);
    return wire_status(status);
}

static WineBridgeNtStatus get_windows_at_point(WireFrame *frame)
{
    const WireGetWindowsAtPointRequest *request = &frame->input.get_windows_at_point;
    WindowingHandle parent;
    RuntimeStatus status = optional_window(frame, request->parent, &parent);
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
        return optional_window(frame, request->previous, out_after);
    }
    return RUNTIME_STATUS_OK;
}

static WineBridgeNtStatus position_window(WireFrame *frame)
{
    const WireSetWindowPosRequest *input = &frame->input.set_window_pos;
    WireRectangle extra[WIRE_SWP_RECTANGLE_COUNT];
    if (frame->data.size > sizeof(extra) || frame->data.size % sizeof(WireRectangle))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    if (frame->data.size)
        memcpy(extra, frame->data.data, frame->data.size);
    WindowingHandle handle, surface, after;
    WindowingStackOrder order;
    RuntimeStatus status = optional_window(frame, input->handle, &handle);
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
        status = export_window(frame, surface, &reply->surface_win);
    return wire_status(status);
}

static WineBridgeNtStatus get_visible_region(WireFrame *frame)
{
    const WireGetVisibleRegionRequest *request = &frame->input.get_visible_region;
    WireGetVisibleRegionReply *reply = &frame->output.get_visible_region;
    WindowingHandle window;
    RuntimeStatus status = optional_window(frame, request->window, &window);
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
    status = export_window(frame, dc.surface_window, &reply->top_window);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    reply->top_rectangle = wire_rectangle(dc.surface);
    reply->window_rectangle = wire_rectangle(dc.window);
    reply->paint_flags = dc.surface_flags;
    frame->reply->size = size;
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static WineBridgeNtStatus get_queue_handle(WireFrame *frame)
{
    WindowingServerThreadRequest request = {.thread_id = frame->connection->thread_id};
    ServerObject *waitable;
    WineBridgeNtStatus answer = wire_call(frame, false, WINDOWING_GET_QUEUE_WAITABLE, &request, sizeof(request),
                                          &waitable, sizeof(waitable), NULL);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    ServerHandle native;
    RuntimeStatus status = processes_handle_allocate(frame->connection->runtime, wire_pid(frame), waitable,
                                                      WIRE_SYNCHRONIZE, false, &native);
    server_object_release(waitable);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WireHandle handle = {.kind = WIRE_HANDLE_WAITABLE, .native = native};
    status = wire_publish(frame, handle, false, &frame->output.get_msg_queue_handle.handle);
    if (status != RUNTIME_STATUS_OK) {
        RuntimeStatus cleanup = processes_handle_close(frame->connection->runtime, wire_pid(frame), native);
        if (cleanup != RUNTIME_STATUS_OK)
            return wire_status(cleanup);
    }
    return wire_status(status);
}

static WineBridgeNtStatus queue_status(WireFrame *frame, bool set)
{
    WindowingServerQueueRequest request = {.thread_id = frame->connection->thread_id};
    if (set) {
        request.wake_mask = frame->input.set_queue_mask.wake_mask & WINDOWING_QUEUE_ALL;
        request.changed_mask = frame->input.set_queue_mask.changed_mask & WINDOWING_QUEUE_ALL;
        WineBridgeNtStatus answer = wire_call(frame, false, WINDOWING_SET_QUEUE_MASK, &request, sizeof(request),
                                              NULL, 0, NULL);
        if (answer != WINE_BRIDGE_STATUS_SUCCESS)
            return answer;
    } else {
        request.acknowledge_mask = frame->input.get_queue_status.clear_bits & WINDOWING_QUEUE_ALL;
    }
    WindowingQueueStatus reply;
    WineBridgeNtStatus answer = wire_call(frame, false, WINDOWING_GET_QUEUE_STATUS, &request, sizeof(request),
                                          &reply, sizeof(reply), NULL);
    if (answer == WINE_BRIDGE_STATUS_SUCCESS) {
        if (set) {
            frame->output.set_queue_mask.wake_bits = reply.wake_bits;
            frame->output.set_queue_mask.changed_bits = reply.changed_bits;
        } else {
            frame->output.get_queue_status.wake_bits = reply.wake_bits;
            frame->output.get_queue_status.changed_bits = reply.changed_bits;
        }
    }
    return answer;
}

static WineBridgeNtStatus post_message(WireFrame *frame)
{
    const WireSendMessageRequest *input = &frame->input.send_message;
    if (input->type != WIRE_MESSAGE_POSTED || frame->data.size)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    WindowingServerMessageRequest request = {
        .thread_id = input->id, .posted = true,
        .message = {.code = input->msg, .parameter = input->wparam, .detail = input->lparam}
    };
    RuntimeStatus status = optional_window(frame, input->win, &request.message.window);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    uint64_t unused;
    return wire_call(frame, false, WINDOWING_SEND_MESSAGE, &request, sizeof(request), &unused, sizeof(unused), NULL);
}

static WineBridgeNtStatus get_message(WireFrame *frame)
{
    const WireGetMessageRequest *input = &frame->input.get_message;
    if (input->internal)
        return WIRE_STATUS_PENDING;
    WindowingMessageFilter request = {
        .thread_id = frame->connection->thread_id, .categories = (input->flags >> WIRE_MESSAGE_QUEUE_SHIFT) &
                                                                 WINDOWING_QUEUE_ALL,
        .first_code = input->get_first, .last_code = input->get_last ? input->get_last : UINT32_MAX,
        .remove = (input->flags & WIRE_MESSAGE_REMOVE) != 0,
        .acknowledge_input = true, .skip_input_id = input->hw_id
    };
    if (input->get_win == UINT32_MAX || input->get_win == 1) {
        request.window = WINDOWING_THREAD_MESSAGES;
    } else {
        RuntimeStatus status = optional_window(frame, input->get_win, &request.window);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
    }
    WindowingMessage result;
    WineBridgeNtStatus answer = wire_call(frame, false, WINDOWING_GET_MESSAGE, &request, sizeof(request),
                                          &result, sizeof(result), NULL);
    if (answer == WINE_BRIDGE_STATUS_INVALID_HANDLE) {
        RuntimeStatus status = windowing_set_queue_mask(frame->connection->runtime, frame->connection->process,
            request.thread_id, input->wake_mask & WINDOWING_QUEUE_ALL, input->changed_mask & WINDOWING_QUEUE_ALL);
        return status == RUNTIME_STATUS_OK ? WIRE_STATUS_PENDING : wire_status(status);
    }
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    if (result.send_token)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    WireGetMessageReply *output = &frame->output.get_message;
    RuntimeStatus status = export_window(frame, result.window, &output->win);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    output->msg = result.code;
    output->wparam = result.parameter;
    output->lparam = result.detail;
    output->type = result.input_id ? WIRE_MESSAGE_HARDWARE : WIRE_MESSAGE_POSTED;
    output->x = result.x;
    output->y = result.y;
    output->time = (uint32_t)result.time_ms;
    if (result.input_id) {
        WireHardwareMessageData hardware = {
            .info = result.input_info, .size = sizeof(hardware), .id = result.input_id, .flags = result.input_flags,
            .device = result.category == WINDOWING_QUEUE_KEY ? WIRE_INPUT_DEVICE_KEYBOARD : WIRE_INPUT_DEVICE_MOUSE,
            .origin = result.input_origin
        };
        uint32_t hid[2] = {result.raw_size, 1};
        if (result.raw_size) {
            hardware.size += sizeof(hid) + result.raw_size;
            hardware.device = 0;
            hardware.raw_input[0] = WIRE_RAW_INPUT_HID;
            hardware.raw_input[1] = result.raw_device;
            hardware.raw_input[2] = (uint32_t)result.parameter;
            hardware.raw_input[3] = WIRE_HID_GAMEPAD_USAGE;
        }
        output->total = hardware.size;
        if (frame->reply->capacity < hardware.size)
            return WIRE_STATUS_BUFFER_OVERFLOW;
        memcpy(frame->reply->data, &hardware, sizeof(hardware));
        if (result.raw_size) {
            uint8_t *payload = (uint8_t *)frame->reply->data + sizeof(hardware);
            memcpy(payload, hid, sizeof(hid));
            memcpy(payload + sizeof(hid), result.raw_report, result.raw_size);
        }
        frame->reply->size = hardware.size;
    }
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static WineBridgeNtStatus update_rawinput_devices(WireFrame *frame)
{
    if (frame->data.size % sizeof(WireRawInputRegistration))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    WireRawInputRegistration selected = {0};
    for (size_t offset = 0; offset < frame->data.size; offset += sizeof(selected)) {
        WireRawInputRegistration entry;
        memcpy(&entry, (const uint8_t *)frame->data.data + offset, sizeof(entry));
        if (entry.usage == WIRE_HID_GAMEPAD_USAGE) {
            selected = entry;
            break;
        }
        if (entry.usage == WIRE_HID_GENERIC_PAGE && (entry.flags & WIRE_RAW_INPUT_PAGE_ONLY))
            selected = entry;
    }
    if (selected.flags & WIRE_RAW_INPUT_EXCLUDE)
        selected = (WireRawInputRegistration){0};
    WineBridgeConnection *connection = frame->connection;
    return wire_status(windowing_register_raw_gamepad(connection->runtime, connection->process,
                       selected.usage ? wine_hid_rawinput_handle : 0, selected.target,
                       (selected.flags & WIRE_RAW_INPUT_SINK) != 0));
}

static void pack_raw_input(uint8_t *output, const WindowingMessage *message, uint32_t size, uint32_t header_size)
{
    uint32_t header[] = {WIRE_RAW_INPUT_HID, size};
    const uint64_t parameters[] = {message->raw_device, message->parameter};
    const uint32_t hid[] = {message->raw_size, 1};
    memcpy(output, header, sizeof(header));
    size_t handle_size = (header_size - sizeof(header)) / 2;
    for (size_t index = 0; index < sizeof(parameters) / sizeof(*parameters); ++index)
        memcpy(output + sizeof(header) + index * handle_size, &parameters[index], handle_size);
    memcpy(output + header_size, hid, sizeof(hid));
    memcpy(output + header_size + sizeof(hid), message->raw_report, message->raw_size);
}

static WineBridgeNtStatus get_rawinput_buffer(WireFrame *frame)
{
    enum { RAWINPUT_HEADER_32 = 16, RAWINPUT_HEADER_64 = 24, RAWHID_HEADER = 8 };
    const WireGetRawInputBufferRequest *input = &frame->input.get_rawinput_buffer;
    if (frame->data.size || (input->header_size != RAWINPUT_HEADER_32 && input->header_size != RAWINPUT_HEADER_64))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    WineBridgeConnection *connection = frame->connection;
    const WindowingMessageFilter filter = {.thread_id = connection->thread_id, .categories = WINDOWING_QUEUE_RAW_INPUT,
        .first_code = WINDOWING_WM_INPUT, .last_code = WINDOWING_WM_INPUT};
    size_t alignment = input->header_size == RAWINPUT_HEADER_32 ? 4 : 8;
    size_t capacity = frame->reply->capacity & ~(alignment - 1);
    WireGetRawInputBufferReply *reply = &frame->output.get_rawinput_buffer;
    for (;;) {
        WindowingMessage message;
        RuntimeStatus status = windowing_get_message(connection->runtime, connection->process, &filter, &message);
        if (status == RUNTIME_STATUS_NOT_FOUND)
            return WINE_BRIDGE_STATUS_SUCCESS;
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
        uint32_t size = input->header_size + RAWHID_HEADER + message.raw_size;
        if (!input->read_data) {
            reply->next_size = size;
            return WINE_BRIDGE_STATUS_SUCCESS;
        }
        size_t padded_size = (size + alignment - 1) & ~(alignment - 1);
        if (padded_size > capacity - frame->reply->size) {
            reply->next_size = size;
            return reply->count ? WINE_BRIDGE_STATUS_SUCCESS : WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
        }
        status = windowing_accept_input(connection->runtime, connection->process, connection->thread_id, message.input_id);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
        uint8_t *destination = (uint8_t *)frame->reply->data + frame->reply->size;
        pack_raw_input(destination, &message, size, input->header_size);
        memset(destination + size, 0, padded_size - size);
        frame->reply->size += padded_size;
        reply->time = (uint32_t)message.time_ms;
        ++reply->count;
    }
}

static WineBridgeNtStatus send_hardware_message(WireFrame *frame)
{
    const WireSendHardwareMessageRequest *input = &frame->input.send_hardware_message;
    WindowingHardwareInput hardware = {
        .window = input->window,
        .origin = input->flags & WIRE_HWMSG_INJECTED ? WINDOWING_INPUT_INJECTED : WINDOWING_INPUT_HARDWARE
    };
    if (input->input.type == WIRE_INPUT_MOUSE) {
        if (input->input.mouse.raw_count || frame->data.size)
            return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
        hardware.x = input->input.mouse.x;
        hardware.y = input->input.mouse.y;
        hardware.mouse_data = input->input.mouse.data;
        hardware.flags = input->input.mouse.flags;
        hardware.info = input->input.mouse.info;
        hardware.time = input->input.mouse.time;
    } else if (input->input.type == WIRE_INPUT_KEYBOARD) {
        if (frame->data.size || input->input.keyboard.virtual_key > UINT8_MAX)
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        uint32_t flags = input->input.keyboard.flags;
        hardware.keyboard = true;
        hardware.unicode_packet = (flags & WIRE_KEY_UNICODE) && !input->input.keyboard.virtual_key;
        if (hardware.unicode_packet)
            hardware.unicode = input->input.keyboard.scan;
        hardware.key = (WindowingKeyInput){
            .virtual_key = (uint8_t)input->input.keyboard.virtual_key,
            .scan_code = input->input.keyboard.scan,
            .down = !(flags & WIRE_KEY_UP), .extended = (flags & WIRE_KEY_EXTENDED) != 0
        };
        hardware.info = input->input.keyboard.info;
        hardware.time = input->input.keyboard.time;
    } else {
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    }
    WineBridgeConnection *connection = frame->connection;
    WindowingCursorPosition position = {0};
    RuntimeStatus status = windowing_send_hardware_input(connection->runtime, connection->process,
                                                        connection->thread_id, &hardware, &position);
    WireSendHardwareMessageReply *output = &frame->output.send_hardware_message;
    output->previous_x = position.previous_x;
    output->previous_y = position.previous_y;
    output->x = position.x;
    output->y = position.y;
    return wire_status(status);
}

static WineBridgeNtStatus change_cursor(WireFrame *frame)
{
    const WireSetCursorRequest *input = &frame->input.set_cursor;
    WindowingCursorChange change = {
        .flags = input->flags, .handle = input->handle, .count = input->show_count, .x = input->x, .y = input->y,
        .clip = {input->clip[0], input->clip[1], input->clip[2], input->clip[3]}
    };
    WindowingCursorResult result;
    WineBridgeConnection *connection = frame->connection;
    RuntimeStatus status = windowing_change_cursor(connection->runtime, connection->process,
                                                   connection->thread_id, &change, &result);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WireSetCursorReply *output = &frame->output.set_cursor;
    output->previous_handle = result.previous_handle;
    output->previous_count = result.previous_count;
    output->previous_x = result.position.previous_x;
    output->previous_y = result.position.previous_y;
    output->x = result.position.x;
    output->y = result.position.y;
    output->clip[0] = result.clip.left;
    output->clip[1] = result.clip.top;
    output->clip[2] = result.clip.right;
    output->clip[3] = result.clip.bottom;
    output->changed = result.changed;
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static WineBridgeNtStatus window_search(WireFrame *frame, bool classes)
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

static WineBridgeNtStatus get_windows_offset(WireFrame *frame)
{
    const WireGetWindowsOffsetRequest *input = &frame->input.get_windows_offset;
    WireGetWindowsOffsetReply *output = &frame->output.get_windows_offset;
    bool mirror = false;
    RuntimeStatus status = windowing_user_offset(frame->connection->runtime, frame->connection->process,
        input->from, input->to, (WindowingRatio){input->dpi.num, input->dpi.den}, &output->x, &output->y, &mirror);
    output->mirror = mirror;
    return status == RUNTIME_STATUS_NOT_FOUND ? WIRE_STATUS_INVALID_WINDOW_HANDLE : wire_status(status);
}

static WineBridgeNtStatus get_window_rectangles(WireFrame *frame)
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

static WineBridgeNtStatus clipboard_owner(WireFrame *frame, uint32_t *out_owner)
{
    WindowingHandle owner;
    RuntimeStatus status = windowing_clipboard_owner(frame->connection->runtime, frame->connection->process, &owner);
    if (status == RUNTIME_STATUS_OK)
        status = export_window(frame, owner, out_owner);
    return wire_status(status);
}

static WineBridgeNtStatus clipboard_request(WireFrame *frame)
{
    RuntimeContext *runtime = frame->connection->runtime;
    GuestProcess *process = frame->connection->process;
    uint32_t thread = frame->connection->thread_id;
    RuntimeStatus status;
    switch (frame->header->opcode) {
    case WIRE_GET_CLIPBOARD_INFO: {
        WindowingClipboardInfo info;
        status = windowing_clipboard_info(runtime, process, &info);
        if (status == RUNTIME_STATUS_OK) {
            WireGetClipboardInfoReply *output = &frame->output.get_clipboard_info;
            output->window = info.window;
            output->owner = info.owner;
            output->viewer = info.viewer;
            output->sequence = info.sequence;
        }
        return wire_status(status);
    }
    case WIRE_OPEN_CLIPBOARD: {
        WindowingHandle window;
        status = optional_window(frame, frame->input.open_clipboard.window, &window);
        if (status == RUNTIME_STATUS_OK)
            status = windowing_open_clipboard(runtime, process, thread, window);
        return status == RUNTIME_STATUS_OK ? clipboard_owner(frame, &frame->output.open_clipboard.owner) :
                                            wire_status(status);
    }
    case WIRE_CLOSE_CLIPBOARD:
        status = windowing_close_clipboard(runtime, process, thread);
        return status == RUNTIME_STATUS_OK ? clipboard_owner(frame, &frame->output.close_clipboard.owner) :
                                            wire_status(status);
    case WIRE_EMPTY_CLIPBOARD:
        return wire_status(windowing_empty_clipboard(runtime, process, thread));
    case WIRE_SET_CLIPBOARD_DATA:
        return wire_status(windowing_set_clipboard(runtime, process, thread, frame->input.set_clipboard_data.format,
                                                   frame->data.data, frame->data.size));
    default: {
        size_t size = 0;
        status = windowing_get_clipboard(runtime, process, thread, frame->input.get_clipboard_data.format,
                                         frame->reply->data, frame->reply->capacity, &size);
        if (size > UINT32_MAX)
            return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
        frame->output.get_clipboard_data.total = (uint32_t)size;
        if (status == RUNTIME_STATUS_LIMIT_REACHED)
            return WIRE_STATUS_BUFFER_OVERFLOW;
        if (status == RUNTIME_STATUS_NOT_FOUND)
            return WIRE_STATUS_OBJECT_NAME_NOT_FOUND;
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
        frame->reply->size = size;
        return clipboard_owner(frame, &frame->output.get_clipboard_data.owner);
    }
    }
}

static WineBridgeNtStatus class_registration(WireFrame *frame, bool create)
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

static WineBridgeNtStatus class_value(WireFrame *frame, bool set)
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

static WineBridgeNtStatus window_value(WireFrame *frame, bool set)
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

static WineBridgeNtStatus initialize_window(WireFrame *frame)
{
    const WireInitWindowInfoRequest *input = &frame->input.init_window_info;
    WindowingHandle handle;
    RuntimeStatus status = optional_window(frame, input->handle, &handle);
    uint32_t style = input->style, extended_style = input->extended_style;
    if (status == RUNTIME_STATUS_OK)
        status = windowing_user_window_styles(frame->connection->runtime, frame->connection->process,
                                              handle, true, &style, &extended_style);
    return wire_status(status);
}

static WineBridgeNtStatus user_object_info(WireFrame *frame)
{
    const WireSetUserObjectInfoRequest *input = &frame->input.set_user_object_info;
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, input->handle, WIRE_HANDLE_ANY, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (handle.kind != WIRE_HANDLE_STATION && handle.kind != WIRE_HANDLE_DESKTOP)
        return WIRE_STATUS_OBJECT_TYPE_MISMATCH;
    WindowingUserObjectInfo info;
    status = windowing_user_object_info(frame->connection->runtime, frame->connection->process, handle.native,
        handle.kind == WIRE_HANDLE_DESKTOP, input->flags & WIRE_USER_OBJECT_SET_FLAGS, input->object_flags, &info);
    if (status == RUNTIME_STATUS_OK) {
        frame->output.set_user_object_info.old_flags = info.flags;
        frame->output.set_user_object_info.desktop = info.desktop;
    }
    return wire_status(status);
}

static WineBridgeNtStatus shared_thread_object(WireFrame *frame, bool input)
{
    WineBridgeConnection *connection = frame->connection;
    uint32_t thread_id = input ? frame->input.get_thread_input.thread_id : connection->thread_id;
    WindowingDesktopLocator locator = {0};
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (thread_id) {
        status = input ? windowing_input_locator(connection->runtime, connection->process, thread_id, &locator) :
                         windowing_queue_locator(connection->runtime, connection->process, thread_id, &locator);
    }
    if (status == RUNTIME_STATUS_OK) {
        WireObjLocator *output = input ? &frame->output.get_thread_input.locator :
                                        &frame->output.get_msg_queue.locator;
        *output = (WireObjLocator){locator.id, locator.offset};
    }
    return wire_status(status);
}

static WineBridgeNtStatus window_property(WireFrame *frame, WindowingPropertyOperation operation)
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

static WineBridgeNtStatus redraw_window(WireFrame *frame)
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
    RuntimeStatus status = optional_window(frame, request->window, &window);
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

static WineBridgeNtStatus set_window_text(WireFrame *frame)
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

static WineBridgeNtStatus get_window_text(WireFrame *frame)
{
    size_t length;
    RuntimeStatus status = windowing_user_get_window_text(frame->connection->runtime, frame->connection->process,
        frame->input.get_window_text.window, frame->reply->data, frame->reply->capacity, &frame->reply->size, &length);
    if (status == RUNTIME_STATUS_OK)
        frame->output.get_window_text.length = (uint32_t)length;
    return wire_status(status);
}

static WineBridgeNtStatus get_window_region(WireFrame *frame)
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

static WineBridgeNtStatus set_window_region(WireFrame *frame)
{
    if (frame->data.size % sizeof(WireRectangle))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    WindowingHandle window;
    uint32_t cookie = frame->input.set_window_region.window;
    RuntimeStatus status = windowing_user_set_window_region(frame->connection->runtime, frame->connection->process,
        cookie, frame->data.data, frame->data.size / sizeof(WireRectangle));
    if (status == RUNTIME_STATUS_OK && frame->input.set_window_region.redraw) {
        status = optional_window(frame, cookie, &window);
        if (status == RUNTIME_STATUS_OK) {
            WindowingInvalidation invalidate = {.window = window, .whole_window = true,
                .flags = WINDOWING_PAINT_FRAME | WINDOWING_PAINT_ERASE | WINDOWING_PAINT_CHILDREN};
            status = windowing_invalidate(frame->connection->runtime, frame->connection->process, &invalidate);
        }
    }
    return wire_status(status);
}

static WineBridgeNtStatus update_region(WireFrame *frame)
{
    const WireGetUpdateRegionRequest *request = &frame->input.get_update_region;
    WireGetUpdateRegionReply *reply = &frame->output.get_update_region;
    WindowingHandle window, after, updated;
    RuntimeStatus status = optional_window(frame, request->window, &window);
    if (status == RUNTIME_STATUS_OK)
        status = optional_window(frame, request->from_child, &after);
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
    status = export_window(frame, updated, &reply->child);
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

static WineBridgeNtStatus get_window_list(WireFrame *frame)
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

static WineBridgeNtStatus caret_request(WireFrame *frame, bool set_window)
{
    WineBridgeConnection *connection = frame->connection;
    WindowingCaret previous = {0};
    RuntimeStatus status;
    if (set_window) {
        const WireSetCaretWindowRequest *request = &frame->input.set_caret_window;
        status = windowing_set_caret_window(connection->runtime, connection->process, connection->thread_id,
                                           request->window, request->width, request->height, &previous);
    } else {
        const WireSetCaretInfoRequest *request = &frame->input.set_caret_info;
        WindowingCaretChange change = {
            .window = request->window, .x = request->x, .y = request->y, .hide_delta = request->hide,
            .state = (WindowingCaretState)request->state, .move = request->flags & WIRE_CARET_POSITION,
            .change_hide = request->flags & WIRE_CARET_HIDE, .change_state = request->flags & WIRE_CARET_STATE
        };
        status = windowing_set_caret_info(connection->runtime, connection->process, connection->thread_id,
                                         &change, &previous);
    }
    frame->output.caret.window = previous.window;
    frame->output.caret.bounds = (WireRectangle){previous.bounds.left, previous.bounds.top,
                                                previous.bounds.right, previous.bounds.bottom};
    frame->output.caret.hide = previous.hide_count;
    frame->output.caret.state = previous.visible;
    return wire_status(status);
}

static WineBridgeNtStatus set_foreground_window(WireFrame *frame)
{
    WineBridgeConnection *connection = frame->connection;
    const WireSetForegroundWindowRequest *request = &frame->input.set_foreground_window;
    WindowingForegroundChange change;
    RuntimeStatus status = windowing_set_foreground_window(connection->runtime, connection->process,
        connection->thread_id, request->window, request->internal != 0, &change);
    if (status == RUNTIME_STATUS_OK) {
        frame->output.set_foreground_window.previous = change.previous;
        frame->output.set_foreground_window.notify_previous = change.notify_previous;
        frame->output.set_foreground_window.notify_new = change.notify_new;
    }
    return wire_status(status);
}

static WineBridgeNtStatus set_capture_window(WireFrame *frame)
{
    WineBridgeConnection *connection = frame->connection;
    const WireSetCaptureWindowRequest *request = &frame->input.set_capture_window;
    WindowingCaptureChange change;
    RuntimeStatus status = windowing_set_capture_window(connection->runtime, connection->process,
        connection->thread_id, request->window, request->flags & WIRE_CAPTURE_MENU,
        request->flags & WIRE_CAPTURE_MOVE_SIZE, &change);
    if (status == RUNTIME_STATUS_OK) {
        frame->output.set_capture_window.previous = change.previous;
        frame->output.set_capture_window.window = change.window;
    }
    return wire_status(status);
}

static WineBridgeNtStatus window_layered_info(WireFrame *frame, bool set)
{
    const WireSetWindowLayeredInfoRequest *request = &frame->input.set_window_layered_info;
    WindowingHandle window;
    RuntimeStatus status = optional_window(frame, set ? request->window : frame->input.get_window_layered_info.window,
                                          &window);
    if (status != RUNTIME_STATUS_OK || !window)
        return WIRE_STATUS_INVALID_WINDOW_HANDLE;
    WindowingLayeredAttributes attributes = {0};
    if (set)
        attributes = (WindowingLayeredAttributes){request->color_key, request->alpha, request->flags};
    status = windowing_layered_attributes(frame->connection->runtime, frame->connection->process, window,
                                          set, &attributes);
    if (status == RUNTIME_STATUS_NOT_FOUND)
        return WIRE_STATUS_INVALID_WINDOW_HANDLE;
    if (!set && status == RUNTIME_STATUS_OK) {
        frame->output.get_window_layered_info.color_key = attributes.color_key;
        frame->output.get_window_layered_info.alpha = attributes.alpha;
        frame->output.get_window_layered_info.flags = attributes.flags;
    }
    return wire_status(status);
}

static WineBridgeNtStatus wire_atom_name(WireFrame *frame, bool find, bool user)
{
    if (!frame->data.size)
        return WIRE_STATUS_INVALID_OBJECT_NAME;
    WindowingAtomRequest request = {.operation = find ? WINDOWING_ATOM_FIND : WINDOWING_ATOM_ADD, .user = user};
    uint16_t *name;
    RuntimeStatus status = wire_utf16(frame->data, &name, &request.units);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    request.name = name;
    WindowingAtomResult result;
    status = windowing_atom(frame->connection->runtime, &request, &result, NULL, 0);
    free(name);
    if (status == RUNTIME_STATUS_OK)
        frame->output.atom_handle.atom = result.atom;
    if (status == RUNTIME_STATUS_NOT_FOUND)
        return WIRE_STATUS_OBJECT_NAME_NOT_FOUND;
    return wire_status(status);
}

static WineBridgeNtStatus wire_atom_handle(WireFrame *frame, bool remove, bool user)
{
    WindowingAtomRequest request = {.operation = remove ? WINDOWING_ATOM_REMOVE : WINDOWING_ATOM_QUERY,
                                    .user = user, .atom = frame->input.atom_handle.atom};
    WindowingAtomResult result = {0};
    size_t capacity = frame->reply->capacity;
    RuntimeStatus status = windowing_atom(frame->connection->runtime, &request, &result, frame->reply->data, capacity);
    if (status == RUNTIME_STATUS_OK && !remove)
        frame->reply->size = capacity < result.size ? capacity : result.size;
    if (user)
        frame->output.user_atom_name.total = (uint32_t)result.size;
    else if (!remove) {
        frame->output.atom_info.count = status == RUNTIME_STATUS_OK ? (int32_t)result.references : -1;
        frame->output.atom_info.total = (uint32_t)result.size;
    }
    return wire_status(status);
}

WineBridgeNtStatus wine_wire_user(WireFrame *frame)
{
    uint32_t opcode = frame->header->opcode;
    switch (opcode) {
    case WIRE_ADD_ATOM: return wire_atom_name(frame, false, false);
    case WIRE_FIND_ATOM: return wire_atom_name(frame, true, false);
    case WIRE_ADD_USER_ATOM: return wire_atom_name(frame, false, true);
    case WIRE_CREATE_WINSTATION: return named_scope(frame, true, true);
    case WIRE_SET_WINSTATION_MONITORS:
        return wire_status(windowing_set_station_monitors(frame->connection->runtime, frame->connection->process,
            frame->data.data, frame->data.size, frame->input.set_winstation_monitors.increment != 0,
            &frame->output.set_winstation_monitors.serial));
    case WIRE_OPEN_WINSTATION: return named_scope(frame, true, false);
    case WIRE_CREATE_DESKTOP: return named_scope(frame, false, true);
    case WIRE_OPEN_DESKTOP: return named_scope(frame, false, false);
    case WIRE_CREATE_WINDOW: return create_window(frame);
    case WIRE_CREATE_CLASS: return class_registration(frame, true);
    case WIRE_DESTROY_CLASS: return class_registration(frame, false);
    case WIRE_SET_WINDOW_POS: return position_window(frame);
    case WIRE_REDRAW_WINDOW: return redraw_window(frame);
    case WIRE_SET_WINDOW_TEXT: return set_window_text(frame);
    case WIRE_SET_WINDOW_REGION: return set_window_region(frame);
    case WIRE_SET_WINDOW_PROPERTY: return window_property(frame, WINDOWING_SET_PROPERTY);
    case WIRE_GET_WINDOW_PROPERTY: return window_property(frame, WINDOWING_GET_PROPERTY);
    case WIRE_REMOVE_WINDOW_PROPERTY: return window_property(frame, WINDOWING_REMOVE_PROPERTY);
    case WIRE_SEND_MESSAGE: return post_message(frame);
    case WIRE_SEND_HARDWARE_MESSAGE: return send_hardware_message(frame);
    case WIRE_GET_RAWINPUT_BUFFER: return get_rawinput_buffer(frame);
    case WIRE_UPDATE_RAWINPUT_DEVICES: return update_rawinput_devices(frame);
    case WIRE_GET_CLASS_WINDOWS: return window_search(frame, true);
    case WIRE_SET_CLIPBOARD_DATA: return clipboard_request(frame);
    default: break;
    }
    if (frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    switch (opcode) {
    case WIRE_DELETE_ATOM: return wire_atom_handle(frame, true, false);
    case WIRE_GET_ATOM_INFORMATION: return wire_atom_handle(frame, false, false);
    case WIRE_GET_USER_ATOM_NAME: return wire_atom_handle(frame, false, true);
    case WIRE_GET_PROCESS_WINSTATION: return get_scope(frame, false);
    case WIRE_GET_THREAD_DESKTOP: return get_scope(frame, true);
    case WIRE_SET_PROCESS_WINSTATION: return set_scope(frame, frame->input.set_process_winstation.handle, false);
    case WIRE_SET_THREAD_DESKTOP: return set_scope(frame, frame->input.set_thread_desktop.handle, true);
    case WIRE_CLOSE_WINSTATION: return close_scope(frame, frame->input.close_winstation.handle, WIRE_HANDLE_STATION);
    case WIRE_CLOSE_DESKTOP: return close_scope(frame, frame->input.close_desktop.handle, WIRE_HANDLE_DESKTOP);
    case WIRE_DESTROY_WINDOW: return destroy_window(frame);
    case WIRE_GET_DESKTOP_WINDOW:
        return wire_status(windowing_get_desktop_windows(frame->connection->runtime, frame->connection->process,
            frame->connection->thread_id, &frame->output.get_desktop_window.top_window,
            &frame->output.get_desktop_window.message_window));
    case WIRE_GET_WINDOW_INFO: return window_value(frame, false);
    case WIRE_SET_WINDOW_INFO: return window_value(frame, true);
    case WIRE_INIT_WINDOW_INFO: return initialize_window(frame);
    case WIRE_GET_CLASS_INFO: return class_value(frame, false);
    case WIRE_SET_CLASS_INFO: return class_value(frame, true);
    case WIRE_SET_USER_OBJECT_INFO: return user_object_info(frame);
    case WIRE_GET_THREAD_INPUT: return shared_thread_object(frame, true);
    case WIRE_GET_MSG_QUEUE: return shared_thread_object(frame, false);
    case WIRE_GET_UPDATE_REGION: return update_region(frame);
    case WIRE_GET_VISIBLE_REGION: return get_visible_region(frame);
    case WIRE_GET_WINDOW_TEXT: return get_window_text(frame);
    case WIRE_GET_WINDOW_REGION: return get_window_region(frame);
    case WIRE_ALLOC_USER_HANDLE:
        return wire_status(windowing_allocate_user_handle(frame->connection->runtime, frame->connection->process,
            frame->connection->thread_id, frame->input.alloc_user_handle.type, &frame->output.alloc_user_handle.handle));
    case WIRE_FREE_USER_HANDLE:
        return wire_status(windowing_free_user_handle(frame->connection->runtime, frame->connection->process,
            frame->input.free_user_handle.handle, frame->input.free_user_handle.type));
    case WIRE_GET_WINDOWS_AT_POINT: return get_windows_at_point(frame);
    case WIRE_GET_WINDOW_TREE: return get_window_tree(frame);
    case WIRE_GET_WINDOW_LIST: return get_window_list(frame);
    case WIRE_SET_PARENT: {
        const WireSetParentRequest *input = &frame->input.set_parent;
        WireSetParentReply *output = &frame->output.set_parent;
        RuntimeStatus status = windowing_set_user_parent(frame->connection->runtime, frame->connection->process,
                                                         input->handle, input->parent,
                                                         &output->old_parent, &output->full_parent);
        return status == RUNTIME_STATUS_NOT_FOUND ? WIRE_STATUS_INVALID_WINDOW_HANDLE : wire_status(status);
    }
    case WIRE_GET_WINDOW_PARENTS: return window_search(frame, false);
    case WIRE_GET_WINDOWS_OFFSET: return get_windows_offset(frame);
    case WIRE_GET_WINDOW_RECTANGLES: return get_window_rectangles(frame);
    case WIRE_SET_CURSOR: return change_cursor(frame);
    case WIRE_SET_CARET_WINDOW: return caret_request(frame, true);
    case WIRE_SET_CARET_INFO: return caret_request(frame, false);
    case WIRE_SET_FOREGROUND_WINDOW: return set_foreground_window(frame);
    case WIRE_SET_FOCUS_WINDOW:
    case WIRE_SET_ACTIVE_WINDOW:
        return wire_status(windowing_set_input_window(frame->connection->runtime, frame->connection->process,
            frame->connection->thread_id, frame->input.set_input_window.window, opcode == WIRE_SET_ACTIVE_WINDOW,
            &frame->output.set_input_window.previous));
    case WIRE_SET_CAPTURE_WINDOW: return set_capture_window(frame);
    case WIRE_GET_WINDOW_LAYERED_INFO: return window_layered_info(frame, false);
    case WIRE_SET_WINDOW_LAYERED_INFO: return window_layered_info(frame, true);
    case WIRE_GET_MSG_QUEUE_HANDLE: return get_queue_handle(frame);
    case WIRE_SET_QUEUE_MASK: return queue_status(frame, true);
    case WIRE_GET_QUEUE_STATUS: return queue_status(frame, false);
    case WIRE_GET_MESSAGE: return get_message(frame);
    case WIRE_ACCEPT_HARDWARE_MESSAGE:
        return wire_status(windowing_accept_input(frame->connection->runtime, frame->connection->process,
            frame->connection->thread_id, frame->input.accept_hardware_message.id));
    case WIRE_POST_QUIT_MESSAGE: {
        WindowingServerThreadRequest request = {.thread_id = frame->connection->thread_id,
                                                 .exit_code = (uint32_t)frame->input.post_quit_message.exit_code};
        return wire_call(frame, false, WINDOWING_POST_QUIT, &request, sizeof(request), NULL, 0, NULL);
    }
    case WIRE_OPEN_CLIPBOARD:
    case WIRE_CLOSE_CLIPBOARD:
    case WIRE_EMPTY_CLIPBOARD:
    case WIRE_GET_CLIPBOARD_DATA:
    case WIRE_GET_CLIPBOARD_INFO:
        return clipboard_request(frame);
    default:
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    }
}
