#include "user_session_internal.h"

enum {
    USER_STYLE_CHILD = 0x40000000,
    KEY_DOWN = 0x80,
    KEY_PRESSED_SINCE = 0x40,
    KEY_TOGGLED = 0x01,
    KEYS_PER_WORD = 64
};

#define USER_STYLE_POPUP UINT32_C(0x80000000)

typedef struct SharedDesktop {
    uint32_t flags;
    int32_t cursor_x, cursor_y;
    uint32_t cursor_changed;
    WindowingRectangle cursor_clip;
    uint8_t keys[WINDOWING_KEY_COUNT];
    uint64_t monitor_serial, key_serial;
} SharedDesktop;

typedef struct SharedQueue {
    int64_t access_time;
    uint32_t wake_mask, wake_bits, changed_mask, changed_bits, internal_bits;
    int32_t hooks[WINDOWING_HOOK_KIND_COUNT];
} SharedQueue;

typedef struct SharedInput {
    uint32_t foreground, active, focus, capture, menu_owner, move_size, caret;
    WindowingRectangle caret_bounds;
    uint32_t cursor;
    int32_t cursor_count;
    uint8_t keys[WINDOWING_KEY_COUNT];
    int32_t key_lock;
    uint64_t key_serial;
} SharedInput;

_Static_assert(sizeof(SharedDesktop) == 304 && sizeof(SharedInput) == 320 && sizeof(SharedQueue) == 96,
               "shared desktop, input and queue");

static void set_desktop_key_byte(WindowingDesktop *desktop, uint8_t key, uint8_t state)
{
    desktop->keys[key] = state;
    uint64_t *word = &desktop->input.keys_down[key / KEYS_PER_WORD];
    uint64_t mask = UINT64_C(1) << (key % KEYS_PER_WORD);
    *word = (state & KEY_DOWN) ? *word | mask : *word & ~mask;
}

void windowing_set_desktop_key(WindowingDesktop *desktop, uint8_t key, bool down)
{
    uint8_t previous = desktop->keys[key], state = previous;
    if (down) {
        if (!(state & KEY_DOWN))
            state ^= KEY_TOGGLED;
        state |= KEY_DOWN | KEY_PRESSED_SINCE;
    } else {
        state &= (uint8_t)~KEY_DOWN;
    }
    if (state != previous) {
        set_desktop_key_byte(desktop, key, state);
        ++desktop->key_serial;
    }
}

struct WindowingInputEdge {
    WindowingInputEdge *next;
    uint32_t thread_from;
    uint32_t thread_to;
};

static WindowingThread *find_thread_in_state(WindowingState *state, uint32_t thread_id)
{
    for (WindowingGuest *owner = state->guests; owner; owner = owner->next) {
        WindowingThread *thread = windowing_thread_find(owner, thread_id);
        if (thread)
            return thread;
    }
    return NULL;
}

WindowingThread *windowing_resolve_input_thread(WindowingThread *thread)
{
    unsigned int guard = 0;
    while (thread && thread->attached_input && guard++ < 64)
        thread = thread->attached_input;
    return thread;
}

static void copy_input_windows(SharedInput *shared, const WindowingThread *thread)
{
    WindowingWindow *foreground = thread->desktop->foreground;
    shared->foreground = foreground && windowing_resolve_input_thread(foreground->thread) == thread;
    shared->active = windowing_user_handle_of(thread->active);
    shared->focus = windowing_user_handle_of(thread->focus);
    shared->capture = windowing_user_handle_of(thread->capture);
    shared->menu_owner = thread->capture_menu ? shared->capture : 0;
    shared->move_size = thread->capture_move_size ? shared->capture : 0;
    shared->caret = thread->caret.window;
    shared->caret_bounds = thread->caret.bounds;
    shared->cursor = thread->cursor_handle;
    shared->cursor_count = thread->cursor_count;
}

