#include "windowing_internal.h"
#include "processes.h"

enum { WINDOWING_NAME_LIMIT = 255 };

static const char default_station_name[] = "WinSta0";
static const char default_desktop_name[] = "Default";
static const ServerObjectOps user_handle_operations = {0};

WindowingGuest **windowing_guest_link(WindowingState *state, GuestProcess *process)
{
    WindowingGuest **link = &state->guests;
    while (*link && (*link)->process != process) {
        link = &(*link)->next;
    }
    return link;
}

RuntimeStatus windowing_allocate_handle(WindowingGuest *guest, WindowingObject *object, WindowingObjectType type)
{
    ServerObject *reference;
    RuntimeStatus status = server_object_create(type, &user_handle_operations, object, &reference);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    status = handle_table_allocate(guest->state->handles, reference, &object->handle);
    server_object_release(reference);
    if (status == RUNTIME_STATUS_OK) {
        object->guest = guest;
        object->state = guest->state;
    }
    return status;
}

static bool has_station(const WindowingGuest *guest, const WindowingStation *station)
{
    if (station == guest->inherited_station) {
        return true;
    }
    for (const WindowingStation *owned = guest->stations; owned; owned = owned->next) {
        if (owned == station) {
            return true;
        }
    }
    return false;
}

void *windowing_lookup_handle(WindowingGuest *guest, WindowingHandle handle, WindowingObjectType type)
{
    ServerObject *reference;
    if (handle_table_lookup(guest->state->handles, handle, type, &reference) != RUNTIME_STATUS_OK) {
        return NULL;
    }
    WindowingObject *object = server_object_data(reference);
    server_object_release(reference);
    if (type == WINDOWING_OBJECT_STATION) {
        return has_station(guest, (WindowingStation *)object) ? object : NULL;
    }
    if (type == WINDOWING_OBJECT_DESKTOP) {
        return has_station(guest, ((WindowingDesktop *)object)->station) ? object : NULL;
    }
    return object->guest == guest ? object : NULL;
}

void windowing_close_handle(WindowingObject *object)
{
    if (handle_table_close(object->state->handles, object->handle) != RUNTIME_STATUS_OK) {
        abort();
    }
}

static RuntimeStatus create_desktop(WindowingGuest *guest, WindowingStation *station,
                                    const char *name, WindowingDesktop **out_desktop)
{
    size_t size = strlen(name) + 1;
    WindowingDesktop *desktop = calloc(1, sizeof(*desktop) + size);
    if (!desktop) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    RuntimeStatus status = windowing_allocate_handle(guest, &desktop->object, WINDOWING_OBJECT_DESKTOP);
    if (status != RUNTIME_STATUS_OK) {
        free(desktop);
        return status;
    }
    memcpy(desktop->name, name, size);
    desktop->station = station;
    desktop->cursor_clip = (WindowingRectangle){0, 0, WINDOWING_TOUCH_WIDTH, WINDOWING_TOUCH_HEIGHT};
    desktop->next = station->desktops;
    station->desktops = desktop;
    *out_desktop = desktop;
    return RUNTIME_STATUS_OK;
}

static void release_station(WindowingStation *station)
{
    if (--station->references) {
        return;
    }
    while (station->desktops) {
        WindowingDesktop *desktop = station->desktops;
        station->desktops = desktop->next;
        if (desktop->owns_locator)
            windowing_release_session_object(station->object.state, &desktop->locator);
        windowing_close_handle(&desktop->object);
        free(desktop);
    }
    windowing_clipboard_clear(station);
    windowing_close_handle(&station->object);
    free(station->monitors);
    free(station);
}

static RuntimeStatus create_station(WindowingGuest *guest, const char *name, WindowingStation **out_station)
{
    size_t size = strlen(name) + 1;
    WindowingStation *station = calloc(1, sizeof(*station) + size);
    if (!station) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    RuntimeStatus status = windowing_allocate_handle(guest, &station->object, WINDOWING_OBJECT_STATION);
    if (status != RUNTIME_STATUS_OK) {
        free(station);
        return status;
    }
    station->references = 1;
    status = create_desktop(guest, station, default_desktop_name, &station->default_desktop);
    if (status != RUNTIME_STATUS_OK) {
        release_station(station);
        return status;
    }
    station->input_desktop = station->default_desktop;
    memcpy(station->name, name, size);
    station->next = guest->stations;
    guest->stations = station;
    *out_station = station;
    return RUNTIME_STATUS_OK;
}

