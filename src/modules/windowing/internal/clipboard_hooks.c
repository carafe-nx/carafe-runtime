#include "message_queue_internal.h"

enum { WINDOWING_CLIPBOARD_LIMIT = 16 * 1024 * 1024 };

struct WindowingClipboardFormat {
    WindowingClipboardFormat *next;
    uint32_t format;
    size_t size;
    unsigned char data[];
};

void windowing_clipboard_clear(WindowingStation *station)
{
    while (station->formats) {
        WindowingClipboardFormat *format = station->formats;
        station->formats = format->next;
        free(format);
    }
    station->clipboard_bytes = 0;
}

static RuntimeStatus notify_clipboard_listeners(WindowingStation *station)
{
    enum { WM_CLIPBOARDUPDATE = 0x031d };
    RuntimeStatus result = RUNTIME_STATUS_OK;
    for (WindowingWindow *window = station->clipboard_listeners; window; window = window->next_clipboard_listener) {
        WindowingMessage message = {.window = window->object.handle, .category = WINDOWING_QUEUE_POSTED,
                                    .code = WM_CLIPBOARDUPDATE};
        RuntimeStatus status = windowing_queue_enqueue_locked(window->thread, &window->thread->posted, &message, 1, NULL);
        if (result == RUNTIME_STATUS_OK)
            result = status;
    }
    return result;
}

static WindowingWindow **listener_link(WindowingStation *station, WindowingWindow *window)
{
    WindowingWindow **link = &station->clipboard_listeners;
    while (*link && *link != window)
        link = &(*link)->next_clipboard_listener;
    return link;
}

static bool release_owner(WindowingStation *station)
{
    bool changed = false;
    station->clipboard_owner = NULL;
    WindowingClipboardFormat **link = &station->formats;
    while (*link) {
        WindowingClipboardFormat *entry = *link;
        if (entry->size) {
            link = &entry->next;
        } else {
            *link = entry->next;
            station->clipboard_bytes -= sizeof(*entry);
            free(entry);
            changed = true;
        }
    }
    if (changed)
        ++station->clipboard_sequence;
    return changed;
}

static bool close_clipboard(WindowingStation *station)
{
    station->clipboard_opener = NULL;
    station->clipboard_window = NULL;
    return station->clipboard_open_sequence != station->clipboard_sequence;
}

void windowing_clipboard_drop_window(WindowingWindow *window)
{
    WindowingStation *station = window->thread->desktop->station;
    WindowingWindow **link = listener_link(station, window);
    if (*link)
        *link = window->next_clipboard_listener;
    if (station->clipboard_viewer == window)
        station->clipboard_viewer = NULL;
    bool changed = station->clipboard_owner == window && release_owner(station);
    if (station->clipboard_window == window)
        changed |= close_clipboard(station);
    if (changed)
        (void)notify_clipboard_listeners(station);
}

void windowing_clipboard_drop_thread(WindowingThread *thread)
{
    WindowingStation *station = thread->desktop->station;
    if (station->clipboard_opener == thread && close_clipboard(station))
        (void)notify_clipboard_listeners(station);
}