static void publish_desktop_input(WindowingDesktop *desktop)
{
    if (desktop->owns_locator) {
        SharedObject *object = windowing_user_session_object_locked(desktop->object.state->session, desktop->locator);
        SharedDesktop *shared = (SharedDesktop *)object->data;
        windowing_user_begin_update_locked(object);
        shared->cursor_x = desktop->input.mouse_x;
        shared->cursor_y = desktop->input.mouse_y;
        shared->cursor_changed = desktop->cursor_changed;
        shared->cursor_clip = desktop->cursor_clip;
        if (shared->key_serial != desktop->key_serial) {
            memcpy(shared->keys, desktop->keys, sizeof(shared->keys));
            shared->key_serial = desktop->key_serial;
        }
        windowing_user_end_update_locked(object);
    }
}

static void sync_input_keys(WindowingThread *thread, SharedInput *shared)
{
    WindowingDesktop *desktop = thread->desktop;
    if (thread->key_state_desktop != desktop) {
        memcpy(shared->keys, desktop->keys, sizeof(shared->keys));
        memcpy(thread->desktop_keys, desktop->keys, sizeof(thread->desktop_keys));
        thread->key_state_desktop = desktop;
    } else if (shared->key_serial != desktop->key_serial) {
        for (size_t key = 0; key < sizeof(shared->keys); ++key) {
            if (thread->desktop_keys[key] != desktop->keys[key])
                shared->keys[key] = thread->desktop_keys[key] = desktop->keys[key];
        }
    }
    shared->key_serial = desktop->key_serial;
}

static void publish_thread_input(WindowingThread *thread)
{
    if (thread->input_locator.id) {
        SharedObject *object = windowing_user_session_object_locked(thread->guest->state->session, thread->input_locator);
        SharedInput *shared = (SharedInput *)object->data;
        windowing_user_begin_update_locked(object);
        sync_input_keys(thread, shared);
        copy_input_windows(shared, thread);
        windowing_user_end_update_locked(object);
    }
}

