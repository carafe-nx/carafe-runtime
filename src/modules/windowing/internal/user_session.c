#include <stdatomic.h>

#include "windowing_internal.h"

enum {
    SESSION_CAPACITY = 0x200000,
    USER_FIRST_HANDLE = 0x0020,
    USER_LAST_HANDLE = 0xffef,
    USER_HANDLE_COUNT = (USER_LAST_HANDLE - USER_FIRST_HANDLE + 1) / 2,
    USER_WINDOW_TYPE = 1,
    USER_GENERATION_SHIFT = 16,
    USER_ALIGNMENT = 8,
    USER_HOOK_COUNT = 17,
    USER_CLASS_GLOBAL = 0x4000,
    USER_STYLE_LAYOUT_RTL = 0x00400000,
    USER_FIRST_STRING_ATOM = 0xc000,
    USER_LAST_STRING_ATOM = 0xffff,
    USER_DESKTOP_ATOM = 0x8001,
    USER_CLASS_EXTRA_LIMIT = 4096,
    USER_BUILTIN_CLASS_MASK = 0x8000,
    USER_BUILTIN_DIALOG = 10,
    USER_BUILTIN_MDICLIENT = 13,
    USER_PER_MONITOR_DPI_CONTEXT = 0x12,
    USER_TOP_WINDOW = 1,
    USER_MESSAGE_WINDOW = 2,
    USER_GWL_STYLE = -16,
    USER_GWL_EXTENDED_STYLE = -20,
    USER_GWLP_ID = -12,
    USER_GWLP_INSTANCE = -6,
    USER_GWLP_PROCEDURE = -4,
    USER_GWLP_USER_DATA = -21,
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
    USER_GCL_ATOM = -32,
    USER_STYLE_CHILD = 0x40000000
};

#define USER_STYLE_POPUP UINT32_C(0x80000000)

typedef struct UserEntry {
    uint64_t offset;
    uint32_t thread_id, process_id;
    uint64_t id;
    _Atomic uint64_t identity;
} UserEntry;

typedef struct SharedObject {
    _Atomic uint64_t sequence;
    uint64_t id;
    unsigned char data[];
} SharedObject;

typedef struct SessionBlock {
    uint64_t size;
} SessionBlock;

typedef struct SharedDesktop {
    uint32_t flags;
    int32_t cursor_x, cursor_y;
    uint32_t cursor_changed;
    WindowingRectangle cursor_clip;
    uint8_t keys[256];
    uint64_t monitor_serial, key_serial;
} SharedDesktop;

typedef struct SharedQueue {
    int64_t access_time;
    uint32_t wake_mask, wake_bits, changed_mask, changed_bits, internal_bits;
    int32_t hooks[USER_HOOK_COUNT];
} SharedQueue;

typedef struct SharedInput {
    uint32_t foreground, active, focus, capture, menu_owner, move_size, caret;
    WindowingRectangle caret_bounds;
    uint32_t cursor;
    int32_t cursor_count;
    uint8_t keys[256];
    int32_t key_lock;
    uint64_t key_serial;
} SharedInput;

typedef struct SharedClass {
    uint32_t name_offset, name_length;
    uint16_t name[WINDOWING_CLASS_NAME_LIMIT], local;
    WindowingClassInfo info;
    unsigned char extra[];
} SharedClass;

typedef struct SharedWindow {
    WindowingDesktopLocator window_class;
    uint32_t dpi_context, function_id, ansi, padding;
    WindowingRatio dpi, raw_dpi;
    uint32_t private_size, extra_size;
    uint64_t id, instance, user_data, procedure;
    unsigned char extra[];
} SharedWindow;

struct WindowingSession {
    MemoryMappedSection *mapping;
    unsigned char *data;
    uint64_t used, free_block, next_id;
    uint32_t next_handle;
    WindowingWindow *windows[USER_HANDLE_COUNT];
};

struct WindowingClass {
    WindowingClass *next;
    WindowingDesktopLocator locator;
    SharedClass *shared;
    uint64_t client_pointer;
    uint32_t atom, function_id, windows;
    bool ansi, owns_atom;
};

struct WindowingProperty {
    WindowingProperty *next;
    uint64_t value;
    uint32_t atom;
    size_t units;
    uint16_t name[];
};

struct WindowingAtom {
    WindowingAtom *next;
    uint32_t atom, references;
    size_t units;
    uint16_t name[];
};

_Static_assert(sizeof(UserEntry) == 32 && offsetof(UserEntry, identity) == 24, "USER entry");
_Static_assert(offsetof(SharedObject, data) == 16, "shared object header");
_Static_assert(sizeof(SharedDesktop) == 304 && sizeof(SharedInput) == 320 && sizeof(SharedQueue) == 96,
               "shared desktop, input and queue");
_Static_assert(offsetof(SharedClass, extra) == 576 && offsetof(SharedWindow, extra) == 80 &&
               offsetof(SharedWindow, procedure) == 72, "shared class and window");

static const uint16_t session_name[] = u"\\KernelObjects\\__wine_session";
static const size_t session_name_units = sizeof(session_name) / sizeof(*session_name) - 1;
static bool class_names_equal(const uint16_t *, const uint16_t *, size_t);
static void publish_input_windows(WindowingThread *thread);

bool windowing_is_session_name(const uint16_t *name, size_t units, bool case_insensitive)
{
    return units == session_name_units &&
        (case_insensitive ? class_names_equal(name, session_name, units) :
                            !memcmp(name, session_name, units * sizeof(*name)));
}

static RuntimeStatus ensure_session_locked(WindowingState *state)
{
    if (state->session)
        return RUNTIME_STATUS_OK;
    WindowingSession *session = calloc(1, sizeof(*session));
    if (!session)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    MemoryMappingCreate create = {
        .size = SESSION_CAPACITY, .descriptor = -1, .flags = MEMORY_SEC_COMMIT,
        .descriptor_access = MEMORY_MAPPING_READ_DATA | MEMORY_MAPPING_WRITE_DATA,
        .name = {session_name, session_name_units}
    };
    RuntimeStatus status = memory_mapping_create(state->context, &create, &session->mapping);
    if (status == RUNTIME_STATUS_OK) {
        void *data;
        status = memory_mapping_server_view(session->mapping, &data);
        if (status == RUNTIME_STATUS_OK) {
            session->data = data;
            session->used = USER_HANDLE_COUNT * sizeof(UserEntry);
            state->session = session;
            return RUNTIME_STATUS_OK;
        }
    }
    memory_mapping_release(session->mapping);
    free(session);
    return status;
}

RuntimeStatus windowing_ensure_session(RuntimeContext *context)
{
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(context, &state);
    if (status == RUNTIME_STATUS_OK) {
        status = ensure_session_locked(state);
        windowing_unlock_state(state);
    }
    return status;
}

void windowing_destroy_session(WindowingState *state)
{
    WindowingAtom **tables[] = {&state->system_atoms, &state->user_atoms};
    for (size_t table = 0; table < sizeof(tables) / sizeof(*tables); ++table) {
        while (*tables[table]) {
            WindowingAtom *entry = *tables[table];
            *tables[table] = entry->next;
            free(entry);
        }
    }
    if (!state->session)
        return;
    memory_mapping_release(state->session->mapping);
    free(state->session);
}

