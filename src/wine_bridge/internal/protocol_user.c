#include "protocol_user_internal.h"

_Static_assert(sizeof(WindowingMonitor) == 44, "monitor_info wire size");

static WineBridgeNtStatus hook_status(RuntimeStatus status)
{
    if (status == RUNTIME_STATUS_NOT_FOUND)
        return WINE_BRIDGE_STATUS_INVALID_HANDLE;
    if (status == RUNTIME_STATUS_NOT_SUPPORTED)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    return wire_status(status);
}

static WineBridgeNtStatus set_hook(WireFrame *frame)
{
    WineBridgeConnection *connection = frame->connection;
    const WireSetHookRequest *request = &frame->input.set_hook;
    if (request->pid && request->pid != processes_guest_process_id(connection->process))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    const WindowingHook hook = {.thread_id = connection->thread_id, .target_thread_id = request->tid,
                                .type = request->id, .callback = request->callback, .unicode = request->unicode != 0};
    return hook_status(windowing_install_hook(connection->runtime, connection->process, &hook,
        frame->data.data, frame->data.size, &frame->output.set_hook.handle));
}

static WineBridgeNtStatus query_hook(WireFrame *frame, bool begin)
{
    WineBridgeConnection *connection = frame->connection;
    WindowingHookQuery query = {.thread_id = connection->thread_id, .begin = begin};
    if (begin) {
        query.type = frame->input.start_hook_chain.id;
    } else {
        query.handle = frame->input.get_hook_info.handle;
        query.next = frame->input.get_hook_info.get_next != 0;
    }
    WindowingHookResult result;
    RuntimeStatus status = windowing_query_hook(connection->runtime, connection->process, &query, &result,
                                                frame->reply->data, frame->reply->capacity);
    if (status != RUNTIME_STATUS_OK)
        return hook_status(status);
    frame->reply->size = result.module_size;
    if (begin) {
        frame->output.start_hook_chain.handle = result.handle;
        frame->output.start_hook_chain.callback = result.hook.callback;
        frame->output.start_hook_chain.unicode = result.hook.unicode;
    } else {
        frame->output.get_hook_info.handle = result.handle;
        frame->output.get_hook_info.id = result.hook.type;
        frame->output.get_hook_info.callback = result.hook.callback;
        frame->output.get_hook_info.unicode = result.hook.unicode;
    }
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static WineBridgeNtStatus window_timer(WireFrame *frame, bool set)
{
    const WireSetWinTimerRequest *create = &frame->input.set_win_timer;
    const WireKillWinTimerRequest *cancel = &frame->input.kill_win_timer;
    uint32_t message = set ? create->msg : cancel->msg;
    if (message != WINDOWING_WM_TIMER && message != WINDOWING_WM_SYSTIMER)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    if (frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;

    WindowingTimer timer = {.identifier = set ? create->id : cancel->id, .message = message};
    RuntimeStatus status = wire_user_optional_window(frame, set ? create->win : cancel->win, &timer.window);
    if (status == RUNTIME_STATUS_OK)
        status = wire_user_advance_timers(frame->connection->runtime);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    if (!timer.window)
        timer.thread_id = frame->connection->thread_id;
    if (set) {
        timer.period_ms = create->rate;
        timer.callback = create->lparam;
        return wire_call(frame, false, WINDOWING_SET_TIMER, &timer, sizeof(timer), &frame->output.set_win_timer.id,
                         sizeof(frame->output.set_win_timer.id), NULL);
    }

    WineBridgeNtStatus answer = wire_call(frame, false, WINDOWING_KILL_TIMER, &timer, sizeof(timer), NULL, 0, NULL);
    return answer == WINE_BRIDGE_STATUS_INVALID_HANDLE ? WINE_BRIDGE_STATUS_INVALID_PARAMETER : answer;
}

WineBridgeNtStatus wine_wire_user(WireFrame *frame)
{
    uint32_t opcode = frame->header->opcode;
    switch (opcode) {
    case WIRE_SET_HOOK: return set_hook(frame);
    case WIRE_ADD_ATOM: return wire_user_atom_name(frame, false, false);
    case WIRE_FIND_ATOM: return wire_user_atom_name(frame, true, false);
    case WIRE_ADD_USER_ATOM: return wire_user_atom_name(frame, false, true);
    case WIRE_CREATE_WINSTATION: return wire_user_named_scope(frame, true, true);
    case WIRE_SET_WINSTATION_MONITORS:
        return wire_status(windowing_set_station_monitors(frame->connection->runtime, frame->connection->process,
            frame->data.data, frame->data.size, frame->input.set_winstation_monitors.increment != 0,
            &frame->output.set_winstation_monitors.serial));
    case WIRE_OPEN_WINSTATION: return wire_user_named_scope(frame, true, false);
    case WIRE_CREATE_DESKTOP: return wire_user_named_scope(frame, false, true);
    case WIRE_OPEN_DESKTOP: return wire_user_named_scope(frame, false, false);
    case WIRE_CREATE_WINDOW: return wire_user_create_window(frame);
    case WIRE_CREATE_CLASS: return wire_user_class_registration(frame, true);
    case WIRE_DESTROY_CLASS: return wire_user_class_registration(frame, false);
    case WIRE_SET_WINDOW_POS: return wire_user_position_window(frame);
    case WIRE_REDRAW_WINDOW: return wire_user_redraw_window(frame);
    case WIRE_SET_WINDOW_TEXT: return wire_user_set_window_text(frame);
    case WIRE_SET_WINDOW_REGION: return wire_user_set_window_region(frame);
    case WIRE_SET_WINDOW_PROPERTY: return wire_user_window_property(frame, WINDOWING_SET_PROPERTY);
    case WIRE_GET_WINDOW_PROPERTY: return wire_user_window_property(frame, WINDOWING_GET_PROPERTY);
    case WIRE_REMOVE_WINDOW_PROPERTY: return wire_user_window_property(frame, WINDOWING_REMOVE_PROPERTY);
    case WIRE_SEND_MESSAGE: return wire_user_send_message(frame);
    case WIRE_REPLY_MESSAGE: return wire_user_reply_message(frame);
    case WIRE_SEND_HARDWARE_MESSAGE: return wire_user_send_hardware_message(frame);
    case WIRE_GET_RAWINPUT_BUFFER: return wire_user_get_rawinput_buffer(frame);
    case WIRE_UPDATE_RAWINPUT_DEVICES: return wire_user_update_rawinput_devices(frame);
    case WIRE_SET_KEY_STATE:
        return wire_status(windowing_set_key_state(frame->connection->runtime, frame->connection->process,
            frame->connection->thread_id, frame->input.set_key_state.async != 0, frame->data.data, frame->data.size));
    case WIRE_GET_CLASS_WINDOWS: return wire_user_window_search(frame, true);
    case WIRE_SET_CLIPBOARD_DATA: return wire_user_clipboard_request(frame);
    default: break;
    }
    if (frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    switch (opcode) {
    case WIRE_SET_WINDOW_OWNER:
        return wire_status(windowing_set_owner(frame->connection->runtime, frame->connection->process,
            frame->arguments.first, frame->arguments.second, &frame->results.second, &frame->results.first));
    case WIRE_UPDATE_WINDOW_ZORDER: {
        WindowingHandle native;
        return wire_status(windowing_user_lookup(frame->connection->runtime, frame->connection->process,
                                                 frame->zorder.window, &native));
    }
    case WIRE_GET_WINDOW_PROPERTIES: {
        size_t capacity = frame->reply->capacity / sizeof(WindowingPropertyData);
        uint32_t count = 0;
        RuntimeStatus status = windowing_list_properties(frame->connection->runtime, frame->connection->process,
            frame->argument.value, frame->reply->data, capacity, &count);
        if (status == RUNTIME_STATUS_OK) {
            frame->result.value = count;
            frame->reply->size = (count < capacity ? count : capacity) * sizeof(WindowingPropertyData);
        }
        return wire_status(status);
    }
    case WIRE_ENUM_WINSTATION:
        return WINE_BRIDGE_STATUS_SUCCESS;
    case WIRE_OPEN_INPUT_DESKTOP:
    case WIRE_SET_INPUT_DESKTOP: {
        bool set = opcode == WIRE_SET_INPUT_DESKTOP;
        WireHandle desktop = {.kind = WIRE_HANDLE_DESKTOP};
        RuntimeStatus status = set ? wire_lookup(frame, frame->argument.value, WIRE_HANDLE_DESKTOP, &desktop) :
                                     RUNTIME_STATUS_OK;
        if (status == RUNTIME_STATUS_OK)
            status = windowing_input_desktop(frame->connection->runtime, frame->connection->process,
                                             desktop.native, &desktop.native);
        if (!set && status == RUNTIME_STATUS_OK) {
            desktop.access = frame->open_input_desktop.access;
            status = wire_publish(frame, desktop, false, &frame->result.value);
        }
        return wire_status(status);
    }
    case WIRE_DELETE_ATOM: return wire_user_atom_handle(frame, true, false);
    case WIRE_GET_ATOM_INFORMATION: return wire_user_atom_handle(frame, false, false);
    case WIRE_GET_USER_ATOM_NAME: return wire_user_atom_handle(frame, false, true);
    case WIRE_GET_PROCESS_WINSTATION: return wire_user_get_scope(frame, false);
    case WIRE_GET_THREAD_DESKTOP: return wire_user_get_scope(frame, true);
    case WIRE_SET_PROCESS_WINSTATION: return wire_user_set_scope(frame, frame->input.set_process_winstation.handle, false);
    case WIRE_SET_THREAD_DESKTOP: return wire_user_set_scope(frame, frame->input.set_thread_desktop.handle, true);
    case WIRE_CLOSE_WINSTATION: return wire_user_close_scope(frame, frame->input.close_winstation.handle, WIRE_HANDLE_STATION);
    case WIRE_CLOSE_DESKTOP: return wire_user_close_scope(frame, frame->input.close_desktop.handle, WIRE_HANDLE_DESKTOP);
    case WIRE_DESTROY_WINDOW: return wire_user_destroy_window(frame);
    case WIRE_GET_DESKTOP_WINDOW:
        return wire_status(windowing_get_desktop_windows(frame->connection->runtime, frame->connection->process,
            frame->connection->thread_id, &frame->output.get_desktop_window.top_window,
            &frame->output.get_desktop_window.message_window));
    case WIRE_GET_WINDOW_INFO: return wire_user_window_value(frame, false);
    case WIRE_SET_WINDOW_INFO: return wire_user_window_value(frame, true);
    case WIRE_SET_WINDOW_FNID:
        return wire_status(windowing_set_window_function(frame->connection->runtime, frame->connection->process,
            frame->input.set_window_fnid.handle, frame->input.set_window_fnid.atom));
    case WIRE_INIT_WINDOW_INFO: return wire_user_initialize_window(frame);
    case WIRE_GET_CLASS_INFO: return wire_user_class_value(frame, false);
    case WIRE_SET_CLASS_INFO: return wire_user_class_value(frame, true);
    case WIRE_SET_USER_OBJECT_INFO: return wire_user_object_info(frame);
    case WIRE_ATTACH_THREAD_INPUT:
        return wire_status(windowing_attach_thread_input(frame->connection->runtime, frame->connection->process,
            frame->input.attach_thread_input.tid_from, frame->input.attach_thread_input.tid_to,
            frame->input.attach_thread_input.attach != 0));
    case WIRE_GET_THREAD_INPUT: return wire_user_shared_thread_object(frame, true);
    case WIRE_GET_KEY_STATE:
        return wire_status(windowing_get_key_state(frame->connection->runtime, frame->connection->process,
            frame->connection->thread_id, (uint8_t)frame->input.get_key_state.key, frame->input.get_key_state.async != 0,
            &frame->output.get_key_state.state));
    case WIRE_REGISTER_HOTKEY:
    case WIRE_UNREGISTER_HOTKEY:
        return WINE_BRIDGE_STATUS_NOT_SUPPORTED;
    case WIRE_GET_MSG_QUEUE: return wire_user_shared_thread_object(frame, false);
    case WIRE_GET_UPDATE_REGION: return wire_user_update_region(frame);
    case WIRE_GET_VISIBLE_REGION: return wire_user_get_visible_region(frame);
    case WIRE_GET_WINDOW_TEXT: return wire_user_get_window_text(frame);
    case WIRE_GET_WINDOW_REGION: return wire_user_get_window_region(frame);
    case WIRE_ALLOC_USER_HANDLE:
        return wire_status(windowing_allocate_user_handle(frame->connection->runtime, frame->connection->process,
            frame->connection->thread_id, frame->input.alloc_user_handle.type, &frame->output.alloc_user_handle.handle));
    case WIRE_FREE_USER_HANDLE:
        return wire_status(windowing_free_user_handle(frame->connection->runtime, frame->connection->process,
            frame->input.free_user_handle.handle, frame->input.free_user_handle.type));
    case WIRE_GET_WINDOWS_AT_POINT: return wire_user_get_windows_at_point(frame);
    case WIRE_GET_WINDOW_TREE: return wire_user_get_window_tree(frame);
    case WIRE_GET_WINDOW_LIST: return wire_user_get_window_list(frame);
    case WIRE_SET_PARENT: {
        const WireSetParentRequest *input = &frame->input.set_parent;
        WireSetParentReply *output = &frame->output.set_parent;
        RuntimeStatus status = windowing_set_user_parent(frame->connection->runtime, frame->connection->process,
                                                         input->handle, input->parent,
                                                         &output->old_parent, &output->full_parent);
        return status == RUNTIME_STATUS_NOT_FOUND ? WIRE_STATUS_INVALID_WINDOW_HANDLE : wire_status(status);
    }
    case WIRE_GET_WINDOW_PARENTS: return wire_user_window_search(frame, false);
    case WIRE_GET_WINDOWS_OFFSET: return wire_user_get_windows_offset(frame);
    case WIRE_GET_WINDOW_RECTANGLES: return wire_user_get_window_rectangles(frame);
    case WIRE_SET_CURSOR: return wire_user_change_cursor(frame);
    case WIRE_SET_CARET_WINDOW: return wire_user_caret_request(frame, true);
    case WIRE_SET_CARET_INFO: return wire_user_caret_request(frame, false);
    case WIRE_REMOVE_HOOK:
        return hook_status(windowing_remove_hook(frame->connection->runtime, frame->connection->process,
            frame->connection->thread_id, frame->input.remove_hook.handle,
            frame->input.remove_hook.id, frame->input.remove_hook.callback));
    case WIRE_START_HOOK_CHAIN: return query_hook(frame, true);
    case WIRE_GET_HOOK_INFO: return query_hook(frame, false);
    case WIRE_FINISH_HOOK_CHAIN:
        return hook_status(windowing_finish_hook_chain(frame->connection->runtime, frame->connection->process,
            frame->connection->thread_id, frame->input.finish_hook_chain.id));
    case WIRE_SET_FOREGROUND_WINDOW: return wire_user_set_foreground_window(frame);
    case WIRE_SET_FOCUS_WINDOW:
    case WIRE_SET_ACTIVE_WINDOW:
        return wire_status(windowing_set_input_window(frame->connection->runtime, frame->connection->process,
            frame->connection->thread_id, frame->input.set_input_window.window, opcode == WIRE_SET_ACTIVE_WINDOW,
            &frame->output.set_input_window.previous));
    case WIRE_SET_CAPTURE_WINDOW: return wire_user_set_capture_window(frame);
    case WIRE_GET_WINDOW_LAYERED_INFO: return wire_user_window_layered_info(frame, false);
    case WIRE_SET_WINDOW_LAYERED_INFO: return wire_user_window_layered_info(frame, true);
    case WIRE_GET_MSG_QUEUE_HANDLE: return wire_user_get_queue_handle(frame);
    case WIRE_SET_QUEUE_MASK: return wire_user_queue_status(frame, true);
    case WIRE_GET_QUEUE_STATUS: return wire_user_queue_status(frame, false);
    case WIRE_GET_MESSAGE: return wire_user_get_message(frame);
    case WIRE_GET_MESSAGE_REPLY: return wire_user_get_message_result(frame);
    case WIRE_SET_WIN_TIMER: return window_timer(frame, true);
    case WIRE_KILL_WIN_TIMER: return window_timer(frame, false);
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
    case WIRE_GET_CLIPBOARD_FORMATS:
    case WIRE_ENUM_CLIPBOARD_FORMATS:
    case WIRE_RELEASE_CLIPBOARD:
    case WIRE_SET_CLIPBOARD_VIEWER:
    case WIRE_ADD_CLIPBOARD_LISTENER:
    case WIRE_REMOVE_CLIPBOARD_LISTENER:
    case WIRE_GET_CLIPBOARD_INFO:
        return wire_user_clipboard_request(frame);
    default:
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    }
}
