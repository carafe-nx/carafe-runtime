#include <stdlib.h>
#include <string.h>

#include "protocol_user_internal.h"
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
    WIRE_CARET_POSITION = 0x01,
    WIRE_CARET_HIDE = 0x02,
    WIRE_CARET_STATE = 0x04,
    WIRE_CAPTURE_MENU = 0x01,
    WIRE_CAPTURE_MOVE_SIZE = 0x02
};

#define WIRE_STATUS_BUFFER_OVERFLOW UINT32_C(0x80000005)

WineBridgeNtStatus wire_user_get_queue_handle(WireFrame *frame)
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

WineBridgeNtStatus wire_user_queue_status(WireFrame *frame, bool set)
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

WineBridgeNtStatus wire_user_post_message(WireFrame *frame)
{
    const WireSendMessageRequest *input = &frame->input.send_message;
    if (input->type != WIRE_MESSAGE_POSTED || frame->data.size)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    WindowingServerMessageRequest request = {
        .thread_id = input->id, .posted = true,
        .message = {.code = input->msg, .parameter = input->wparam, .detail = input->lparam}
    };
    RuntimeStatus status = wire_user_optional_window(frame, input->win, &request.message.window);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    uint64_t unused;
    return wire_call(frame, false, WINDOWING_SEND_MESSAGE, &request, sizeof(request), &unused, sizeof(unused), NULL);
}

WineBridgeNtStatus wire_user_get_message(WireFrame *frame)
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
        RuntimeStatus status = wire_user_optional_window(frame, input->get_win, &request.window);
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
    RuntimeStatus status = wire_user_export_window(frame, result.window, &output->win);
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

WineBridgeNtStatus wire_user_update_rawinput_devices(WireFrame *frame)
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

WineBridgeNtStatus wire_user_get_rawinput_buffer(WireFrame *frame)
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

WineBridgeNtStatus wire_user_send_hardware_message(WireFrame *frame)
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

WineBridgeNtStatus wire_user_change_cursor(WireFrame *frame)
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

WineBridgeNtStatus wire_user_caret_request(WireFrame *frame, bool set_window)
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

WineBridgeNtStatus wire_user_set_foreground_window(WireFrame *frame)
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

WineBridgeNtStatus wire_user_set_capture_window(WireFrame *frame)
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

WineBridgeNtStatus wire_user_window_layered_info(WireFrame *frame, bool set)
{
    const WireSetWindowLayeredInfoRequest *request = &frame->input.set_window_layered_info;
    WindowingHandle window;
    RuntimeStatus status = wire_user_optional_window(frame, set ? request->window : frame->input.get_window_layered_info.window,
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