static SharedObject *session_object(WindowingSession *session, WindowingDesktopLocator locator)
{
    return (SharedObject *)(session->data + locator.offset);
}

static void begin_update(SharedObject *object)
{
    atomic_fetch_add_explicit(&object->sequence, 1, memory_order_acq_rel);
}

static void end_update(SharedObject *object)
{
    atomic_fetch_add_explicit(&object->sequence, 1, memory_order_release);
}

static void write_key_state(uint8_t *keys, const WindowingInputState *input)
{
    enum { KEYS_PER_WORD = 64, KEY_DOWN = 0x80 };
    for (size_t key = 0; key < sizeof(input->keys_down) * 8; ++key)
        keys[key] = (input->keys_down[key / KEYS_PER_WORD] >> (key % KEYS_PER_WORD)) & 1 ? KEY_DOWN : 0;
}

static uint32_t window_user_handle(const WindowingWindow *window)
{
    return window ? window->user_handle : 0;
}

static void copy_input_windows(SharedInput *shared, const WindowingThread *thread)
{
    WindowingWindow *foreground = thread->desktop->foreground;
    shared->foreground = foreground && foreground->thread == thread;
    shared->active = window_user_handle(thread->active);
    shared->focus = window_user_handle(thread->focus);
    shared->capture = window_user_handle(thread->capture);
    shared->menu_owner = thread->capture_menu ? shared->capture : 0;
    shared->move_size = thread->capture_move_size ? shared->capture : 0;
    shared->caret = thread->caret.window;
    shared->caret_bounds = thread->caret.bounds;
    shared->cursor = thread->cursor_handle;
    shared->cursor_count = thread->cursor_count;
}

void windowing_update_shared_input(WindowingThread *thread)
{
    WindowingDesktop *desktop = thread->desktop;
    WindowingSession *session = thread->guest->state->session;
    if (desktop->owns_locator) {
        SharedObject *object = session_object(session, desktop->locator);
        SharedDesktop *shared = (SharedDesktop *)object->data;
        begin_update(object);
        shared->cursor_x = desktop->input.mouse_x;
        shared->cursor_y = desktop->input.mouse_y;
        shared->cursor_changed = desktop->cursor_changed;
        shared->cursor_clip = desktop->cursor_clip;
        write_key_state(shared->keys, &desktop->input);
        ++shared->key_serial;
        end_update(object);
    }
    if (thread->input_locator.id) {
        SharedObject *object = session_object(session, thread->input_locator);
        SharedInput *shared = (SharedInput *)object->data;
        begin_update(object);
        write_key_state(shared->keys, &desktop->input);
        copy_input_windows(shared, thread);
        ++shared->key_serial;
        end_update(object);
    }
}

static uint64_t *block_next(WindowingSession *session, uint64_t offset)
{
    return (uint64_t *)(session->data + offset + sizeof(SessionBlock) + sizeof(SharedObject));
}

static RuntimeStatus allocate_object(WindowingState *state, size_t payload, WindowingDesktopLocator *locator,
                                     SharedObject **out_object)
{
    RuntimeStatus status = ensure_session_locked(state);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingSession *session = state->session;
    size_t minimum = offsetof(SharedClass, extra);
    if (payload < minimum)
        payload = minimum;
    uint64_t size = (sizeof(SessionBlock) + sizeof(SharedObject) + payload + USER_ALIGNMENT - 1) &
                    ~(uint64_t)(USER_ALIGNMENT - 1);
    uint64_t *link = &session->free_block;
    SessionBlock *block = NULL;
    while (*link) {
        block = (SessionBlock *)(session->data + *link);
        if (block->size >= size)
            break;
        link = block_next(session, *link);
    }
    uint64_t offset = *link;
    if (offset) {
        *link = *block_next(session, offset);
    } else {
        if (size > SESSION_CAPACITY - session->used)
            return RUNTIME_STATUS_LIMIT_REACHED;
        offset = session->used;
        session->used += size;
        block = (SessionBlock *)(session->data + offset);
        block->size = size;
    }
    *locator = (WindowingDesktopLocator){++session->next_id, offset + sizeof(SessionBlock)};
    SharedObject *object = session_object(session, *locator);
    begin_update(object);
    object->id = locator->id;
    memset(object->data, 0, (size_t)block->size - sizeof(SessionBlock) - sizeof(SharedObject));
    *out_object = object;
    return RUNTIME_STATUS_OK;
}

void windowing_release_session_object(WindowingState *state, WindowingDesktopLocator *locator)
{
    if (!locator->id)
        return;
    WindowingSession *session = state->session;
    SharedObject *object = session_object(session, *locator);
    begin_update(object);
    object->id = 0;
    uint64_t offset = locator->offset - sizeof(SessionBlock);
    *block_next(session, offset) = session->free_block;
    session->free_block = offset;
    end_update(object);
    *locator = (WindowingDesktopLocator){0};
}

RuntimeStatus windowing_ensure_desktop_locator(RuntimeContext *context, GuestProcess *process, WindowingHandle handle,
                                               WindowingDesktopLocator *out_locator)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingDesktop *desktop = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_DESKTOP);
    if (!desktop) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (!desktop->locator.id) {
        SharedObject *object;
        status = allocate_object(guest->state, sizeof(SharedDesktop), &desktop->locator, &object);
        if (status == RUNTIME_STATUS_OK) {
            SharedDesktop *shared = (SharedDesktop *)object->data;
            shared->flags = desktop->flags;
            shared->cursor_clip = desktop->cursor_clip;
            shared->cursor_x = desktop->input.mouse_x;
            shared->cursor_y = desktop->input.mouse_y;
            shared->cursor_changed = desktop->cursor_changed;
            write_key_state(shared->keys, &desktop->input);
            shared->monitor_serial = desktop->station->monitor_revision;
            end_update(object);
            desktop->owns_locator = true;
        }
    }
    if (status == RUNTIME_STATUS_OK)
        *out_locator = desktop->locator;
    windowing_unlock_state(guest->state);
    return status;
}

void windowing_update_shared_queue(WindowingThread *thread)
{
    if (!thread->queue_locator.id)
        return;
    SharedObject *object = session_object(thread->guest->state->session, thread->queue_locator);
    SharedQueue *queue = (SharedQueue *)object->data;
    if (queue->wake_mask == thread->wake_mask && queue->wake_bits == thread->wake_bits &&
        queue->changed_mask == thread->changed_mask && queue->changed_bits == thread->changed_bits)
        return;
    begin_update(object);
    queue->wake_mask = thread->wake_mask;
    queue->wake_bits = thread->wake_bits;
    queue->changed_mask = thread->changed_mask;
    queue->changed_bits = thread->changed_bits;
    end_update(object);
}