static WindowingGuest *find_guest_by_pid(const WindowingState *state, uint32_t process_id)
{
    for (WindowingGuest *guest = state->guests; guest; guest = guest->next) {
        if (guest->process_id == process_id) {
            return guest;
        }
    }
    return NULL;
}

static RuntimeStatus initialize_guest_scope(WindowingGuest *guest, const WindowingGuest *parent)
{
    if (parent) {
        WindowingStation *station = parent->station;
        if (station->references == SIZE_MAX) {
            return RUNTIME_STATUS_LIMIT_REACHED;
        }
        ++station->references;
        guest->inherited_station = guest->station = station;
        guest->desktop = parent->desktop;
        return RUNTIME_STATUS_OK;
    }
    RuntimeStatus status = create_station(guest, default_station_name, &guest->station);
    if (status == RUNTIME_STATUS_OK) {
        guest->desktop = guest->station->default_desktop;
    }
    return status;
}

static RuntimeStatus create_guest(WindowingState *state, GuestProcess *process, const GuestProcessRecord *record)
{
    if (*windowing_guest_link(state, process) || find_guest_by_pid(state, record->process_id)) {
        return RUNTIME_STATUS_ALREADY_EXISTS;
    }
    WindowingGuest *guest = calloc(1, sizeof(*guest));
    if (!guest) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    guest->state = state;
    guest->process = process;
    guest->process_id = record->process_id;
    RuntimeStatus status = initialize_guest_scope(guest, find_guest_by_pid(state, record->parent_process_id));
    if (status != RUNTIME_STATUS_OK) {
        free(guest);
        return status;
    }
    guest->next = state->guests;
    state->guests = guest;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_bind_process(RuntimeContext *context, GuestProcess *process, uint32_t process_id)
{
    if (!process || !process_id) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    GuestProcessRecord record;
    RuntimeStatus status = processes_guest_process_query(context, process_id, GUEST_CURRENT_PROCESS_HANDLE, &record);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingState *state;
    status = windowing_lock_state(context, &state);
    if (status == RUNTIME_STATUS_OK) {
        status = create_guest(state, process, &record);
        windowing_unlock_state(state);
    }
    return status;
}

void windowing_destroy_guest(WindowingGuest *guest)
{
    while (guest->windows) {
        windowing_destroy_window_tree(guest->windows);
    }
    windowing_drop_class(guest);
    while (guest->threads) {
        windowing_thread_destroy(guest->threads);
    }
    windowing_drop_user_handles(guest);
    while (guest->stations) {
        WindowingStation *station = guest->stations;
        guest->stations = station->next;
        release_station(station);
    }
    if (guest->inherited_station) {
        release_station(guest->inherited_station);
    }
    free(guest);
}

static bool valid_name(const char *name)
{
    return name && *name && strlen(name) <= WINDOWING_NAME_LIMIT;
}

static unsigned char fold_ascii(unsigned char character)
{
    return character >= 'A' && character <= 'Z' ? (unsigned char)(character - 'A' + 'a') : character;
}

static bool matching_names(const char *left, const char *right)
{
    while (*left && fold_ascii((unsigned char)*left) == fold_ascii((unsigned char)*right)) {
        ++left;
        ++right;
    }
    return !*left && !*right;
}

RuntimeStatus windowing_station(RuntimeContext *context, GuestProcess *process, const char *name,
                               bool create, WindowingHandle *out_handle)
{
    if (!valid_name(name) || !out_handle) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingStation *station = guest->stations;
    while (station && !matching_names(station->name, name)) {
        station = station->next;
    }
    if (!station && guest->inherited_station && matching_names(guest->inherited_station->name, name)) {
        station = guest->inherited_station;
    }
    if (station) {
        status = create ? RUNTIME_STATUS_ALREADY_EXISTS : RUNTIME_STATUS_OK;
    } else {
        status = create ? create_station(guest, name, &station) : RUNTIME_STATUS_NOT_FOUND;
    }
    if (station) {
        *out_handle = station->object.handle;
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_desktop(RuntimeContext *context, GuestProcess *process, WindowingHandle station_handle,
                               const char *name, bool create, WindowingHandle *out_handle)
{
    if (!valid_name(name) || !out_handle) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingStation *station = station_handle ?
        windowing_lookup_handle(guest, station_handle, WINDOWING_OBJECT_STATION) : guest->station;
    WindowingDesktop *desktop = station ? station->desktops : NULL;
    while (desktop && !matching_names(desktop->name, name)) {
        desktop = desktop->next;
    }
    if (desktop) {
        status = create ? RUNTIME_STATUS_ALREADY_EXISTS : RUNTIME_STATUS_OK;
    } else {
        status = create && station ? create_desktop(guest, station, name, &desktop) : RUNTIME_STATUS_NOT_FOUND;
    }
    if (desktop) {
        *out_handle = desktop->object.handle;
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_get_scope(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                 WindowingDesktopScope *out_scope)
{
    if (!out_scope) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        WindowingThread *thread = windowing_thread_find(guest, thread_id);
        WindowingDesktop *desktop = thread ? thread->desktop : guest->desktop;
        *out_scope = (WindowingDesktopScope){ guest->station->object.handle, desktop->object.handle };
        windowing_unlock_state(guest->state);
    }
    return status;
}

RuntimeStatus windowing_input_desktop(RuntimeContext *context, GuestProcess *process, WindowingHandle selection,
                                      WindowingHandle *output)
{
    if (!output)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingDesktop *desktop = selection ? windowing_lookup_handle(guest, selection, WINDOWING_OBJECT_DESKTOP) :
                                            guest->station->input_desktop;
    if (desktop && desktop->station == guest->station) {
        guest->station->input_desktop = desktop;
        *output = desktop->object.handle;
    } else {
        status = RUNTIME_STATUS_NOT_FOUND;
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_select_station(RuntimeContext *context, GuestProcess *process, WindowingHandle handle)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingStation *station = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_STATION);
    if (!station) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (station != guest->station && guest->threads) {
        status = RUNTIME_STATUS_BUSY;
    } else if (station != guest->station) {
        guest->station = station;
        guest->desktop = station->default_desktop;
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_select_desktop(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                      WindowingHandle handle)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingDesktop *desktop = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_DESKTOP);
    WindowingThread *thread;
    if (!desktop || desktop->station != guest->station) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (!thread_id) {
        guest->desktop = desktop;
    } else if ((status = windowing_thread_get(guest, thread_id, &thread)) == RUNTIME_STATUS_OK) {
        if (thread->desktop != desktop && (thread->window_count || thread->hook_count ||
                                          guest->station->clipboard_opener == thread)) {
            status = RUNTIME_STATUS_BUSY;
        } else if (thread->desktop != desktop) {
            thread->desktop = desktop;
            windowing_update_shared_hooks(thread);
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

static RuntimeStatus desktop_locator(RuntimeContext *context, GuestProcess *process, WindowingHandle handle,
                                     const WindowingDesktopLocator *locator, WindowingDesktopLocator *out_locator)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingDesktop *desktop = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_DESKTOP);
    if (!desktop) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (locator) {
        if (!desktop->locator.id) {
            desktop->locator = *locator;
        } else if (desktop->locator.id != locator->id || desktop->locator.offset != locator->offset) {
            status = RUNTIME_STATUS_ALREADY_EXISTS;
        }
    } else if (!desktop->locator.id) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        *out_locator = desktop->locator;
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_set_desktop_locator(RuntimeContext *context, GuestProcess *process, WindowingHandle desktop,
                                            WindowingDesktopLocator locator)
{
    if (!locator.id) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    return desktop_locator(context, process, desktop, &locator, NULL);
}

RuntimeStatus windowing_get_desktop_locator(RuntimeContext *context, GuestProcess *process, WindowingHandle desktop,
                                            WindowingDesktopLocator *out_locator)
{
    if (!out_locator) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    return desktop_locator(context, process, desktop, NULL, out_locator);
}
