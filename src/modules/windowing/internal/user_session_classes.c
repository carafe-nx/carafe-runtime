#include "user_session_internal.h"

enum {
    USER_CLASS_GLOBAL = 0x4000,
    USER_FIRST_STRING_ATOM = 0xc000,
    USER_LAST_STRING_ATOM = 0xffff,
    USER_CLASS_EXTRA_LIMIT = 4096,
    USER_BUILTIN_CLASS_MASK = 0x8000,
    USER_BUILTIN_DIALOG = 10,
    USER_BUILTIN_MDICLIENT = 13,
    USER_GCL_STYLE = -26,
    USER_GCL_WINDOW_EXTRA = -18,
    USER_GCL_CLASS_EXTRA = -20,
    USER_GCL_INSTANCE = -16,
    USER_GCL_PROCEDURE = -24,
    USER_GCL_CURSOR = -12,
    USER_GCL_BACKGROUND = -10,
    USER_GCL_ICON = -14,
    USER_GCL_SMALL_ICON = -34,
    USER_GCL_MENU_NAME = -8,
    USER_GCL_ATOM = -32
};

struct WindowingAtom {
    WindowingAtom *next;
    uint32_t atom, references;
    size_t units;
    uint16_t name[];
};

static uint16_t fold_class_character(uint16_t character)
{
    return character >= 'A' && character <= 'Z' ? (uint16_t)(character + 'a' - 'A') : character;
}

bool windowing_user_names_equal(const uint16_t *left, const uint16_t *right, size_t units)
{
    for (size_t index = 0; index < units; ++index)
        if (fold_class_character(left[index]) != fold_class_character(right[index]))
            return false;
    return true;
}

static uint32_t integer_atom(const uint16_t *name, size_t units)
{
    if (units < 2 || name[0] != '#')
        return 0;
    uint32_t value = 0;
    for (size_t index = 1; index < units; ++index) {
        if (name[index] < '0' || name[index] > '9')
            return 0;
        value = value * 10 + (uint32_t)(name[index] - '0');
        if (value >= USER_FIRST_STRING_ATOM)
            return 0;
    }
    return value;
}

