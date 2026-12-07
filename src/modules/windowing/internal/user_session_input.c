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

static void copy_input_windows(SharedInput *shared, const WindowingThread *thread)
{
    WindowingWindow *foreground = thread->desktop->foreground;
    shared->foreground = foreground && foreground->thread == thread;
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
    publish_thread_input(thread);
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
    SharedObject *object;
    RuntimeStatus status = windowing_user_allocate_object_locked(thread->guest->state, sizeof(SharedInput),
                                                                &thread->input_locator, &object);
    if (status == RUNTIME_STATUS_OK) {
        SharedInput *shared = (SharedInput *)object->data;
        sync_input_keys(thread, shared);
        copy_input_windows(shared, thread);
        windowing_user_end_update_locked(object);
    }
    return status;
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
        status = ensure_input_locator(thread);
        if (status == RUNTIME_STATUS_OK)
            *out_locator = thread->input_locator;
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
    } else if (status == RUNTIME_STATUS_OK && (status = ensure_input_locator(thread)) == RUNTIME_STATUS_OK) {
        publish_thread_input(thread);
        SharedObject *object = windowing_user_session_object_locked(guest->state->session, thread->input_locator);
        *state = ((SharedInput *)object->data)->keys[key];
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
    if (status == RUNTIME_STATUS_OK && size && (status = ensure_input_locator(thread)) == RUNTIME_STATUS_OK) {
        WindowingDesktop *desktop = thread->desktop;
        if (size > sizeof(desktop->keys))
            size = sizeof(desktop->keys);
        if (async) {
            for (size_t key = 0; key < size; ++key)
                set_desktop_key_byte(desktop, (uint8_t)key, ((const uint8_t *)keys)[key]);
            ++desktop->key_serial;
            publish_desktop_input(desktop);
        }
        SharedObject *object = windowing_user_session_object_locked(guest->state->session, thread->input_locator);
        SharedInput *shared = (SharedInput *)object->data;
        windowing_user_begin_update_locked(object);
        sync_input_keys(thread, shared);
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
    if (status == RUNTIME_STATUS_OK && handle && (!window || window->thread != thread))
        status = RUNTIME_STATUS_PERMISSION_DENIED;
    if (status == RUNTIME_STATUS_OK) {
        *previous = thread->caret;
        uint32_t new_handle = window ? window->user_handle : 0;
        if (!new_handle || thread->caret.window != new_handle)
            thread->caret.bounds = (WindowingRectangle){0};
        thread->caret.window = new_handle;
        thread->caret.bounds.right = windowing_user_clamp_coordinate((int64_t)thread->caret.bounds.left + width);
        thread->caret.bounds.bottom = windowing_user_clamp_coordinate((int64_t)thread->caret.bounds.top + height);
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
        uint32_t previous_active = previous ? windowing_user_handle_of(previous->thread->active) : 0;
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
        *previous = windowing_user_handle_of(*slot);
        *slot = window;
        publish_input_windows(caller);
    }
    windowing_unlock_state(guest->state);
    return status;
}

void windowing_user_drop_window_input_locked(WindowingWindow *window)
{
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
}