static RuntimeStatus update_station_monitors(WindowingStation *station, const void *monitors, size_t size,
                                            bool invalidate)
{
    bool changed = size != station->monitor_bytes || (size && memcmp(station->monitors, monitors, size));
    if (changed) {
        WindowingMonitor *replacement = size ? malloc(size) : NULL;
        if (size && !replacement)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        if (size)
            memcpy(replacement, monitors, size);
        free(station->monitors);
        station->monitors = replacement;
        station->monitor_bytes = size;
    }
    if (!changed && !invalidate && station->monitor_revision)
        return RUNTIME_STATUS_OK;

    ++station->monitor_revision;
    for (WindowingDesktop *desktop = station->desktops; desktop; desktop = desktop->next) {
        if (!desktop->owns_locator)
            continue;
        SharedObject *object = session_object(station->object.state->session, desktop->locator);
        SharedDesktop *shared = (SharedDesktop *)object->data;
        begin_update(object);
        shared->monitor_serial = station->monitor_revision;
        end_update(object);
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_set_station_monitors(RuntimeContext *context, GuestProcess *process, const void *monitors,
                                             size_t size, bool invalidate, uint64_t *out_revision)
{
    if (!out_revision || (size && !monitors) || size % sizeof(WindowingMonitor))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        if (!guest->station) {
            status = RUNTIME_STATUS_NOT_FOUND;
        } else {
            status = update_station_monitors(guest->station, monitors, size, invalidate);
            if (status == RUNTIME_STATUS_OK)
                *out_revision = guest->station->monitor_revision;
        }
        windowing_unlock_state(guest->state);
    }
    return status;
}

static RuntimeStatus thread_locator(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                    bool input, WindowingDesktopLocator *out_locator)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingThread *thread;
    status = windowing_thread_get(guest, thread_id, &thread);
    if (status == RUNTIME_STATUS_OK) {
        WindowingDesktopLocator *locator = input ? &thread->input_locator : &thread->queue_locator;
        if (!locator->id) {
            SharedObject *object;
            status = allocate_object(guest->state, input ? sizeof(SharedInput) : sizeof(SharedQueue), locator,
                                     &object);
            if (status == RUNTIME_STATUS_OK) {
                end_update(object);
                if (input)
                    windowing_update_shared_input(thread);
                else
                    windowing_update_shared_queue(thread);
            }
        }
        if (status == RUNTIME_STATUS_OK)
            *out_locator = *locator;
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_queue_locator(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                      WindowingDesktopLocator *out_locator)
{
    return thread_locator(context, process, thread_id, false, out_locator);
}

RuntimeStatus windowing_input_locator(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                      WindowingDesktopLocator *out_locator)
{
    return thread_locator(context, process, thread_id, true, out_locator);
}

RuntimeStatus windowing_user_object_info(RuntimeContext *context, GuestProcess *process, WindowingHandle handle,
                                         bool desktop, bool set, uint32_t flags, WindowingUserObjectInfo *out_info)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingDesktop *desktop_object = desktop ? windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_DESKTOP) :
                                                NULL;
    WindowingStation *station = desktop ? NULL : windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_STATION);
    uint32_t *object_flags = desktop_object ? &desktop_object->flags : station ? &station->flags : NULL;
    if (!object_flags) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        *out_info = (WindowingUserObjectInfo){*object_flags, desktop};
        if (set) {
            *object_flags = flags;
            if (desktop_object && desktop_object->owns_locator) {
                SharedObject *object = session_object(guest->state->session, desktop_object->locator);
                begin_update(object);
                ((SharedDesktop *)object->data)->flags = flags;
                end_update(object);
            }
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

static uint16_t fold_class_character(uint16_t character)
{
    return character >= 'A' && character <= 'Z' ? (uint16_t)(character + 'a' - 'A') : character;
}

static bool class_names_equal(const uint16_t *left, const uint16_t *right, size_t units)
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
        if (entry->units == units && class_names_equal(entry->name, name, units)) {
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

static bool class_matches(const WindowingClass *window_class, uint32_t atom, const uint16_t *name, size_t units)
{
    const SharedClass *shared = window_class->shared;
    return atom ? window_class->atom == atom :
                  shared->name_length == units * sizeof(*name) && class_names_equal(shared->name, name, units);
}

static WindowingClass *find_class(WindowingGuest *guest, uint32_t atom, const uint16_t *name, size_t units,
                                 uint64_t instance)
{
    WindowingClass *global = NULL;
    for (WindowingClass *window_class = guest->classes; window_class; window_class = window_class->next) {
        if (!class_matches(window_class, atom, name, units))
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
        if (!class_matches(entry, request->atom, name, units))
            continue;
        if (local == (bool)entry->shared->local && (!local || request->info.instance == entry->shared->info.instance))
            return RUNTIME_STATUS_ALREADY_EXISTS;
    }
    WindowingClass *window_class = calloc(1, sizeof(*window_class));
    if (!window_class)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    SharedObject *object;
    RuntimeStatus status = allocate_object(guest->state, offsetof(SharedClass, extra) + request->info.class_extra,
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
    end_update(object);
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
    WindowingClass *window_class = find_class(guest, request->atom, request->name, request->name_units,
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

static uint32_t handle_index(uint32_t handle)
{
    return ((handle & UINT16_MAX) - USER_FIRST_HANDLE) / 2;
}

WindowingWindow *lookup_user_window(WindowingGuest *guest, uint32_t handle)
{
    WindowingSession *session = guest->state->session;
    uint32_t index = handle_index(handle);
    if (!session || index >= USER_HANDLE_COUNT || (handle & 1))
        return NULL;
    WindowingWindow *window = session->windows[index];
    if (!window || window->object.guest != guest)
        return NULL;
    uint32_t generation = handle >> USER_GENERATION_SHIFT;
    return !generation || generation == UINT16_MAX || window->user_handle == handle ? window : NULL;
}

static RuntimeStatus publish_handle(WindowingSession *session, uint32_t process_id, uint32_t thread_id,
                                    uint16_t type, WindowingDesktopLocator locator, uint32_t *out_handle)
{
    UserEntry *entries = (UserEntry *)session->data;
    uint32_t index = session->next_handle;
    while ((uint16_t)atomic_load_explicit(&entries[index].identity, memory_order_relaxed)) {
        index = (index + 1) % USER_HANDLE_COUNT;
        if (index == session->next_handle)
            return RUNTIME_STATUS_LIMIT_REACHED;
    }
    session->next_handle = (index + 1) % USER_HANDLE_COUNT;
    UserEntry *entry = entries + index;
    uint32_t generation = (uint32_t)(atomic_load_explicit(&entry->identity, memory_order_relaxed) >>
                                     USER_GENERATION_SHIFT) + 1;
    if (generation >= UINT16_MAX)
        generation = 1;
    *out_handle = generation << USER_GENERATION_SHIFT | (index * 2 + USER_FIRST_HANDLE);
    entry->offset = locator.offset;
    entry->id = locator.id;
    entry->process_id = process_id;
    entry->thread_id = thread_id;
    atomic_store_explicit(&entry->identity, (uint64_t)generation << USER_GENERATION_SHIFT | type,
                          memory_order_release);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus publish_window(WindowingWindow *window)
{
    WindowingSession *session = window->object.state->session;
    RuntimeStatus status = publish_handle(session, window->system_window ? 0 : window->object.guest->process_id,
        window->system_window ? 0 : window->thread->thread_id, USER_WINDOW_TYPE, window->locator, &window->user_handle);
    if (status == RUNTIME_STATUS_OK)
        session->windows[handle_index(window->user_handle)] = window;
    return status;
}

static void release_handle(UserEntry *entry, uint64_t identity)
{
    atomic_store_explicit(&entry->identity, identity & ~UINT64_C(0xffff), memory_order_release);
}

void windowing_drop_user_handles(WindowingGuest *guest)
{
    if (!guest->state->session)
        return;
    UserEntry *entries = (UserEntry *)guest->state->session->data;
    for (size_t index = 0; index < USER_HANDLE_COUNT; ++index) {
        UserEntry *entry = &entries[index];
        uint64_t identity = atomic_load_explicit(&entry->identity, memory_order_relaxed);
        if ((uint16_t)identity && entry->process_id == guest->process_id)
            release_handle(entry, identity);
    }
}

RuntimeStatus windowing_allocate_user_handle(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                             uint16_t type, uint32_t *out_handle)
{
    if (!type || type == USER_WINDOW_TYPE || !out_handle)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        status = ensure_session_locked(guest->state);
        if (status == RUNTIME_STATUS_OK)
            status = publish_handle(guest->state->session, guest->process_id, thread_id, type,
                                    (WindowingDesktopLocator){0}, out_handle);
        windowing_unlock_state(guest->state);
    }
    return status;
}

RuntimeStatus windowing_free_user_handle(RuntimeContext *context, GuestProcess *process, uint32_t handle, uint16_t type)
{
    uint32_t index = handle_index(handle);
    if (!type || type == USER_WINDOW_TYPE || index >= USER_HANDLE_COUNT || (handle & 1))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        status = RUNTIME_STATUS_NOT_FOUND;
        if (guest->state->session) {
            UserEntry *entry = (UserEntry *)guest->state->session->data + index;
            uint64_t identity = atomic_load_explicit(&entry->identity, memory_order_relaxed);
            uint64_t expected = (handle & ~UINT32_C(0xffff)) | type;
            if (identity == expected && entry->process_id == guest->process_id) {
                release_handle(entry, identity);
                status = RUNTIME_STATUS_OK;
            }
        }
        windowing_unlock_state(guest->state);
    }
    return status;
}

void windowing_drop_user_window(WindowingWindow *window)
{
    WindowingState *state = window->object.state;
    WindowingThread *thread = window->thread;
    bool was_caret = window->user_handle && thread->caret.window == window->user_handle;
    bool was_foreground = thread->desktop->foreground == window;
    bool was_capture = thread->capture == window;
    bool was_active = thread->active == window;
    bool was_focus = thread->focus == window;
    if (was_caret)
        thread->caret = (WindowingCaret){.hide_count = 1};
    if (was_foreground)
        thread->desktop->foreground = NULL;
    if (was_active)
        thread->active = NULL;
    if (was_focus)
        thread->focus = NULL;
    if (was_capture) {
        thread->capture = NULL;
        thread->capture_menu = false;
        thread->capture_move_size = false;
    }
    if (was_caret || was_foreground || was_capture || was_active || was_focus)
        publish_input_windows(thread);
    free(window->title);
    free(window->region);
    while (window->properties) {
        WindowingProperty *property = window->properties;
        window->properties = property->next;
        free(property);
    }
    if (window->user_handle) {
        uint32_t index = handle_index(window->user_handle);
        UserEntry *entry = (UserEntry *)state->session->data + index;
        uint64_t generation = window->user_handle >> USER_GENERATION_SHIFT;
        release_handle(entry, generation << USER_GENERATION_SHIFT);
        state->session->windows[index] = NULL;
    }
    windowing_release_session_object(state, &window->locator);
    if (window->window_class)
        --window->window_class->windows;
}

static uint32_t class_private_size(const WindowingClass *window_class)
{
    uint32_t builtin = window_class->function_id ^ USER_BUILTIN_CLASS_MASK;
    return window_class->function_id >= USER_BUILTIN_CLASS_MASK && builtin < USER_BUILTIN_CLASS_MASK &&
           builtin != USER_BUILTIN_DIALOG && builtin != USER_BUILTIN_MDICLIENT ?
           window_class->shared->info.window_extra : 0;
}

static RuntimeStatus create_user_window_locked(WindowingGuest *guest, const WindowingUserWindowRequest *request,
                                                WindowingClass *window_class, WindowingWindow *parent,
                                                WindowingWindow *owner, uint32_t system_window,
                                                WindowingUserWindowResult *out_result)
{
    WindowingCreateWindow create = {
        .thread_id = request->thread_id, .parent = parent ? parent->object.handle : 0,
        .visible = (request->style & WINDOWING_STYLE_VISIBLE) != 0,
        .bounds = system_window == USER_TOP_WINDOW ?
                  (WindowingRectangle){0, 0, WINDOWING_TOUCH_WIDTH, WINDOWING_TOUCH_HEIGHT} :
                  (WindowingRectangle){0}
    };
    WindowingWindow *window;
    RuntimeStatus status = windowing_create_window_locked(guest, &create, &window);
    if (status != RUNTIME_STATUS_OK)
        return status;

    uint32_t extra = window_class->shared->info.window_extra;
    SharedObject *object;
    status = allocate_object(guest->state, offsetof(SharedWindow, extra) + extra, &window->locator, &object);
    if (status == RUNTIME_STATUS_OK) {
        SharedWindow *shared = (SharedWindow *)object->data;
        shared->window_class = window_class->locator;
        shared->dpi_context = request->dpi_context ? request->dpi_context : USER_PER_MONITOR_DPI_CONTEXT;
        if (parent && parent->parent) {
            SharedObject *parent_object = session_object(guest->state->session, parent->locator);
            shared->dpi_context = ((SharedWindow *)parent_object->data)->dpi_context;
        }
        shared->function_id = window_class->function_id;
        shared->ansi = window_class->ansi;
        shared->dpi = request->dpi.numerator && request->dpi.denominator ? request->dpi :
                      (WindowingRatio){WINDOWING_DEFAULT_DPI, 1};
        shared->raw_dpi = request->raw_dpi.numerator && request->raw_dpi.denominator ? request->raw_dpi : shared->dpi;
        shared->private_size = class_private_size(window_class);
        shared->extra_size = extra;
        shared->instance = request->instance;
        shared->procedure = window_class->shared->info.procedure;
        end_update(object);
        window->style = request->style;
        window->extended_style = request->extended_style;
        window->system_window = system_window;
        window->user_owner = owner ? owner->user_handle : 0;
        status = publish_window(window);
    }
    if (status != RUNTIME_STATUS_OK) {
        windowing_destroy_window_tree(window);
        return status;
    }
    window->window_class = window_class;
    ++window_class->windows;
    *out_result = (WindowingUserWindowResult){window->user_handle, parent ? parent->user_handle : 0,
                                             window->user_owner, window_class->client_pointer};
    return RUNTIME_STATUS_OK;
}

static WindowingWindow *find_desktop_window(WindowingGuest *guest, WindowingDesktop *desktop, uint32_t kind)
{
    for (WindowingWindow *window = guest->windows; window; window = window->next)
        if (window->thread->desktop == desktop && window->system_window == kind)
            return window;
    return NULL;
}

static RuntimeStatus ensure_desktop_windows(WindowingGuest *guest, WindowingThread *thread, uint32_t *out_top,
                                            uint32_t *out_message)
{
    static const uint16_t message_name[] = u"Message";
    WindowingWindow *top = find_desktop_window(guest, thread->desktop, USER_TOP_WINDOW);
    WindowingWindow *message = find_desktop_window(guest, thread->desktop, USER_MESSAGE_WINDOW);
    WindowingUserWindowResult result;
    *out_top = top ? top->user_handle : 0;
    *out_message = message ? message->user_handle : 0;
    WindowingClass *window_class;
    WindowingUserWindowRequest request = {.thread_id = thread->thread_id, .style = WINDOWING_STYLE_VISIBLE};
    if (!top && (window_class = find_class(guest, USER_DESKTOP_ATOM, NULL, 0, 0))) {
        RuntimeStatus status = create_user_window_locked(guest, &request, window_class, NULL, NULL, USER_TOP_WINDOW,
                                                          &result);
        if (status != RUNTIME_STATUS_OK)
            return status;
        *out_top = result.handle;
    }
    if (!message && (window_class = find_class(guest, 0, message_name, sizeof(message_name) / 2 - 1, 0))) {
        request.style = 0;
        RuntimeStatus status = create_user_window_locked(guest, &request, window_class, NULL, NULL,
                                                          USER_MESSAGE_WINDOW, &result);
        if (status != RUNTIME_STATUS_OK)
            return status;
        *out_message = result.handle;
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_get_desktop_windows(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                            uint32_t *out_top, uint32_t *out_message)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        WindowingThread *thread;
        status = windowing_thread_get(guest, thread_id, &thread);
        if (status == RUNTIME_STATUS_OK)
            status = ensure_desktop_windows(guest, thread, out_top, out_message);
        windowing_unlock_state(guest->state);
    }
    return status;
}

static WindowingWindow *next_list_window(WindowingWindow *window, const WindowingWindow *parent, bool children)
{
    if (!children)
        return window->sibling;
    if (window->children)
        return window->children;
    while (!window->sibling) {
        window = window->parent;
        if (window == parent)
            return NULL;
    }
    return window->sibling;
}

static void append_list_window(const WindowingGuest *guest, const WindowingWindow *window, uint32_t thread_id,
                               void *handles, size_t capacity, size_t *count)
{
    if (!window->user_handle || window->object.guest != guest ||
        (thread_id && (window->system_window || window->thread->thread_id != thread_id)))
        return;
    if (*count < capacity)
        memcpy((unsigned char *)handles + *count * sizeof(window->user_handle),
               &window->user_handle, sizeof(window->user_handle));
    ++*count;
}

static RuntimeStatus list_user_windows_locked(WindowingGuest *guest, uint32_t caller_thread,
                                              const WindowingUserWindowList *request, void *handles,
                                              size_t capacity, size_t *count)
{
    WindowingWindow *window = lookup_user_window(guest, request->window);
    if (request->window && !window)
        return RUNTIME_STATUS_NOT_FOUND;
    WindowingThread *caller = windowing_thread_find(guest, caller_thread);
    WindowingDesktop *desktop = request->desktop ? windowing_lookup_handle(guest, request->desktop,
        WINDOWING_OBJECT_DESKTOP) : caller ? caller->desktop : guest->desktop;
    if (!desktop)
        return RUNTIME_STATUS_NOT_FOUND;
    if (request->desktop && request->children)
        return RUNTIME_STATUS_OK;

    bool descendants = !request->desktop && window && request->children;
    WindowingWindow *first = window;
    if (request->desktop || !window) {
        WindowingWindow *top = find_desktop_window(guest, desktop, USER_TOP_WINDOW);
        first = top ? top->children : desktop->roots;
    } else if (descendants) {
        first = window->children;
    } else if (window->system_window) {
        append_list_window(guest, window, request->thread_id, handles, capacity, count);
        first = window->system_window == USER_TOP_WINDOW ?
                find_desktop_window(guest, window->thread->desktop, USER_MESSAGE_WINDOW) : NULL;
        if (first)
            append_list_window(guest, first, request->thread_id, handles, capacity, count);
        return *count > capacity ? RUNTIME_STATUS_LIMIT_REACHED : RUNTIME_STATUS_OK;
    }
    for (WindowingWindow *entry = first; entry; entry = next_list_window(entry, window, descendants)) {
        if ((!request->desktop && window) || !entry->system_window)
            append_list_window(guest, entry, request->thread_id, handles, capacity, count);
    }
    return *count > capacity ? RUNTIME_STATUS_LIMIT_REACHED : RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_list_user_windows(RuntimeContext *context, GuestProcess *process, uint32_t caller_thread,
                                         const WindowingUserWindowList *request, void *handles, size_t capacity,
                                         size_t *out_count)
{
    if (!request || !out_count || (capacity && !handles))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_count = 0;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        status = list_user_windows_locked(guest, caller_thread, request, handles, capacity, out_count);
        windowing_unlock_state(guest->state);
    }
    return status;
}

static int32_t caret_coordinate(int64_t value)
{
    return value > INT32_MAX ? INT32_MAX : value < INT32_MIN ? INT32_MIN : (int32_t)value;
}

RuntimeStatus windowing_set_user_parent(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                       uint32_t parent_handle, uint32_t *old_parent, uint32_t *full_parent)
{
    if (!old_parent || !full_parent)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingWindow *window = lookup_user_window(guest, handle);
    WindowingWindow *parent = lookup_user_window(guest, parent_handle);
    if (!window || (parent_handle && !parent)) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        uint32_t original = window_user_handle(window->parent);
        status = windowing_reparent_locked(window, parent);
        if (status == RUNTIME_STATUS_OK) {
            *old_parent = original;
            *full_parent = window_user_handle(parent);
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_user_parents(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                     void *handles, size_t capacity, size_t *count)
{
    if (!count || (capacity && !handles))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *count = 0;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        WindowingWindow *window = lookup_user_window(guest, handle);
        for (WindowingWindow *parent = window ? window->parent : NULL; parent; parent = parent->parent)
            append_list_window(guest, parent, 0, handles, capacity, count);
        windowing_unlock_state(guest->state);
    }
    return status;
}

static void append_class_windows(WindowingGuest *guest, WindowingWindow *first, const WindowingClassWindows *request,
                                 void *handles, size_t capacity, size_t *count)
{
    for (WindowingWindow *window = first; window; window = window->sibling)
        if ((!request->atom && !request->units) ||
            (window->window_class && class_matches(window->window_class, request->atom, request->name, request->units)))
            append_list_window(guest, window, 0, handles, capacity, count);
}

RuntimeStatus windowing_class_windows(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                     const WindowingClassWindows *request, void *handles, size_t capacity, size_t *count)
{
    if (!request || !count || (capacity && !handles) || (request->units && !request->name))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *count = 0;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingThread *thread = windowing_thread_find(guest, thread_id);
    WindowingDesktop *desktop = thread ? thread->desktop : guest->desktop;
    WindowingWindow *parent = request->parent ? lookup_user_window(guest, request->parent) :
                              find_desktop_window(guest, desktop, USER_TOP_WINDOW);
    WindowingWindow *child = lookup_user_window(guest, request->child);
    if ((request->parent && !parent) || (request->child && !child)) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (!child || child->parent == parent) {
        WindowingWindow *first = child ? child->sibling : parent ? parent->children : NULL;
        append_class_windows(guest, first, request, handles, capacity, count);
        if (!request->parent && !child) {
            WindowingWindow *message = find_desktop_window(guest, desktop, USER_MESSAGE_WINDOW);
            if (message)
                append_class_windows(guest, message->children, request, handles, capacity, count);
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

static int64_t scale_client_origin(int64_t value, WindowingRatio dpi)
{
    if (!dpi.numerator)
        return value;
    int32_t denominator = WINDOWING_DEFAULT_DPI * dpi.denominator;
    int64_t scaled = value * dpi.numerator;
    return (scaled + (scaled < 0 ? -denominator / 2 : denominator / 2)) / denominator;
}

RuntimeStatus windowing_user_offset(RuntimeContext *context, GuestProcess *process, uint32_t from, uint32_t to,
                                    WindowingRatio dpi, int32_t *x, int32_t *y, bool *mirror)
{
    if (!x || !y || !mirror || (dpi.numerator && !dpi.denominator))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    const WindowingWindow *source = lookup_user_window(guest, from);
    const WindowingWindow *target = lookup_user_window(guest, to);
    if ((from && !source) || (to && !target)) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        bool source_rtl = source && (source->extended_style & USER_STYLE_LAYOUT_RTL);
        bool target_rtl = target && (target->extended_style & USER_STYLE_LAYOUT_RTL);
        int64_t horizontal = scale_client_origin(source ? (source_rtl ? source->client_bounds.right :
            source->client_bounds.left) : 0, dpi) - scale_client_origin(target ? (target_rtl ?
            target->client_bounds.right : target->client_bounds.left) : 0, dpi);
        int64_t vertical = scale_client_origin(source ? source->client_bounds.top : 0, dpi) -
                           scale_client_origin(target ? target->client_bounds.top : 0, dpi);
        *x = caret_coordinate(source_rtl ? -horizontal : horizontal);
        *y = caret_coordinate(vertical);
        *mirror = source_rtl != target_rtl;
    }
    windowing_unlock_state(guest->state);
    return status;
}

static WindowingRectangle relative_rectangle(WindowingRectangle rectangle, WindowingRectangle origin,
                                             WindowingRatio dpi, bool mirror)
{
    int64_t left = mirror ? (int64_t)origin.right - rectangle.right : (int64_t)rectangle.left - origin.left;
    int64_t right = mirror ? (int64_t)origin.right - rectangle.left : (int64_t)rectangle.right - origin.left;
    return (WindowingRectangle){
        caret_coordinate(scale_client_origin(left, dpi)),
        caret_coordinate(scale_client_origin((int64_t)rectangle.top - origin.top, dpi)),
        caret_coordinate(scale_client_origin(right, dpi)),
        caret_coordinate(scale_client_origin((int64_t)rectangle.bottom - origin.top, dpi))
    };
}

RuntimeStatus windowing_user_rectangles(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                       WindowingCoordinates coordinates, WindowingRatio dpi,
                                       WindowingUserRectangles *out)
{
    if (!out || coordinates < WINDOWING_COORDINATES_CLIENT || coordinates > WINDOWING_COORDINATES_SCREEN ||
        (dpi.numerator && !dpi.denominator))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    const WindowingWindow *window = lookup_user_window(guest, handle);
    if (!window) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        const WindowingWindow *reference = coordinates == WINDOWING_COORDINATES_PARENT ? window->parent :
            coordinates == WINDOWING_COORDINATES_SCREEN ? NULL : window;
        WindowingRectangle origin = !reference ? (WindowingRectangle){0} :
            coordinates == WINDOWING_COORDINATES_WINDOW ? reference->bounds : reference->client_bounds;
        bool mirror = reference && (reference->extended_style & USER_STYLE_LAYOUT_RTL);
        *out = (WindowingUserRectangles){
            relative_rectangle(window->bounds, origin, dpi, mirror),
            relative_rectangle(window->client_bounds, origin, dpi, mirror),
            relative_rectangle(window->visible_bounds, origin, dpi, mirror)
        };
    }
    windowing_unlock_state(guest->state);
    return status;
}

static void publish_input_windows(WindowingThread *thread)
{
    if (!thread->input_locator.id)
        return;
    SharedObject *object = session_object(thread->guest->state->session, thread->input_locator);
    SharedInput *shared = (SharedInput *)object->data;
    begin_update(object);
    copy_input_windows(shared, thread);
    end_update(object);
}

RuntimeStatus windowing_set_caret_window(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                         uint32_t handle, int32_t width, int32_t height, WindowingCaret *previous)
{
    if (!previous)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingWindow *window = lookup_user_window(guest, handle);
    WindowingThread *thread;
    status = windowing_thread_get(guest, thread_id, &thread);
    if (status == RUNTIME_STATUS_OK && handle && (!window || window->thread != thread))
        status = RUNTIME_STATUS_PERMISSION_DENIED;
    if (status == RUNTIME_STATUS_OK) {
        *previous = thread->caret;
        uint32_t new_handle = window ? window->user_handle : 0;
        if (!new_handle || thread->caret.window != new_handle)
            thread->caret.bounds = (WindowingRectangle){0};
        thread->caret.window = new_handle;
        thread->caret.bounds.right = caret_coordinate((int64_t)thread->caret.bounds.left + width);
        thread->caret.bounds.bottom = caret_coordinate((int64_t)thread->caret.bounds.top + height);
        thread->caret.hide_count = 1;
        thread->caret.visible = false;
        publish_input_windows(thread);
    }
    windowing_unlock_state(guest->state);
    return status;
}

static void change_caret(WindowingThread *thread, const WindowingCaretChange *change)
{
    WindowingCaret *caret = &thread->caret;
    bool moved = change->x != caret->bounds.left || change->y != caret->bounds.top;
    if (change->move) {
        caret->bounds.right = caret_coordinate((int64_t)caret->bounds.right + change->x - caret->bounds.left);
        caret->bounds.bottom = caret_coordinate((int64_t)caret->bounds.bottom + change->y - caret->bounds.top);
        caret->bounds.left = change->x;
        caret->bounds.top = change->y;
        publish_input_windows(thread);
    }
    if (change->change_hide) {
        int64_t hidden = (int64_t)caret->hide_count + change->hide_delta;
        caret->hide_count = hidden < 0 ? 0 : caret_coordinate(hidden);
    }
    if (!change->change_state)
        return;
    switch (change->state) {
    case WINDOWING_CARET_OFF: caret->visible = false; break;
    case WINDOWING_CARET_ON: caret->visible = true; break;
    case WINDOWING_CARET_TOGGLE: caret->visible = !caret->visible; break;
    case WINDOWING_CARET_ON_IF_MOVED: caret->visible |= moved; break;
    }
}

RuntimeStatus windowing_set_caret_info(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                      const WindowingCaretChange *change, WindowingCaret *previous)
{
    if (!change || !previous)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingThread *thread;
    status = windowing_thread_get(guest, thread_id, &thread);
    if (status == RUNTIME_STATUS_OK) {
        *previous = thread->caret;
        WindowingWindow *window = lookup_user_window(guest, change->window);
        if (change->window && (!window || window->user_handle != thread->caret.window))
            status = RUNTIME_STATUS_PERMISSION_DENIED;
        else
            change_caret(thread, change);
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_set_foreground_window(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                              uint32_t handle, bool internal, WindowingForegroundChange *out_change)
{
    if (!out_change)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingThread *caller;
    status = windowing_thread_get(guest, thread_id, &caller);
    WindowingWindow *window = lookup_user_window(guest, handle);
    if (status == RUNTIME_STATUS_OK && (!window || window->thread->desktop != caller->desktop ||
        (window->style & (USER_STYLE_POPUP | USER_STYLE_CHILD)) == USER_STYLE_CHILD))
        status = RUNTIME_STATUS_NOT_FOUND;
    if (status == RUNTIME_STATUS_OK) {
        WindowingWindow *previous = caller->desktop->foreground;
        WindowingWindow *next = internal || !window->system_window ? window : NULL;
        uint32_t previous_active = previous ? window_user_handle(previous->thread->active) : 0;
        *out_change = (WindowingForegroundChange){previous_active,
            previous_active && previous->thread != caller, !next || next->thread != caller};
        caller->desktop->foreground = next;
        if (previous)
            publish_input_windows(previous->thread);
        if (next && (!previous || next->thread != previous->thread))
            publish_input_windows(next->thread);
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_set_capture_window(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                           uint32_t handle, bool menu, bool move_size, WindowingCaptureChange *change)
{
    if (!change)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingThread *caller;
    status = windowing_thread_get(guest, thread_id, &caller);
    WindowingWindow *window = lookup_user_window(guest, handle);
    if (status == RUNTIME_STATUS_OK && handle && !window)
        status = RUNTIME_STATUS_NOT_FOUND;
    if (status == RUNTIME_STATUS_OK && ((window && window->thread != caller) || (caller->capture_menu && !menu)))
        status = RUNTIME_STATUS_PERMISSION_DENIED;
    if (status == RUNTIME_STATUS_OK) {
        *change = (WindowingCaptureChange){caller->capture ? caller->capture->user_handle : 0,
                                           window ? window->user_handle : 0};
        caller->capture = window;
        caller->capture_menu = window && menu;
        caller->capture_move_size = window && move_size;
        publish_input_windows(caller);
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_set_input_window(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                         uint32_t handle, bool active, uint32_t *previous)
{
    if (!previous)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingThread *caller;
    status = windowing_thread_get(guest, thread_id, &caller);
    WindowingWindow *window = lookup_user_window(guest, handle);
    if (status == RUNTIME_STATUS_OK && handle && !window)
        status = RUNTIME_STATUS_NOT_FOUND;
    if (status == RUNTIME_STATUS_OK && window && window->thread != caller)
        status = RUNTIME_STATUS_PERMISSION_DENIED;
    if (status == RUNTIME_STATUS_OK && active && window &&
        (window->style & (USER_STYLE_POPUP | USER_STYLE_CHILD)) == USER_STYLE_CHILD)
        status = RUNTIME_STATUS_NOT_FOUND;
    if (status == RUNTIME_STATUS_OK) {
        WindowingWindow **slot = active ? &caller->active : &caller->focus;
        *previous = window_user_handle(*slot);
        *slot = window;
        publish_input_windows(caller);
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_create_user_window(RuntimeContext *context, GuestProcess *process,
                                           const WindowingUserWindowRequest *request,
                                           WindowingUserWindowResult *out_result)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingClass *window_class = find_class(guest, request->atom, request->class_name, request->class_name_units,
                                              request->class_instance);
    WindowingThread *thread;
    status = window_class ? windowing_thread_get(guest, request->thread_id, &thread) : RUNTIME_STATUS_NOT_FOUND;
    uint32_t parent_handle = request->parent;
    if (status == RUNTIME_STATUS_OK && !parent_handle) {
        uint32_t message;
        status = ensure_desktop_windows(guest, thread, &parent_handle, &message);
    }
    if (status == RUNTIME_STATUS_OK) {
        WindowingWindow *parent = lookup_user_window(guest, parent_handle);
        WindowingWindow *owner = lookup_user_window(guest, request->owner);
        if ((parent_handle && !parent) || (request->owner && (!owner || owner->thread->desktop != thread->desktop)))
            status = RUNTIME_STATUS_NOT_FOUND;
        else
            status = create_user_window_locked(guest, request, window_class, parent, owner, 0, out_result);
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_user_lookup(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                    WindowingHandle *out_window)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        WindowingWindow *window = lookup_user_window(guest, handle);
        if (window)
            *out_window = window->object.handle;
        else
            status = RUNTIME_STATUS_NOT_FOUND;
        windowing_unlock_state(guest->state);
    }
    return status;
}

RuntimeStatus windowing_user_export(RuntimeContext *context, GuestProcess *process, WindowingHandle handle,
                                    uint32_t *out_handle)
{
    *out_handle = 0;
    if (!handle)
        return RUNTIME_STATUS_OK;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        WindowingWindow *window = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_WINDOW);
        if (window && window->user_handle)
            *out_handle = window->user_handle;
        else
            status = RUNTIME_STATUS_NOT_FOUND;
        windowing_unlock_state(guest->state);
    }
    return status;
}

static RuntimeStatus exchange_extra_value(unsigned char *extra, uint32_t length, uint32_t protected_size,
                                         const WindowingUserValue *request, uint64_t *old_value)
{
    if (request->offset < 0 || !request->size || request->size > sizeof(request->value) ||
        (uint32_t)request->offset > length || request->size > length - (uint32_t)request->offset ||
        (request->set && !request->internal && (uint32_t)request->offset < protected_size))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *old_value = 0;
    memcpy(old_value, extra + request->offset, request->size);
    if (request->set)
        memcpy(extra + request->offset, &request->value, request->size);
    return RUNTIME_STATUS_OK;
}

static void exchange_long(uint64_t *value, const WindowingUserValue *request, uint64_t *old_value)
{
    *old_value = *value;
    if (request->set)
        *value = request->value;
}

static void exchange_word(uint32_t *value, const WindowingUserValue *request, uint64_t *old_value)
{
    *old_value = *value;
    if (request->set)
        *value = (uint32_t)request->value;
}

static RuntimeStatus exchange_class_value(WindowingClass *window_class, const WindowingUserValue *request,
                                          uint64_t *old_value)
{
    SharedClass *shared = window_class->shared;
    WindowingClassInfo *info = &shared->info;
    switch (request->offset) {
    case USER_GCL_STYLE: exchange_word(&info->style, request, old_value); break;
    case USER_GCL_WINDOW_EXTRA:
        if (request->set && request->value > USER_CLASS_EXTRA_LIMIT)
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        exchange_word(&info->window_extra, request, old_value);
        break;
    case USER_GCL_CLASS_EXTRA:
    case USER_GCL_ATOM:
        if (request->set)
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        *old_value = request->offset == USER_GCL_ATOM ? info->atom : info->class_extra;
        break;
    case USER_GCL_INSTANCE: exchange_long(&info->instance, request, old_value); break;
    case USER_GCL_PROCEDURE:
        exchange_long(&info->procedure, request, old_value);
        if (request->set)
            window_class->ansi = request->ansi;
        break;
    case USER_GCL_CURSOR: exchange_word(&info->cursor, request, old_value); break;
    case USER_GCL_BACKGROUND: exchange_word(&info->background, request, old_value); break;
    case USER_GCL_ICON: exchange_word(&info->icon, request, old_value); break;
    case USER_GCL_SMALL_ICON: exchange_word(&info->small_icon, request, old_value); break;
    case USER_GCL_MENU_NAME: exchange_long(&info->menu_name, request, old_value); break;
    default: return exchange_extra_value(shared->extra, info->class_extra, 0, request, old_value);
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
        SharedObject *object = session_object(guest->state->session, window->window_class->locator);
        if (request->set)
            begin_update(object);
        status = exchange_class_value(window->window_class, request, old_value);
        if (request->set)
            end_update(object);
    } else {
        status = RUNTIME_STATUS_NOT_FOUND;
    }
    windowing_unlock_state(guest->state);
    return status;
}

static void reset_layered_attributes(WindowingWindow *window)
{
    if (!(window->extended_style & WINDOWING_STYLE_LAYERED)) {
        window->layered = (WindowingLayeredAttributes){0};
        window->has_layered_attributes = false;
    }
}

static RuntimeStatus exchange_window_value(WindowingWindow *window, SharedWindow *shared,
                                           const WindowingUserValue *request, uint64_t *old_value)
{
    switch (request->offset) {
    case USER_GWL_STYLE:
        exchange_word(&window->style, request, old_value);
        if (request->set)
            return windowing_change_visibility(window, (window->style & WINDOWING_STYLE_VISIBLE) != 0);
        break;
    case USER_GWL_EXTENDED_STYLE:
        exchange_word(&window->extended_style, request, old_value);
        if (request->set)
            reset_layered_attributes(window);
        break;
    case USER_GWLP_ID: exchange_long(&shared->id, request, old_value); break;
    case USER_GWLP_INSTANCE: exchange_long(&shared->instance, request, old_value); break;
    case USER_GWLP_PROCEDURE:
        exchange_long(&shared->procedure, request, old_value);
        if (request->set) {
            shared->procedure = request->value ? request->value : window->window_class->shared->info.procedure;
            shared->ansi = request->value ? request->ansi : window->window_class->ansi;
        }
        break;
    case USER_GWLP_USER_DATA: exchange_long(&shared->user_data, request, old_value); break;
    default: return exchange_extra_value(shared->extra, shared->extra_size, shared->private_size, request, old_value);
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_user_window_value(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                          const WindowingUserValue *request, uint64_t *old_value, bool *old_ansi)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingWindow *window = lookup_user_window(guest, handle);
    if (window) {
        SharedObject *object = session_object(guest->state->session, window->locator);
        SharedWindow *shared = (SharedWindow *)object->data;
        *old_ansi = shared->ansi != 0;
        if (request->set)
            begin_update(object);
        status = exchange_window_value(window, shared, request, old_value);
        if (request->set)
            end_update(object);
    } else {
        status = RUNTIME_STATUS_NOT_FOUND;
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_user_window_styles(RuntimeContext *context, GuestProcess *process, WindowingHandle handle,
                                           bool set, uint32_t *style, uint32_t *extended_style)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingWindow *window = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_WINDOW);
    if (!window) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (set) {
        window->style = *style;
        window->extended_style = *extended_style;
        reset_layered_attributes(window);
        status = windowing_change_visibility(window, (window->style & WINDOWING_STYLE_VISIBLE) != 0);
    } else {
        *style = (window->style & ~WINDOWING_STYLE_VISIBLE) | (window->visible ? WINDOWING_STYLE_VISIBLE : 0);
        *extended_style = window->extended_style;
    }
    windowing_unlock_state(guest->state);
    return status;
}

static RuntimeStatus window_property(WindowingWindow *window, WindowingPropertyOperation operation, uint32_t atom,
                                     const uint16_t *name, size_t units, uint64_t value, uint64_t *out_value)
{
    WindowingProperty **link = &window->properties;
    while (*link && !(atom ? (*link)->atom == atom :
          (*link)->units == units && class_names_equal((*link)->name, name, units)))
        link = &(*link)->next;
    if (*link) {
        *out_value = (*link)->value;
        if (operation == WINDOWING_SET_PROPERTY) {
            (*link)->value = value;
        } else if (operation == WINDOWING_REMOVE_PROPERTY) {
            WindowingProperty *property = *link;
            *link = property->next;
            free(property);
        }
    } else if (operation == WINDOWING_SET_PROPERTY) {
        WindowingProperty *property = malloc(sizeof(*property) + units * sizeof(*name));
        if (!property)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        *property = (WindowingProperty){.value = value, .atom = atom, .units = units};
        if (units)
            memcpy(property->name, name, units * sizeof(*name));
        *link = property;
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_user_window_property(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                             WindowingPropertyOperation operation, uint32_t atom,
                                             const uint16_t *name, size_t units, uint64_t value, uint64_t *out_value)
{
    if ((!atom && !units) || atom > UINT16_MAX || units > WINDOWING_CLASS_NAME_LIMIT || (units && !name) || !out_value)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        *out_value = 0;
        WindowingWindow *window = lookup_user_window(guest, handle);
        status = window ? window_property(window, operation, atom, name, units, value, out_value) :
                          RUNTIME_STATUS_NOT_FOUND;
        windowing_unlock_state(guest->state);
    }
    return status;
}

static void *copy_window_data(const void *source, size_t count, size_t element_size)
{
    if (!count)
        return NULL;
    void *copy = malloc(count * element_size);
    if (copy)
        memcpy(copy, source, count * element_size);
    return copy;
}

RuntimeStatus windowing_user_set_window_text(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                             const uint16_t *text, size_t units)
{
    if ((units && !text) || units > UINT16_MAX)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    uint16_t *copy = copy_window_data(text, units, sizeof(*text));
    if (units && !copy)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        WindowingWindow *window = lookup_user_window(guest, handle);
        if (window) {
            free(window->title);
            window->title = copy;
            window->title_units = units;
            copy = NULL;
        } else {
            status = RUNTIME_STATUS_NOT_FOUND;
        }
        windowing_unlock_state(guest->state);
    }
    free(copy);
    return status;
}

RuntimeStatus windowing_user_get_window_text(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                             void *text, size_t capacity, size_t *written, size_t *total)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        WindowingWindow *window = lookup_user_window(guest, handle);
        if (window) {
            *total = window->title_units * sizeof(*window->title);
            capacity -= capacity % sizeof(*window->title);
            *written = *total < capacity ? *total : capacity;
            if (*written)
                memcpy(text, window->title, *written);
        } else {
            status = RUNTIME_STATUS_NOT_FOUND;
        }
        windowing_unlock_state(guest->state);
    }
    return status;
}

RuntimeStatus windowing_user_set_window_region(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                               const WindowingRectangle *rectangles, size_t count)
{
    if ((count && !rectangles) || count > UINT16_MAX)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingRectangle *copy = copy_window_data(rectangles, count, sizeof(*rectangles));
    if (count && !copy)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        WindowingWindow *window = lookup_user_window(guest, handle);
        if (window) {
            free(window->region);
            window->region = copy;
            window->region_count = count;
            copy = NULL;
        } else {
            status = RUNTIME_STATUS_NOT_FOUND;
        }
        windowing_unlock_state(guest->state);
    }
    free(copy);
    return status;
}

RuntimeStatus windowing_user_get_window_region(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                               bool surface, WindowingRectangle *visible, void *rectangles,
                                               size_t capacity, size_t *total)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        WindowingWindow *window = lookup_user_window(guest, handle);
        if (window) {
            *visible = window->visible_bounds;
            const WindowingRectangle *region = surface ? visible : window->region;
            size_t count = surface ? windowing_window_visible(window) : window->region_count;
            *total = count * sizeof(*region);
            if (*total > capacity)
                status = RUNTIME_STATUS_LIMIT_REACHED;
            else if (*total)
                memcpy(rectangles, region, *total);
        } else {
            status = RUNTIME_STATUS_NOT_FOUND;
        }
        windowing_unlock_state(guest->state);
    }
    return status;
}
