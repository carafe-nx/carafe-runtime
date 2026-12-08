#include <stdlib.h>
#include <string.h>

#include "protocol_user_internal.h"

enum {
    WIRE_USER_OBJECT_SET_FLAGS = 1
};

#define WIRE_STATUS_BUFFER_OVERFLOW UINT32_C(0x80000005)
#define WIRE_STATUS_OBJECT_NAME_NOT_FOUND UINT32_C(0xc0000034)
#define WIRE_STATUS_INVALID_OBJECT_NAME UINT32_C(0xc0000033)
#define WIRE_STATUS_CLIPBOARD_NOT_OPEN UINT32_C(0xc001058a)
#define WIRE_STATUS_INVALID_OWNER UINT32_C(0xc000005a)

WineBridgeNtStatus wire_user_named_scope(WireFrame *frame, bool station, bool create)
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

WineBridgeNtStatus wire_user_get_scope(WireFrame *frame, bool desktop)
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

WineBridgeNtStatus wire_user_set_scope(WireFrame *frame, uint32_t cookie, bool desktop)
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

WineBridgeNtStatus wire_user_close_scope(WireFrame *frame, uint32_t cookie, WireHandleKind kind)
{
    WireHandle handle;
    return wire_status(wire_remove(frame, cookie, kind, &handle));
}

WineBridgeNtStatus wire_user_object_info(WireFrame *frame)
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

WineBridgeNtStatus wire_user_atom_name(WireFrame *frame, bool find, bool user)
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

WineBridgeNtStatus wire_user_atom_handle(WireFrame *frame, bool remove, bool user)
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

static WineBridgeNtStatus clipboard_owner(WireFrame *frame, uint32_t *out_owner)
{
    WindowingHandle owner;
    RuntimeStatus status = windowing_clipboard_owner(frame->connection->runtime, frame->connection->process, &owner);
    if (status == RUNTIME_STATUS_OK)
        status = wire_user_export_window(frame, owner, out_owner);
    return wire_status(status);
}

WineBridgeNtStatus wire_user_clipboard_request(WireFrame *frame)
{
    RuntimeContext *runtime = frame->connection->runtime;
    GuestProcess *process = frame->connection->process;
    uint32_t thread = frame->connection->thread_id;
    RuntimeStatus status;
    switch (frame->header->opcode) {
    case WIRE_GET_CLIPBOARD_FORMATS:
        status = windowing_clipboard_formats(runtime, process, frame->argument.value, frame->reply->data,
                                             frame->reply->capacity / sizeof(uint32_t), &frame->result.value);
        if (status == RUNTIME_STATUS_OK && !frame->argument.value)
            frame->reply->size = frame->result.value * sizeof(uint32_t);
        return wire_status(status);
    case WIRE_ENUM_CLIPBOARD_FORMATS:
        status = windowing_next_clipboard_format(runtime, process, thread, frame->argument.value, &frame->result.value);
        return status == RUNTIME_STATUS_PERMISSION_DENIED ? WIRE_STATUS_CLIPBOARD_NOT_OPEN : wire_status(status);
    case WIRE_RELEASE_CLIPBOARD:
        status = windowing_release_clipboard(runtime, process, frame->argument.value, &frame->results.first);
        if (status == RUNTIME_STATUS_PERMISSION_DENIED)
            return WIRE_STATUS_INVALID_OWNER;
        return status == RUNTIME_STATUS_NOT_FOUND ? WIRE_STATUS_INVALID_WINDOW_HANDLE : wire_status(status);
    case WIRE_SET_CLIPBOARD_VIEWER:
        status = windowing_clipboard_viewer(runtime, process, frame->arguments.first, frame->arguments.second,
                                            &frame->results.first, &frame->results.second);
        if (status == RUNTIME_STATUS_BUSY)
            return ASYNC_STATUS_PENDING;
        return status == RUNTIME_STATUS_NOT_FOUND ? WIRE_STATUS_INVALID_WINDOW_HANDLE : wire_status(status);
    case WIRE_ADD_CLIPBOARD_LISTENER:
    case WIRE_REMOVE_CLIPBOARD_LISTENER:
        status = windowing_clipboard_listener(runtime, process, frame->argument.value,
                                              frame->header->opcode == WIRE_ADD_CLIPBOARD_LISTENER);
        return status == RUNTIME_STATUS_NOT_FOUND ? WIRE_STATUS_INVALID_WINDOW_HANDLE : wire_status(status);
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
        status = wire_user_optional_window(frame, frame->input.open_clipboard.window, &window);
        if (status == RUNTIME_STATUS_OK)
            status = windowing_open_clipboard(runtime, process, thread, window);
        return status == RUNTIME_STATUS_OK ? clipboard_owner(frame, &frame->output.open_clipboard.owner) :
                                            wire_status(status);
    }
    case WIRE_CLOSE_CLIPBOARD:
        return wire_status(windowing_finish_clipboard(runtime, process, thread, &frame->output.close_clipboard.viewer,
                                                       &frame->output.close_clipboard.owner));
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