RuntimeStatus windowing_open_clipboard(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                      WindowingHandle handle)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingWindow *window = handle ? windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_WINDOW) : NULL;
    WindowingStation *station = guest->station;
    WindowingThread *thread;
    if (handle && !window) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if ((status = windowing_thread_get(guest, thread_id, &thread)) == RUNTIME_STATUS_OK) {
        if (window && window->thread->desktop != thread->desktop) {
            status = RUNTIME_STATUS_NOT_FOUND;
        } else if (station->clipboard_opener &&
                  (station->clipboard_opener != thread || station->clipboard_window != window)) {
            status = RUNTIME_STATUS_BUSY;
        } else {
            if (!station->clipboard_opener)
                station->clipboard_open_sequence = station->clipboard_sequence;
            station->clipboard_opener = thread;
            station->clipboard_window = window;
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

static RuntimeStatus lock_clipboard(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                    WindowingStation **out_station)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingStation *station = guest->station;
    if (!station->clipboard_opener || station->clipboard_opener->guest != guest ||
        station->clipboard_opener->thread_id != thread_id) {
        windowing_unlock_state(guest->state);
        return RUNTIME_STATUS_PERMISSION_DENIED;
    }
    *out_station = station;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_empty_clipboard(RuntimeContext *context, GuestProcess *process, uint32_t thread_id)
{
    WindowingStation *station;
    RuntimeStatus status = lock_clipboard(context, process, thread_id, &station);
    if (status == RUNTIME_STATUS_OK) {
        windowing_clipboard_clear(station);
        station->clipboard_owner = station->clipboard_window;
        ++station->clipboard_sequence;
        windowing_unlock_state(station->object.state);
    }
    return status;
}

RuntimeStatus windowing_close_clipboard(RuntimeContext *context, GuestProcess *process, uint32_t thread_id)
{
    uint32_t viewer, owner;
    return windowing_finish_clipboard(context, process, thread_id, &viewer, &owner);
}

RuntimeStatus windowing_finish_clipboard(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                         uint32_t *viewer, uint32_t *owner)
{
    if (!viewer || !owner)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingStation *station;
    RuntimeStatus status = lock_clipboard(context, process, thread_id, &station);
    if (status == RUNTIME_STATUS_OK) {
        bool changed = close_clipboard(station);
        *viewer = changed && station->clipboard_viewer ? station->clipboard_viewer->user_handle : 0;
        *owner = station->clipboard_owner ? station->clipboard_owner->user_handle : 0;
        if (changed)
            status = notify_clipboard_listeners(station);
        windowing_unlock_state(station->object.state);
    }
    return status;
}

static WindowingClipboardFormat **format_link(WindowingStation *station, uint32_t format)
{
    WindowingClipboardFormat **link = &station->formats;
    while (*link && (*link)->format != format) {
        link = &(*link)->next;
    }
    return link;
}

static RuntimeStatus store_clipboard_data(WindowingStation *station, uint32_t format, const void *data, size_t size)
{
    if (!station->clipboard_owner || station->clipboard_owner != station->clipboard_window) {
        return RUNTIME_STATUS_PERMISSION_DENIED;
    }
    WindowingClipboardFormat **link = format_link(station, format);
    WindowingClipboardFormat *previous = *link;
    size_t existing_size = previous ? previous->size + sizeof(*previous) : 0;
    size_t retained = station->clipboard_bytes - existing_size;
    if (size > WINDOWING_CLIPBOARD_LIMIT - sizeof(*previous) ||
        size + sizeof(*previous) > WINDOWING_CLIPBOARD_LIMIT - retained) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    WindowingClipboardFormat *entry = malloc(sizeof(*entry) + size);
    if (!entry) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    entry->next = previous ? previous->next : NULL;
    entry->format = format;
    entry->size = size;
    if (size) {
        memcpy(entry->data, data, size);
    }
    free(previous);
    *link = entry;
    station->clipboard_bytes = retained + sizeof(*entry) + size;
    ++station->clipboard_sequence;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_set_clipboard(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                     uint32_t format, const void *data, size_t size)
{
    if (!format || (!data && size)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingStation *station;
    RuntimeStatus status = lock_clipboard(context, process, thread_id, &station);
    if (status == RUNTIME_STATUS_OK) {
        status = store_clipboard_data(station, format, data, size);
        windowing_unlock_state(station->object.state);
    }
    return status;
}

RuntimeStatus windowing_get_clipboard(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                     uint32_t format, void *data, size_t capacity, size_t *out_size)
{
    if (!format || (!data && capacity) || !out_size) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingStation *station;
    RuntimeStatus status = lock_clipboard(context, process, thread_id, &station);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    const WindowingClipboardFormat *entry = *format_link(station, format);
    if (!entry) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        *out_size = entry->size;
        if (entry->size > capacity) {
            status = RUNTIME_STATUS_LIMIT_REACHED;
        } else if (entry->size) {
            memcpy(data, entry->data, entry->size);
        }
    }
    windowing_unlock_state(station->object.state);
    return status;
}

RuntimeStatus windowing_clipboard_owner(RuntimeContext *context, GuestProcess *process, WindowingHandle *out_window)
{
    if (!out_window) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        WindowingWindow *owner = guest->station->clipboard_owner;
        *out_window = owner ? owner->object.handle : SERVER_HANDLE_INVALID;
        windowing_unlock_state(guest->state);
    }
    return status;
}

RuntimeStatus windowing_clipboard_formats(RuntimeContext *context, GuestProcess *process, uint32_t format,
                                         void *records, size_t capacity, uint32_t *count)
{
    if (!count || (capacity && !records))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    *count = 0;
    for (WindowingClipboardFormat *entry = guest->station->formats; entry; entry = entry->next) {
        if (!format || entry->format == format)
            ++*count;
    }
    if (!format && *count > capacity) {
        status = RUNTIME_STATUS_LIMIT_REACHED;
    } else if (!format) {
        uint8_t *destination = records;
        for (WindowingClipboardFormat *entry = guest->station->formats; entry; entry = entry->next) {
            memcpy(destination, &entry->format, sizeof(entry->format));
            destination += sizeof(entry->format);
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_next_clipboard_format(RuntimeContext *context, GuestProcess *process, uint32_t thread,
                                              uint32_t previous, uint32_t *next)
{
    if (!next)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingStation *station;
    RuntimeStatus status = lock_clipboard(context, process, thread, &station);
    if (status == RUNTIME_STATUS_OK) {
        WindowingClipboardFormat *entry = station->formats;
        if (previous) {
            entry = *format_link(station, previous);
            if (entry)
                entry = entry->next;
        }
        *next = entry ? entry->format : 0;
        windowing_unlock_state(station->object.state);
    }
    return status;
}

RuntimeStatus windowing_release_clipboard(RuntimeContext *context, GuestProcess *process, uint32_t owner,
                                          uint32_t *viewer)
{
    if (!viewer)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingStation *station = guest->station;
    WindowingWindow *window = lookup_user_window(guest, owner);
    *viewer = 0;
    if (!window)
        status = RUNTIME_STATUS_NOT_FOUND;
    else if (station->clipboard_owner != window)
        status = RUNTIME_STATUS_PERMISSION_DENIED;
    else if (release_owner(station)) {
        *viewer = station->clipboard_viewer ? station->clipboard_viewer->user_handle : 0;
        status = notify_clipboard_listeners(station);
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_clipboard_viewer(RuntimeContext *context, GuestProcess *process, uint32_t viewer,
                                         uint32_t previous, uint32_t *old_viewer, uint32_t *owner)
{
    if (!old_viewer || !owner)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingStation *station = guest->station;
    WindowingWindow *window = viewer ? lookup_user_window(guest, viewer) : NULL;
    WindowingWindow *old = previous ? lookup_user_window(guest, previous) : NULL;
    if ((viewer && (!window || window->thread->desktop->station != station)) ||
        (previous && (!old || old->thread->desktop->station != station))) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        *old_viewer = station->clipboard_viewer ? station->clipboard_viewer->user_handle : 0;
        *owner = station->clipboard_owner ? station->clipboard_owner->user_handle : 0;
        if (old && old != station->clipboard_viewer)
            status = RUNTIME_STATUS_BUSY;
        else
            station->clipboard_viewer = window;
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_clipboard_listener(RuntimeContext *context, GuestProcess *process, uint32_t handle, bool add)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingWindow *window = lookup_user_window(guest, handle);
    WindowingStation *station = guest->station;
    if (!window || window->thread->desktop->station != station) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        WindowingWindow **link = listener_link(station, window);
        if (add == (*link != NULL)) {
            status = RUNTIME_STATUS_INVALID_ARGUMENT;
        } else if (add) {
            window->next_clipboard_listener = NULL;
            *link = window;
        } else {
            *link = window->next_clipboard_listener;
            window->next_clipboard_listener = NULL;
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_clipboard_info(RuntimeContext *context, GuestProcess *process, WindowingClipboardInfo *out)
{
    if (!out)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        const WindowingStation *station = guest->station;
        *out = (WindowingClipboardInfo){
            .window = station->clipboard_window ? station->clipboard_window->user_handle : 0,
            .owner = station->clipboard_owner ? station->clipboard_owner->user_handle : 0,
            .viewer = station->clipboard_viewer ? station->clipboard_viewer->user_handle : 0,
            .sequence = station->clipboard_sequence
        };
        windowing_unlock_state(guest->state);
    }
    return status;
}