void windowing_update_shared_input(WindowingThread *thread)
{
    publish_desktop_input(thread->desktop);
    publish_thread_input(windowing_resolve_input_thread(thread));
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
        status = windowing_user_allocate_object_locked(guest->state, sizeof(SharedDesktop), &desktop->locator, &object);
        if (status == RUNTIME_STATUS_OK) {
            SharedDesktop *shared = (SharedDesktop *)object->data;
            shared->flags = desktop->flags;
            shared->cursor_clip = desktop->cursor_clip;
            shared->cursor_x = desktop->input.mouse_x;
            shared->cursor_y = desktop->input.mouse_y;
            shared->cursor_changed = desktop->cursor_changed;
            memcpy(shared->keys, desktop->keys, sizeof(shared->keys));
            shared->key_serial = desktop->key_serial;
            shared->monitor_serial = desktop->station->monitor_revision;
            windowing_user_end_update_locked(object);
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
    SharedObject *object = windowing_user_session_object_locked(thread->guest->state->session, thread->queue_locator);
    SharedQueue *queue = (SharedQueue *)object->data;
    if (queue->wake_mask == thread->wake_mask && queue->wake_bits == thread->wake_bits &&
        queue->changed_mask == thread->changed_mask && queue->changed_bits == thread->changed_bits)
        return;
    windowing_user_begin_update_locked(object);
    queue->wake_mask = thread->wake_mask;
    queue->wake_bits = thread->wake_bits;
    queue->changed_mask = thread->changed_mask;
    queue->changed_bits = thread->changed_bits;
    windowing_user_end_update_locked(object);
}

void windowing_update_shared_hooks(WindowingThread *thread)
{
    if (!thread->queue_locator.id)
        return;
    int32_t counts[WINDOWING_HOOK_KIND_COUNT] = {0};
    for (const WindowingHookEntry *entry = thread->guest->hooks; entry; entry = entry->next) {
        if (entry->hook.callback && entry->desktop == thread->desktop && (!entry->target || entry->target == thread))
            ++counts[entry->hook.type + 1];
    }
    SharedObject *object = windowing_user_session_object_locked(thread->guest->state->session, thread->queue_locator);
    SharedQueue *queue = (SharedQueue *)object->data;
    if (memcmp(queue->hooks, counts, sizeof(counts))) {
        windowing_user_begin_update_locked(object);
        memcpy(queue->hooks, counts, sizeof(counts));
        windowing_user_end_update_locked(object);
    }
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
        SharedObject *object = windowing_user_session_object_locked(station->object.state->session, desktop->locator);
        SharedDesktop *shared = (SharedDesktop *)object->data;
        windowing_user_begin_update_locked(object);
        shared->monitor_serial = station->monitor_revision;
        windowing_user_end_update_locked(object);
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

static RuntimeStatus ensure_input_locator(WindowingThread *thread)
{
    if (thread->input_locator.id)
        return RUNTIME_STATUS_OK;
    WindowingState *state = thread->guest->state;
    SharedObject *object;
    if (thread->input_locator.offset) {
        object = windowing_user_session_object_locked(state->session, thread->input_locator);
        windowing_user_begin_update_locked(object);
        thread->input_locator.id = ++state->session->next_id;
        object->id = thread->input_locator.id;
        memset(object->data, 0, sizeof(SharedInput));
    } else {
        RuntimeStatus status = windowing_user_allocate_object_locked(state, sizeof(SharedInput),
                                                                     &thread->input_locator, &object);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    SharedInput *shared = (SharedInput *)object->data;
    sync_input_keys(thread, shared);
    copy_input_windows(shared, thread);
    windowing_user_end_update_locked(object);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_queue_locator(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                      WindowingDesktopLocator *out_locator)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingThread *thread;
    status = windowing_thread_get(guest, thread_id, &thread);
    if (status == RUNTIME_STATUS_OK && !thread->queue_locator.id) {
        SharedObject *object;
        status = windowing_user_allocate_object_locked(guest->state, sizeof(SharedQueue), &thread->queue_locator,
                                                       &object);
        if (status == RUNTIME_STATUS_OK) {
            windowing_user_end_update_locked(object);
            windowing_update_shared_queue(thread);
            windowing_update_shared_hooks(thread);
        }
    }
    if (status == RUNTIME_STATUS_OK)
        *out_locator = thread->queue_locator;
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_input_locator(RuntimeContext *context, GuestProcess *process, uint32_t caller_id,
                                      uint32_t thread_id,
                                      WindowingDesktopLocator *out_locator)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingThread *thread = NULL;
    *out_locator = (WindowingDesktopLocator){0};
    if (!thread_id) {
        WindowingThread *caller = windowing_thread_find(guest, caller_id);
        WindowingWindow *foreground = (caller ? caller->desktop : guest->desktop)->foreground;
        if (foreground)
            thread = foreground->thread;
    } else if (thread_id == caller_id) {
        status = windowing_thread_get(guest, thread_id, &thread);
    } else {
        for (WindowingGuest *owner = guest->state->guests; owner && !thread; owner = owner->next)
            thread = windowing_thread_find(owner, thread_id);
    }
    if (status == RUNTIME_STATUS_OK && thread) {
        WindowingThread *input = windowing_resolve_input_thread(thread);
        status = ensure_input_locator(input);
        if (status == RUNTIME_STATUS_OK)
            *out_locator = input->input_locator;
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_get_key_state(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                      uint8_t key, bool async, uint8_t *state)
{
    if (!state)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingThread *thread;
    status = windowing_thread_get(guest, thread_id, &thread);
    if (status == RUNTIME_STATUS_OK && async) {
        WindowingDesktop *desktop = thread->desktop;
        *state = desktop->keys[key];
        if (*state & KEY_PRESSED_SINCE) {
            desktop->keys[key] &= (uint8_t)~KEY_PRESSED_SINCE;
            ++desktop->key_serial;
            windowing_update_shared_input(thread);
        }
    } else if (status == RUNTIME_STATUS_OK) {
        WindowingThread *input = windowing_resolve_input_thread(thread);
        status = ensure_input_locator(input);
        if (status == RUNTIME_STATUS_OK) {
            publish_thread_input(input);
            SharedObject *object = windowing_user_session_object_locked(guest->state->session, input->input_locator);
            *state = ((SharedInput *)object->data)->keys[key];
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_set_key_state(RuntimeContext *context, GuestProcess *process, uint32_t thread_id, bool async,
                                      const void *keys, size_t size)
{
    if (size && !keys)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingThread *thread;
    status = windowing_thread_get(guest, thread_id, &thread);
    WindowingThread *input = status == RUNTIME_STATUS_OK ? windowing_resolve_input_thread(thread) : NULL;
    if (status == RUNTIME_STATUS_OK && size && (status = ensure_input_locator(input)) == RUNTIME_STATUS_OK) {
        WindowingDesktop *desktop = thread->desktop;
        if (size > sizeof(desktop->keys))
            size = sizeof(desktop->keys);
        if (async) {
            for (size_t key = 0; key < size; ++key)
                set_desktop_key_byte(desktop, (uint8_t)key, ((const uint8_t *)keys)[key]);
            ++desktop->key_serial;
            publish_desktop_input(desktop);
        }
        SharedObject *object = windowing_user_session_object_locked(guest->state->session, input->input_locator);
        SharedInput *shared = (SharedInput *)object->data;
        windowing_user_begin_update_locked(object);
        sync_input_keys(input, shared);
        memcpy(shared->keys, keys, size);
        windowing_user_end_update_locked(object);
    }
    windowing_unlock_state(guest->state);
    return status;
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
                SharedObject *object = windowing_user_session_object_locked(guest->state->session, desktop_object->locator);
                windowing_user_begin_update_locked(object);
                ((SharedDesktop *)object->data)->flags = flags;
                windowing_user_end_update_locked(object);
            }
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

static void publish_input_windows(WindowingThread *thread)
{
    if (!thread->input_locator.id)
        return;
    SharedObject *object = windowing_user_session_object_locked(thread->guest->state->session, thread->input_locator);
    SharedInput *shared = (SharedInput *)object->data;
    windowing_user_begin_update_locked(object);
    copy_input_windows(shared, thread);
    windowing_user_end_update_locked(object);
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
    WindowingThread *input = status == RUNTIME_STATUS_OK ? windowing_resolve_input_thread(thread) : NULL;
    if (status == RUNTIME_STATUS_OK && handle &&
        (!window || windowing_resolve_input_thread(window->thread) != input))
        status = RUNTIME_STATUS_PERMISSION_DENIED;
    if (status == RUNTIME_STATUS_OK) {
        *previous = input->caret;
        uint32_t new_handle = window ? window->user_handle : 0;
        if (!new_handle || input->caret.window != new_handle)
            input->caret.bounds = (WindowingRectangle){0};
        input->caret.window = new_handle;
        input->caret.bounds.right = windowing_user_clamp_coordinate((int64_t)input->caret.bounds.left + width);
        input->caret.bounds.bottom = windowing_user_clamp_coordinate((int64_t)input->caret.bounds.top + height);
        input->caret.hide_count = 1;
        input->caret.visible = false;
        publish_input_windows(input);
    }
    windowing_unlock_state(guest->state);
    return status;
}

static void change_caret(WindowingThread *thread, const WindowingCaretChange *change)
{
    WindowingCaret *caret = &thread->caret;
    bool moved = change->x != caret->bounds.left || change->y != caret->bounds.top;
    if (change->move) {
        caret->bounds.right = windowing_user_clamp_coordinate((int64_t)caret->bounds.right + change->x - caret->bounds.left);
        caret->bounds.bottom = windowing_user_clamp_coordinate((int64_t)caret->bounds.bottom + change->y - caret->bounds.top);
        caret->bounds.left = change->x;
        caret->bounds.top = change->y;
        publish_input_windows(thread);
    }
    if (change->change_hide) {
        int64_t hidden = (int64_t)caret->hide_count + change->hide_delta;
        caret->hide_count = hidden < 0 ? 0 : windowing_user_clamp_coordinate(hidden);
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
        WindowingThread *input = windowing_resolve_input_thread(thread);
        *previous = input->caret;
        WindowingWindow *window = lookup_user_window(guest, change->window);
        if (change->window && (!window || window->user_handle != input->caret.window))
            status = RUNTIME_STATUS_PERMISSION_DENIED;
        else
            change_caret(input, change);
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
        WindowingThread *caller_input = windowing_resolve_input_thread(caller);
        WindowingWindow *previous = caller->desktop->foreground;
        WindowingWindow *next = internal || !window->system_window ? window : NULL;
        WindowingThread *previous_input = previous ? windowing_resolve_input_thread(previous->thread) : NULL;
        WindowingThread *next_input = next ? windowing_resolve_input_thread(next->thread) : NULL;
        uint32_t previous_active = previous_input ? windowing_user_handle_of(previous_input->active) : 0;
        *out_change = (WindowingForegroundChange){previous_active,
            previous_active && previous_input != caller_input, !next_input || next_input != caller_input};
        caller->desktop->foreground = next;
        if (previous_input)
            publish_input_windows(previous_input);
        if (next_input && next_input != previous_input)
            publish_input_windows(next_input);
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
    WindowingThread *input = status == RUNTIME_STATUS_OK ? windowing_resolve_input_thread(caller) : NULL;
    WindowingWindow *window = lookup_user_window(guest, handle);
    if (status == RUNTIME_STATUS_OK && handle && !window)
        status = RUNTIME_STATUS_NOT_FOUND;
    if (status == RUNTIME_STATUS_OK &&
        ((window && windowing_resolve_input_thread(window->thread) != input) || (input->capture_menu && !menu)))
        status = RUNTIME_STATUS_PERMISSION_DENIED;
    if (status == RUNTIME_STATUS_OK) {
        *change = (WindowingCaptureChange){input->capture ? input->capture->user_handle : 0,
                                           window ? window->user_handle : 0};
        input->capture = window;
        input->capture_menu = window && menu;
        input->capture_move_size = window && move_size;
        publish_input_windows(input);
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
    WindowingThread *input = status == RUNTIME_STATUS_OK ? windowing_resolve_input_thread(caller) : NULL;
    WindowingWindow *window = lookup_user_window(guest, handle);
    if (status == RUNTIME_STATUS_OK && handle && !window)
        status = RUNTIME_STATUS_NOT_FOUND;
    if (status == RUNTIME_STATUS_OK && window && windowing_resolve_input_thread(window->thread) != input)
        status = RUNTIME_STATUS_PERMISSION_DENIED;
    if (status == RUNTIME_STATUS_OK && active && window &&
        (window->style & (USER_STYLE_POPUP | USER_STYLE_CHILD)) == USER_STYLE_CHILD)
        status = RUNTIME_STATUS_NOT_FOUND;
    if (status == RUNTIME_STATUS_OK) {
        WindowingWindow **slot = active ? &input->active : &input->focus;
        *previous = windowing_user_handle_of(*slot);
        *slot = window;
        publish_input_windows(input);
    }
    windowing_unlock_state(guest->state);
    return status;
}

void windowing_user_drop_window_input_locked(WindowingWindow *window)
{
    WindowingThread *thread = windowing_resolve_input_thread(window->thread);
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
}

static void invalidate_input_shm(WindowingThread *thread)
{
    if (!thread || !thread->input_locator.id)
        return;
    SharedObject *object = windowing_user_session_object_locked(thread->guest->state->session, thread->input_locator);
    windowing_user_begin_update_locked(object);
    object->id = 0;
    windowing_user_end_update_locked(object);
    thread->input_locator.id = 0;
}

static void merge_root_input_state(WindowingThread *old_root, WindowingThread *new_root)
{
    if (!new_root->active && old_root->active)
        new_root->active = old_root->active;
    if (!new_root->focus && old_root->focus)
        new_root->focus = old_root->focus;
    if (!new_root->capture && old_root->capture) {
        new_root->capture = old_root->capture;
        new_root->capture_menu = old_root->capture_menu;
        new_root->capture_move_size = old_root->capture_move_size;
    }
    if (!new_root->caret.window && old_root->caret.window)
        new_root->caret = old_root->caret;
    old_root->active = NULL;
    old_root->focus = NULL;
    old_root->capture = NULL;
    old_root->capture_menu = false;
    old_root->capture_move_size = false;
    old_root->caret = (WindowingCaret){.hide_count = 1};
    publish_input_windows(new_root);
}

static bool thread_in_component(WindowingThread *target, WindowingThread *const *group, const size_t *indices,
                                size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (group[indices[i]] == target)
            return true;
    }
    return false;
}

static void split_window_state_to_component(WindowingThread *old_root, WindowingThread *new_root,
                                            WindowingThread *const *group, const size_t *indices, size_t count)
{
    new_root->active = NULL;
    new_root->focus = NULL;
    new_root->capture = NULL;
    new_root->capture_menu = false;
    new_root->capture_move_size = false;
    new_root->caret = (WindowingCaret){.hide_count = 1};
    if (old_root->active && thread_in_component(old_root->active->thread, group, indices, count)) {
        new_root->active = old_root->active;
        old_root->active = NULL;
    }
    if (old_root->focus && thread_in_component(old_root->focus->thread, group, indices, count)) {
        new_root->focus = old_root->focus;
        old_root->focus = NULL;
    }
    if (old_root->capture && thread_in_component(old_root->capture->thread, group, indices, count)) {
        new_root->capture = old_root->capture;
        new_root->capture_menu = old_root->capture_menu;
        new_root->capture_move_size = old_root->capture_move_size;
        old_root->capture = NULL;
        old_root->capture_menu = false;
        old_root->capture_move_size = false;
    }
    if (old_root->caret.window) {
        WindowingWindow *caret_window = lookup_user_window(old_root->guest, old_root->caret.window);
        if (caret_window && thread_in_component(caret_window->thread, group, indices, count)) {
            new_root->caret = old_root->caret;
            old_root->caret = (WindowingCaret){.hide_count = 1};
        }
    }
    if (ensure_input_locator(new_root) == RUNTIME_STATUS_OK)
        publish_input_windows(new_root);
}

static void migrate_root_input_state(WindowingThread *from, WindowingThread *to,
                                     WindowingThread *const *group, const size_t *indices, size_t count)
{
    split_window_state_to_component(from, to, group, indices, count);
    memcpy(to->desktop_keys, from->desktop_keys, sizeof(to->desktop_keys));
    to->key_state_desktop = from->key_state_desktop;
    if (ensure_input_locator(to) == RUNTIME_STATUS_OK && from->input_locator.id) {
        WindowingSession *session = to->guest->state->session;
        SharedObject *source_object = windowing_user_session_object_locked(session, from->input_locator);
        SharedObject *target_object = windowing_user_session_object_locked(session, to->input_locator);
        const SharedInput *source = (const SharedInput *)source_object->data;
        SharedInput *target = (SharedInput *)target_object->data;
        windowing_user_begin_update_locked(target_object);
        memcpy(target->keys, source->keys, sizeof(target->keys));
        target->key_serial = source->key_serial;
        target->key_lock = source->key_lock;
        copy_input_windows(target, to);
        windowing_user_end_update_locked(target_object);
    } else {
        publish_input_windows(to);
    }
}

static RuntimeStatus resolve_or_create_thread(WindowingState *state, WindowingGuest *guest, uint32_t thread_id,
                                              WindowingThread **out_thread)
{
    WindowingThread *thread = find_thread_in_state(state, thread_id);
    if (thread) {
        *out_thread = thread;
        return RUNTIME_STATUS_OK;
    }
    return windowing_thread_get(guest, thread_id, out_thread);
}

RuntimeStatus windowing_attach_thread_input_locked(WindowingState *state, WindowingGuest *guest,
                                                   uint32_t thread_from, uint32_t thread_to)
{
    if (!thread_from || !thread_to || thread_from == thread_to)
        return RUNTIME_STATUS_PERMISSION_DENIED;
    WindowingThread *from = NULL, *to = NULL;
    RuntimeStatus status = resolve_or_create_thread(state, guest, thread_from, &from);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = resolve_or_create_thread(state, guest, thread_to, &to);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (from->desktop != to->desktop)
        return RUNTIME_STATUS_PERMISSION_DENIED;
    WindowingInputEdge *edge = calloc(1, sizeof(*edge));
    if (!edge)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    edge->thread_from = thread_from;
    edge->thread_to = thread_to;
    edge->next = state->input_edges;
    state->input_edges = edge;

    WindowingThread *old_root = windowing_resolve_input_thread(from);
    WindowingThread *new_root = windowing_resolve_input_thread(to);
    if (old_root != new_root) {
        for (WindowingGuest *owner = state->guests; owner; owner = owner->next) {
            for (WindowingThread *thread = owner->threads; thread; thread = thread->next) {
                if (thread != new_root && windowing_resolve_input_thread(thread) == old_root)
                    thread->attached_input = new_root;
            }
        }
        old_root->attached_input = new_root;
        new_root->attached_input = NULL;
        merge_root_input_state(old_root, new_root);
        invalidate_input_shm(old_root);
    }
    return RUNTIME_STATUS_OK;
}

static bool threads_connected_by_edge(const WindowingState *state, uint32_t first, uint32_t second)
{
    for (const WindowingInputEdge *edge = state->input_edges; edge; edge = edge->next) {
        if ((edge->thread_from == first && edge->thread_to == second) ||
            (edge->thread_from == second && edge->thread_to == first))
            return true;
    }
    return false;
}

static size_t remove_input_edges(WindowingState *state, uint32_t thread_from, uint32_t thread_to)
{
    size_t count = 0;
    WindowingInputEdge **link = &state->input_edges;
    while (*link) {
        WindowingInputEdge *edge = *link;
        if (thread_to) {
            if ((edge->thread_from == thread_from && edge->thread_to == thread_to) ||
                (edge->thread_from == thread_to && edge->thread_to == thread_from)) {
                ++count;
                if (count == 1) {
                    *link = edge->next;
                    free(edge);
                    continue;
                }
            }
        } else if (edge->thread_from == thread_from || edge->thread_to == thread_from) {
            ++count;
            *link = edge->next;
            free(edge);
            continue;
        }
        link = &edge->next;
    }
    return count;
}

RuntimeStatus windowing_detach_thread_input_locked(WindowingState *state, uint32_t thread_from,
                                                   uint32_t thread_to, bool releasing)
{
    size_t removed = remove_input_edges(state, thread_from, thread_to);
    if (thread_to) {
        if (!removed)
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        if (removed > 1)
            return RUNTIME_STATUS_OK;
    }
    WindowingThread *from = find_thread_in_state(state, thread_from);
    if (!from)
        return RUNTIME_STATUS_OK;
    WindowingThread *old_root = windowing_resolve_input_thread(from);

    size_t group_count = 0;
    for (WindowingGuest *owner = state->guests; owner; owner = owner->next) {
        for (WindowingThread *thread = owner->threads; thread; thread = thread->next) {
            if (windowing_resolve_input_thread(thread) == old_root && (!releasing || thread != from))
                ++group_count;
        }
    }
    if (!group_count) {
        if (releasing)
            invalidate_input_shm(from);
        return RUNTIME_STATUS_OK;
    }

    enum { INLINE_GROUP_LIMIT = 64 };
    WindowingThread *inline_group[INLINE_GROUP_LIMIT];
    size_t inline_queue[INLINE_GROUP_LIMIT];
    uint8_t inline_visited[INLINE_GROUP_LIMIT];
    WindowingThread **group = inline_group;
    size_t *queue = inline_queue;
    uint8_t *visited = inline_visited;
    if (group_count > INLINE_GROUP_LIMIT) {
        group = malloc(group_count * sizeof(*group));
        queue = malloc(group_count * sizeof(*queue));
        visited = calloc(group_count, sizeof(*visited));
        if (!group || !queue || !visited) {
            free(group);
            free(queue);
            free(visited);
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        }
    } else {
        memset(inline_visited, 0, group_count * sizeof(*inline_visited));
    }

    size_t index = 0;
    for (WindowingGuest *owner = state->guests; owner; owner = owner->next) {
        for (WindowingThread *thread = owner->threads; thread; thread = thread->next) {
            if (windowing_resolve_input_thread(thread) == old_root && (!releasing || thread != from))
                group[index++] = thread;
        }
    }

    for (size_t start = 0; start < group_count; ++start) {
        if (visited[start])
            continue;
        size_t head = 0, tail = 0;
        visited[start] = 1;
        queue[tail++] = start;
        bool has_old_root = false;
        while (head < tail) {
            size_t current = queue[head++];
            if (!releasing && group[current] == old_root)
                has_old_root = true;
            for (size_t peer = 0; peer < group_count; ++peer) {
                if (!visited[peer] &&
                    threads_connected_by_edge(state, group[current]->thread_id, group[peer]->thread_id)) {
                    visited[peer] = 1;
                    queue[tail++] = peer;
                }
            }
        }
        WindowingThread *component_root = has_old_root ? old_root : group[queue[0]];
        component_root->attached_input = NULL;
        for (size_t i = 0; i < tail; ++i) {
            if (group[queue[i]] != component_root)
                group[queue[i]]->attached_input = component_root;
        }
        if (!has_old_root) {
            if (releasing && old_root == from)
                migrate_root_input_state(from, component_root, group, queue, tail);
            else
                split_window_state_to_component(old_root, component_root, group, queue, tail);
        }
    }

    if (releasing && old_root == from)
        invalidate_input_shm(from);
    else if (!releasing)
        publish_input_windows(old_root);

    if (group_count > INLINE_GROUP_LIMIT) {
        free(group);
        free(queue);
        free(visited);
    }
    return RUNTIME_STATUS_OK;
}

void windowing_attach_parent_thread_locked(WindowingWindow *window, bool attach)
{
    if (!window || !window->parent || !window->thread || window->system_window)
        return;
    if (window->parent->system_window || !window->parent->thread || window->parent->thread == window->thread)
        return;
    if (attach)
        windowing_attach_thread_input_locked(window->object.state, window->object.guest,
                                             window->thread->thread_id, window->parent->thread->thread_id);
    else
        windowing_detach_thread_input_locked(window->object.state, window->thread->thread_id,
                                             window->parent->thread->thread_id, false);
}

void windowing_drop_input_edges_locked(WindowingState *state)
{
    while (state->input_edges) {
        WindowingInputEdge *edge = state->input_edges;
        state->input_edges = edge->next;
        free(edge);
    }
}

RuntimeStatus windowing_attach_thread_input(RuntimeContext *context, GuestProcess *process, uint32_t thread_from,
                                            uint32_t thread_to, bool attach)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = attach ? windowing_attach_thread_input_locked(guest->state, guest, thread_from, thread_to) :
                      windowing_detach_thread_input_locked(guest->state, thread_from, thread_to, false);
    windowing_unlock_state(guest->state);
    return status;
}
