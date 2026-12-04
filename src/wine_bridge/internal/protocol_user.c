#include <stdlib.h>

#include "protocol_internal.h"
#include "windowing.h"

enum {
    WIRE_MESSAGE_POSTED = 6,
    WIRE_MESSAGE_HARDWARE = 7,
    WIRE_MESSAGE_REMOVE = 1,
    WIRE_MESSAGE_QUEUE_SHIFT = 16,
    WIRE_SWP_SHOW_WINDOW = 0x0040,
    WIRE_SWP_HIDE_WINDOW = 0x0080,
    WIRE_VISIBLE_STYLE = 0x10000000
};

#define WIRE_STATUS_BUFFER_OVERFLOW UINT32_C(0x80000005)
#define WIRE_STATUS_OBJECT_NAME_NOT_FOUND UINT32_C(0xc0000034)

static RuntimeStatus optional_window(WireFrame *frame, uint32_t cookie, WindowingHandle *out_window)
{
    *out_window = 0;
    if (!cookie)
        return RUNTIME_STATUS_OK;
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_WINDOW, &handle);
    if (status == RUNTIME_STATUS_OK)
        *out_window = handle.native;
    return status;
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
    if (frame->data.size % sizeof(uint16_t))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    if (input->owner)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    WindowingCreateWindow request = {.thread_id = frame->connection->thread_id,
                                     .visible = (input->style & WIRE_VISIBLE_STYLE) != 0};
    RuntimeStatus status = optional_window(frame, input->parent, &request.parent);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WindowingHandle native;
    WineBridgeNtStatus answer = wire_call(frame, false, WINDOWING_CREATE_WINDOW, &request, sizeof(request),
                                          &native, sizeof(native), NULL);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    WireHandle handle = {.native = native, .kind = WIRE_HANDLE_WINDOW};
    status = wire_publish(frame, handle, true, &frame->output.create_window.handle);
    if (status != RUNTIME_STATUS_OK) {
        answer = wire_call(frame, false, WINDOWING_DESTROY_WINDOW, &native, sizeof(native), NULL, 0, NULL);
        return answer == WINE_BRIDGE_STATUS_SUCCESS ? wire_status(status) : answer;
    }
    frame->output.create_window.parent = input->parent;
    return answer;
}

static WineBridgeNtStatus destroy_window(WireFrame *frame)
{
    uint32_t cookie = frame->input.destroy_window.handle;
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, cookie, WIRE_HANDLE_WINDOW, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WineBridgeNtStatus answer = wire_call(frame, false, WINDOWING_DESTROY_WINDOW, &handle.native,
                                          sizeof(handle.native), NULL, 0, NULL);
    return answer == WINE_BRIDGE_STATUS_SUCCESS ? wire_status(wire_remove(frame, cookie, WIRE_HANDLE_WINDOW, &handle)) :
                                                answer;
}

static WineBridgeNtStatus get_window_tree(WireFrame *frame)
{
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, frame->input.get_window_tree.handle, WIRE_HANDLE_WINDOW, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WindowingWindowInfo info;
    WineBridgeNtStatus answer = wire_call(frame, false, WINDOWING_GET_WINDOW_TREE, &handle.native,
                                          sizeof(handle.native), &info, sizeof(info), NULL);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    WireGetWindowTreeReply *output = &frame->output.get_window_tree;
    status = wire_export_existing(frame, WIRE_HANDLE_WINDOW, info.window.parent, &output->parent);
    if (status == RUNTIME_STATUS_OK)
        status = wire_export_existing(frame, WIRE_HANDLE_WINDOW, info.next_sibling, &output->next_sibling);
    if (status == RUNTIME_STATUS_OK)
        status = wire_export_existing(frame, WIRE_HANDLE_WINDOW, info.first_child, &output->first_child);
    return wire_status(status);
}

