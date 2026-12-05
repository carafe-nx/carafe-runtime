#include "windowing_internal.h"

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

static void close_clipboard(WindowingStation *station)
{
    station->clipboard_opener = NULL;
    station->clipboard_window = NULL;
}

void windowing_clipboard_drop_window(WindowingWindow *window)
{
    WindowingStation *station = window->thread->desktop->station;
    if (station->clipboard_owner == window) {
        station->clipboard_owner = NULL;
    }
    if (station->clipboard_window == window) {
        close_clipboard(station);
    }
}

void windowing_clipboard_drop_thread(WindowingThread *thread)
{
    WindowingStation *station = thread->desktop->station;
    if (station->clipboard_opener == thread) {
        close_clipboard(station);
    }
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
    WindowingStation *station;
    RuntimeStatus status = lock_clipboard(context, process, thread_id, &station);
    if (status == RUNTIME_STATUS_OK) {
        close_clipboard(station);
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
            .sequence = station->clipboard_sequence
        };
        windowing_unlock_state(guest->state);
    }
    return status;
}

static RuntimeStatus install_hook(WindowingGuest *guest, const WindowingHook *hook, WindowingHandle *out_handle)
{
    WindowingThread *installer;
    RuntimeStatus status = windowing_thread_get(guest, hook->thread_id, &installer);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingThread *target = NULL;
    if (hook->target_thread_id) {
        target = windowing_thread_find(guest, hook->target_thread_id);
        if (!target || target->desktop != installer->desktop) {
            return RUNTIME_STATUS_NOT_FOUND;
        }
    }
    WindowingHookEntry *entry = calloc(1, sizeof(*entry));
    if (!entry) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    status = windowing_allocate_handle(guest, &entry->object, WINDOWING_OBJECT_HOOK);
    if (status != RUNTIME_STATUS_OK) {
        free(entry);
        return status;
    }
    ++installer->hook_count;
    if (target && target != installer) {
        ++target->hook_count;
    }
    entry->hook = *hook;
    entry->installer = installer;
    entry->target = target;
    entry->next = guest->hooks;
    guest->hooks = entry;
    *out_handle = entry->object.handle;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_install_hook(RuntimeContext *context, GuestProcess *process, const WindowingHook *hook,
                                     WindowingHandle *out_handle)
{
    if (!hook || !hook->callback || !out_handle) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        status = install_hook(guest, hook, out_handle);
        windowing_unlock_state(guest->state);
    }
    return status;
}

static void drop_hook(WindowingHookEntry **link)
{
    WindowingHookEntry *entry = *link;
    *link = entry->next;
    --entry->installer->hook_count;
    if (entry->target && entry->target != entry->installer) {
        --entry->target->hook_count;
    }
    windowing_close_handle(&entry->object);
    free(entry);
}

void windowing_hooks_drop_thread(WindowingThread *thread)
{
    WindowingHookEntry **link = &thread->guest->hooks;
    while (*link) {
        if ((*link)->installer == thread || (*link)->target == thread) {
            drop_hook(link);
        } else {
            link = &(*link)->next;
        }
    }
}

RuntimeStatus windowing_remove_hook(RuntimeContext *context, GuestProcess *process, WindowingHandle handle)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingHookEntry **link = &guest->hooks;
    while (*link && (*link)->object.handle != handle) {
        link = &(*link)->next;
    }
    if (*link) {
        drop_hook(link);
    } else {
        status = RUNTIME_STATUS_NOT_FOUND;
    }
    windowing_unlock_state(guest->state);
    return status;
}

static WindowingHookEntry *find_hook(WindowingThread *thread, int32_t type, WindowingHandle after)
{
    WindowingHookEntry *entry = thread->guest->hooks;
    if (after) {
        while (entry && entry->object.handle != after) {
            entry = entry->next;
        }
        entry = entry ? entry->next : NULL;
    }
    for (; entry; entry = entry->next) {
        if (entry->hook.type == type && entry->installer->desktop == thread->desktop &&
            (!entry->target || entry->target == thread)) {
            break;
        }
    }
    return entry;
}

RuntimeStatus windowing_next_hook(RuntimeContext *context, GuestProcess *process, uint32_t thread_id, int32_t type,
                                  WindowingHandle after, WindowingHandle *out_handle, WindowingHook *out_hook)
{
    if (!out_handle || !out_hook) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingThread *thread;
    status = windowing_thread_get(guest, thread_id, &thread);
    if (status == RUNTIME_STATUS_OK) {
        WindowingHookEntry *entry = find_hook(thread, type, after);
        if (entry) {
            *out_handle = entry->object.handle;
            *out_hook = entry->hook;
        } else {
            status = RUNTIME_STATUS_NOT_FOUND;
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}