static RuntimeStatus find_or_add_atom(WindowingAtom **table, const uint16_t *name, size_t units,
                                      bool add, uint32_t *out_atom)
{
    *out_atom = integer_atom(name, units);
    if (*out_atom)
        return RUNTIME_STATUS_OK;

    WindowingAtom **available = table;
    uint32_t atom = USER_FIRST_STRING_ATOM + 1;
    for (WindowingAtom *entry = *table; entry; entry = entry->next) {
        if (entry->units == units && windowing_user_names_equal(entry->name, name, units)) {
            if (add && entry->references == INT32_MAX)
                return RUNTIME_STATUS_LIMIT_REACHED;
            if (add)
                ++entry->references;
            *out_atom = entry->atom;
            return RUNTIME_STATUS_OK;
        }
        if (entry->atom == atom) {
            ++atom;
            available = &entry->next;
        }
    }
    if (!add)
        return RUNTIME_STATUS_NOT_FOUND;
    if (atom > USER_LAST_STRING_ATOM)
        return RUNTIME_STATUS_LIMIT_REACHED;
    WindowingAtom *entry = malloc(sizeof(*entry) + units * sizeof(*name));
    if (!entry)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    *entry = (WindowingAtom){.next = *available, .atom = atom, .references = 1, .units = units};
    memcpy(entry->name, name, units * sizeof(*name));
    *available = entry;
    *out_atom = atom;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus query_or_remove_atom(WindowingAtom **table, uint32_t atom, bool remove,
                                          WindowingAtomResult *result, void *name, size_t capacity)
{
    WindowingAtom **link = table;
    while (*link && (*link)->atom < atom)
        link = &(*link)->next;
    WindowingAtom *entry = *link;
    if (!entry || entry->atom != atom)
        return RUNTIME_STATUS_NOT_FOUND;
    if (remove) {
        if (!--entry->references) {
            *link = entry->next;
            free(entry);
        }
        return RUNTIME_STATUS_OK;
    }
    size_t bytes = entry->units * sizeof(*entry->name);
    *result = (WindowingAtomResult){entry->atom, entry->references, bytes};
    if (capacity)
        memcpy(name, entry->name, capacity < bytes ? capacity : bytes);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_property_atom(WindowingState *state, const uint16_t *name, size_t units, bool add, uint32_t *atom)
{
    return find_or_add_atom(&state->system_atoms, name, units, add, atom);
}

void windowing_release_property_atom(WindowingState *state, uint32_t atom)
{
    if (atom > USER_FIRST_STRING_ATOM)
        (void)query_or_remove_atom(&state->system_atoms, atom, true, NULL, NULL, 0);
}

RuntimeStatus windowing_atom(RuntimeContext *context, const WindowingAtomRequest *request,
                             WindowingAtomResult *result, void *name, size_t capacity)
{
    if (!request || !result || (capacity && !name))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    bool find = request->operation == WINDOWING_ATOM_FIND;
    bool add = request->operation == WINDOWING_ATOM_ADD;
    if ((find || add) && (!request->name || !request->units || request->units > WINDOWING_CLASS_NAME_LIMIT))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (!find && !add && request->operation != WINDOWING_ATOM_REMOVE && request->operation != WINDOWING_ATOM_QUERY)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *result = (WindowingAtomResult){0};
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(context, &state);
    if (status == RUNTIME_STATUS_OK) {
        WindowingAtom **table = request->user ? &state->user_atoms : &state->system_atoms;
        status = find || add ? find_or_add_atom(table, request->name, request->units, add, &result->atom) :
                 query_or_remove_atom(table, request->atom, request->operation == WINDOWING_ATOM_REMOVE,
                                      result, name, capacity);
        windowing_unlock_state(state);
    }
    return status;
}

bool windowing_user_class_matches_locked(const WindowingClass *window_class, uint32_t atom,
                                         const uint16_t *name, size_t units)
{
    const SharedClass *shared = window_class->shared;
    return atom ? window_class->atom == atom :
                  shared->name_length == units * sizeof(*name) && windowing_user_names_equal(shared->name, name, units);
}

WindowingClass *windowing_user_find_class_locked(WindowingGuest *guest, uint32_t atom, const uint16_t *name,
                                                 size_t units, uint64_t instance)
{
    WindowingClass *global = NULL;
    for (WindowingClass *window_class = guest->classes; window_class; window_class = window_class->next) {
        if (!windowing_user_class_matches_locked(window_class, atom, name, units))
            continue;
        if (!window_class->shared->local)
            global = window_class;
        else if (!instance || window_class->shared->info.instance == instance)
            return window_class;
    }
    return global;
}

static size_t numeric_class_name(uint16_t *name, uint32_t atom)
{
    uint16_t digits[5];
    size_t units = 0;
    do {
        digits[units++] = (uint16_t)('0' + atom % 10);
        atom /= 10;
    } while (atom);
    name[0] = '#';
    for (size_t index = 0; index < units; ++index)
        name[index + 1] = digits[units - index - 1];
    return units + 1;
}

static bool registration_valid(const WindowingClassRegistration *request)
{
    return request && (request->atom || request->name_units) && request->atom <= UINT16_MAX &&
        request->name_units <= WINDOWING_CLASS_NAME_LIMIT && (!request->name_units || request->name) &&
        request->info.class_extra <= USER_CLASS_EXTRA_LIMIT && request->info.window_extra <= USER_CLASS_EXTRA_LIMIT;
}

static RuntimeStatus register_class_locked(WindowingGuest *guest, const WindowingClassRegistration *request,
                                           uint32_t *out_atom, WindowingDesktopLocator *out_locator)
{
    uint32_t atom = request->atom;
    const uint16_t *name = request->name;
    size_t units = request->name_units;
    uint16_t numeric_name[6];
    if (!units) {
        units = numeric_class_name(numeric_name, atom);
        name = numeric_name;
    }
    bool local = !request->function_id && !(request->info.style & USER_CLASS_GLOBAL);
    for (WindowingClass *entry = guest->classes; entry; entry = entry->next) {
        if (!windowing_user_class_matches_locked(entry, request->atom, name, units))
            continue;
        if (local == (bool)entry->shared->local && (!local || request->info.instance == entry->shared->info.instance))
            return RUNTIME_STATUS_ALREADY_EXISTS;
    }
    WindowingClass *window_class = calloc(1, sizeof(*window_class));
    if (!window_class)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    SharedObject *object;
    RuntimeStatus status = windowing_user_allocate_object_locked(guest->state,
                                                                offsetof(SharedClass, extra) + request->info.class_extra,
                                                                &window_class->locator, &object);
    if (status != RUNTIME_STATUS_OK) {
        free(window_class);
        return status;
    }
    if (!atom) {
        status = find_or_add_atom(&guest->state->user_atoms, name, units, true, &atom);
        if (status != RUNTIME_STATUS_OK) {
            windowing_release_session_object(guest->state, &window_class->locator);
            free(window_class);
            return status;
        }
    }
    SharedClass *shared = (SharedClass *)object->data;
    shared->info = request->info;
    shared->info.atom = atom;
    shared->name_offset = request->name_offset < units ? request->name_offset : 0;
    shared->name_length = (uint32_t)(units * sizeof(*name));
    shared->local = local;
    memcpy(shared->name, name, shared->name_length);
    window_class->shared = shared;
    window_class->client_pointer = request->client_pointer;
    window_class->function_id = request->function_id;
    window_class->atom = atom;
    window_class->ansi = request->ansi;
    window_class->owns_atom = !request->atom && atom > USER_FIRST_STRING_ATOM;
    window_class->next = guest->classes;
    guest->classes = window_class;
    windowing_user_end_update_locked(object);
    *out_atom = shared->info.atom;
    *out_locator = window_class->locator;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_register_class(RuntimeContext *context, GuestProcess *process,
                                       const WindowingClassRegistration *request, uint32_t *out_atom,
                                       WindowingDesktopLocator *out_locator)
{
    if (!registration_valid(request) || !out_atom || !out_locator)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        status = register_class_locked(guest, request, out_atom, out_locator);
        windowing_unlock_state(guest->state);
    }
    return status;
}

static void release_class(WindowingGuest *guest, WindowingClass **link)
{
    WindowingClass *window_class = *link;
    *link = window_class->next;
    if (window_class->owns_atom)
        (void)query_or_remove_atom(&guest->state->user_atoms, window_class->atom, true, NULL, NULL, 0);
    windowing_release_session_object(guest->state, &window_class->locator);
    free(window_class);
}

void windowing_drop_class(WindowingGuest *guest)
{
    while (guest->classes)
        release_class(guest, &guest->classes);
}

RuntimeStatus windowing_unregister_class(RuntimeContext *context, GuestProcess *process,
                                         const WindowingClassRegistration *request,
                                         WindowingClassResources *out_resources)
{
    if (!registration_valid(request) || !out_resources)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingClass *window_class = windowing_user_find_class_locked(guest, request->atom, request->name, request->name_units,
                                              request->info.instance);
    if (!window_class) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (window_class->windows) {
        status = RUNTIME_STATUS_BUSY;
    } else {
        *out_resources = (WindowingClassResources){window_class->client_pointer, window_class->shared->info.menu_name,
                                                   window_class->shared->info.background};
        WindowingClass **link = &guest->classes;
        while (*link != window_class)
            link = &(*link)->next;
        release_class(guest, link);
    }
    windowing_unlock_state(guest->state);
    return status;
}

uint32_t windowing_user_class_private_size_locked(const WindowingClass *window_class)
{
    uint32_t builtin = window_class->function_id ^ USER_BUILTIN_CLASS_MASK;
    return window_class->function_id >= USER_BUILTIN_CLASS_MASK && builtin < USER_BUILTIN_CLASS_MASK &&
           builtin != USER_BUILTIN_DIALOG && builtin != USER_BUILTIN_MDICLIENT ?
           window_class->shared->info.window_extra : 0;
}

static RuntimeStatus exchange_class_value(WindowingClass *window_class, const WindowingUserValue *request,
                                          uint64_t *old_value)
{
    SharedClass *shared = window_class->shared;
    WindowingClassInfo *info = &shared->info;
    switch (request->offset) {
    case USER_GCL_STYLE: windowing_user_exchange_word(&info->style, request, old_value); break;
    case USER_GCL_WINDOW_EXTRA:
        if (request->set && request->value > USER_CLASS_EXTRA_LIMIT)
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        windowing_user_exchange_word(&info->window_extra, request, old_value);
        break;
    case USER_GCL_CLASS_EXTRA:
    case USER_GCL_ATOM:
        if (request->set)
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        *old_value = request->offset == USER_GCL_ATOM ? info->atom : info->class_extra;
        break;
    case USER_GCL_INSTANCE: windowing_user_exchange_long(&info->instance, request, old_value); break;
    case USER_GCL_PROCEDURE:
        windowing_user_exchange_long(&info->procedure, request, old_value);
        if (request->set)
            window_class->ansi = request->ansi;
        break;
    case USER_GCL_CURSOR: windowing_user_exchange_word(&info->cursor, request, old_value); break;
    case USER_GCL_BACKGROUND: windowing_user_exchange_word(&info->background, request, old_value); break;
    case USER_GCL_ICON: windowing_user_exchange_word(&info->icon, request, old_value); break;
    case USER_GCL_SMALL_ICON: windowing_user_exchange_word(&info->small_icon, request, old_value); break;
    case USER_GCL_MENU_NAME: windowing_user_exchange_long(&info->menu_name, request, old_value); break;
    default: return windowing_user_exchange_extra_value(shared->extra, info->class_extra, 0, request, old_value);
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_user_class_value(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                         const WindowingUserValue *request, uint64_t *old_value)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingWindow *window = lookup_user_window(guest, handle);
    if (window) {
        SharedObject *object = windowing_user_session_object_locked(guest->state->session, window->window_class->locator);
        if (request->set)
            windowing_user_begin_update_locked(object);
        status = exchange_class_value(window->window_class, request, old_value);
        if (request->set)
            windowing_user_end_update_locked(object);
    } else {
        status = RUNTIME_STATUS_NOT_FOUND;
    }
    windowing_unlock_state(guest->state);
    return status;
}

void windowing_user_destroy_atoms_locked(WindowingState *state)
{
    WindowingAtom **tables[] = {&state->system_atoms, &state->user_atoms};
    for (size_t table = 0; table < sizeof(tables) / sizeof(*tables); ++table) {
        while (*tables[table]) {
            WindowingAtom *entry = *tables[table];
            *tables[table] = entry->next;
            free(entry);
        }
    }
}

void windowing_user_attach_class_locked(WindowingWindow *window, WindowingClass *window_class)
{
    window->window_class = window_class;
    ++window_class->windows;
}

void windowing_user_detach_class_locked(WindowingWindow *window)
{
    if (window->window_class)
        --window->window_class->windows;
}