static WineBridgeNtStatus position_window(WireFrame *frame)
{
    const WireSetWindowPosRequest *input = &frame->input.set_window_pos;
    if (frame->data.size % sizeof(WireRectangle))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, input->handle, WIRE_HANDLE_WINDOW, &handle);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WindowingWindowInfo current;
    WineBridgeNtStatus answer = wire_call(frame, false, WINDOWING_GET_WINDOW_TREE, &handle.native,
                                          sizeof(handle.native), &current, sizeof(current), NULL);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    WireRectangle bounds = input->window;
    WindowingServerPositionRequest request = {
        .window = handle.native, .bounds = {bounds.left, bounds.top, bounds.right, bounds.bottom},
        .visible = !(input->swp_flags & WIRE_SWP_HIDE_WINDOW) &&
                   ((input->swp_flags & WIRE_SWP_SHOW_WINDOW) || current.window.visible)
    };
    answer = wire_call(frame, false, WINDOWING_POSITION_WINDOW, &request, sizeof(request), NULL, 0, NULL);
    if (answer == WINE_BRIDGE_STATUS_SUCCESS)
        frame->output.set_window_pos.new_style = request.visible ? WIRE_VISIBLE_STYLE : 0;
    return answer;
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
    if (input->hw_id || input->internal)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    WindowingMessageFilter request = {
        .thread_id = frame->connection->thread_id, .categories = (input->flags >> WIRE_MESSAGE_QUEUE_SHIFT) &
                                                                 WINDOWING_QUEUE_ALL,
        .first_code = input->get_first, .last_code = input->get_last ? input->get_last : UINT32_MAX,
        .remove = (input->flags & WIRE_MESSAGE_REMOVE) != 0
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
    RuntimeStatus status = wire_export_existing(frame, WIRE_HANDLE_WINDOW, result.window, &output->win);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    output->msg = result.code;
    output->wparam = result.parameter;
    output->lparam = result.detail;
    output->type = result.category & WINDOWING_QUEUE_INPUT ? WIRE_MESSAGE_HARDWARE : WIRE_MESSAGE_POSTED;
    output->x = result.x;
    output->y = result.y;
    output->time = (uint32_t)result.time_ms;
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static WineBridgeNtStatus clipboard_owner(WireFrame *frame, uint32_t *out_owner)
{
    WindowingHandle owner;
    RuntimeStatus status = windowing_clipboard_owner(frame->connection->runtime, frame->connection->process, &owner);
    if (status == RUNTIME_STATUS_OK)
        status = wire_export_existing(frame, WIRE_HANDLE_WINDOW, owner, out_owner);
    return wire_status(status);
}

static WineBridgeNtStatus clipboard_request(WireFrame *frame)
{
    RuntimeContext *runtime = frame->connection->runtime;
    GuestProcess *process = frame->connection->process;
    uint32_t thread = frame->connection->thread_id;
    RuntimeStatus status;
    switch (frame->header->opcode) {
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

WineBridgeNtStatus wine_wire_user(WireFrame *frame)
{
    uint32_t opcode = frame->header->opcode;
    switch (opcode) {
    case WIRE_CREATE_WINSTATION: return named_scope(frame, true, true);
    case WIRE_OPEN_WINSTATION: return named_scope(frame, true, false);
    case WIRE_CREATE_DESKTOP: return named_scope(frame, false, true);
    case WIRE_OPEN_DESKTOP: return named_scope(frame, false, false);
    case WIRE_CREATE_WINDOW: return create_window(frame);
    case WIRE_SET_WINDOW_POS: return position_window(frame);
    case WIRE_SEND_MESSAGE: return post_message(frame);
    case WIRE_SET_CLIPBOARD_DATA: return clipboard_request(frame);
    default: break;
    }
    if (frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    switch (opcode) {
    case WIRE_GET_PROCESS_WINSTATION: return get_scope(frame, false);
    case WIRE_GET_THREAD_DESKTOP: return get_scope(frame, true);
    case WIRE_SET_PROCESS_WINSTATION: return set_scope(frame, frame->input.set_process_winstation.handle, false);
    case WIRE_SET_THREAD_DESKTOP: return set_scope(frame, frame->input.set_thread_desktop.handle, true);
    case WIRE_CLOSE_WINSTATION: return close_scope(frame, frame->input.close_winstation.handle, WIRE_HANDLE_STATION);
    case WIRE_CLOSE_DESKTOP: return close_scope(frame, frame->input.close_desktop.handle, WIRE_HANDLE_DESKTOP);
    case WIRE_DESTROY_WINDOW: return destroy_window(frame);
    case WIRE_GET_WINDOW_TREE: return get_window_tree(frame);
    case WIRE_GET_MSG_QUEUE_HANDLE: return get_queue_handle(frame);
    case WIRE_SET_QUEUE_MASK: return queue_status(frame, true);
    case WIRE_GET_QUEUE_STATUS: return queue_status(frame, false);
    case WIRE_GET_MESSAGE: return get_message(frame);
    case WIRE_POST_QUIT_MESSAGE: {
        WindowingServerThreadRequest request = {.thread_id = frame->connection->thread_id,
                                                 .exit_code = (uint32_t)frame->input.post_quit_message.exit_code};
        return wire_call(frame, false, WINDOWING_POST_QUIT, &request, sizeof(request), NULL, 0, NULL);
    }
    case WIRE_OPEN_CLIPBOARD:
    case WIRE_CLOSE_CLIPBOARD:
    case WIRE_EMPTY_CLIPBOARD:
    case WIRE_GET_CLIPBOARD_DATA:
        return clipboard_request(frame);
    default:
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    }
}
