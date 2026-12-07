#include "user_session_internal.h"

enum {
    USER_WINDOW_TYPE = 1,
    USER_GENERATION_SHIFT = 16,
    USER_DESKTOP_ATOM = 0x8001,
    USER_PER_MONITOR_DPI_CONTEXT = 0x12
};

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

RuntimeStatus windowing_publish_user_hook_locked(WindowingGuest *guest, uint32_t thread_id, uint32_t *out_handle)
{
    RuntimeStatus status = windowing_user_ensure_session_locked(guest->state);
    if (status != RUNTIME_STATUS_OK)
        return status;
    return publish_handle(guest->state->session, guest->process_id, thread_id, USER_HOOK_TYPE,
                          (WindowingDesktopLocator){0}, out_handle);
}

void windowing_release_user_hook_locked(WindowingGuest *guest, uint32_t handle)
{
    UserEntry *entries = (UserEntry *)guest->state->session->data;
    release_handle(entries + handle_index(handle), handle & ~UINT32_C(0xffff));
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
    if (!type || type == USER_WINDOW_TYPE || type == USER_HOOK_TYPE || !out_handle)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        status = windowing_user_ensure_session_locked(guest->state);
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
    if (!type || type == USER_WINDOW_TYPE || type == USER_HOOK_TYPE || index >= USER_HANDLE_COUNT || (handle & 1))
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
    windowing_user_drop_window_input_locked(window);
    windowing_user_release_window_data_locked(window);
    if (window->user_handle) {
        uint32_t index = handle_index(window->user_handle);
        UserEntry *entry = (UserEntry *)state->session->data + index;
        uint64_t generation = window->user_handle >> USER_GENERATION_SHIFT;
        release_handle(entry, generation << USER_GENERATION_SHIFT);
        state->session->windows[index] = NULL;
    }
    windowing_release_session_object(state, &window->locator);
    windowing_user_detach_class_locked(window);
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
    status = windowing_user_allocate_object_locked(guest->state, offsetof(SharedWindow, extra) + extra,
                                                    &window->locator, &object);
    if (status == RUNTIME_STATUS_OK) {
        SharedWindow *shared = (SharedWindow *)object->data;
        shared->window_class = window_class->locator;
        shared->dpi_context = request->dpi_context ? request->dpi_context : USER_PER_MONITOR_DPI_CONTEXT;
        if (parent && parent->parent) {
            SharedObject *parent_object = windowing_user_session_object_locked(guest->state->session, parent->locator);
            shared->dpi_context = ((SharedWindow *)parent_object->data)->dpi_context;
        }
        shared->function_id = window_class->function_id;
        shared->ansi = window_class->ansi;
        shared->dpi = request->dpi.numerator && request->dpi.denominator ? request->dpi :
                      (WindowingRatio){WINDOWING_DEFAULT_DPI, 1};
        shared->raw_dpi = request->raw_dpi.numerator && request->raw_dpi.denominator ? request->raw_dpi : shared->dpi;
        shared->private_size = windowing_user_class_private_size_locked(window_class);
        shared->extra_size = extra;
        shared->instance = request->instance;
        shared->procedure = window_class->shared->info.procedure;
        windowing_user_end_update_locked(object);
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
    windowing_user_attach_class_locked(window, window_class);
    *out_result = (WindowingUserWindowResult){window->user_handle, parent ? parent->user_handle : 0,
                                             window->user_owner, window_class->client_pointer};
    return RUNTIME_STATUS_OK;
}

WindowingWindow *windowing_user_find_desktop_window_locked(WindowingGuest *guest, WindowingDesktop *desktop,
                                                           uint32_t kind)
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
    WindowingWindow *top = windowing_user_find_desktop_window_locked(guest, thread->desktop, USER_TOP_WINDOW);
    WindowingWindow *message = windowing_user_find_desktop_window_locked(guest, thread->desktop, USER_MESSAGE_WINDOW);
    WindowingUserWindowResult result;
    *out_top = top ? top->user_handle : 0;
    *out_message = message ? message->user_handle : 0;
    WindowingClass *window_class;
    WindowingUserWindowRequest request = {.thread_id = thread->thread_id, .style = WINDOWING_STYLE_VISIBLE};
    if (!top && (window_class = windowing_user_find_class_locked(guest, USER_DESKTOP_ATOM, NULL, 0, 0))) {
        RuntimeStatus status = create_user_window_locked(guest, &request, window_class, NULL, NULL, USER_TOP_WINDOW,
                                                          &result);
        if (status != RUNTIME_STATUS_OK)
            return status;
        *out_top = result.handle;
    }
    if (!message && (window_class = windowing_user_find_class_locked(guest, 0, message_name, sizeof(message_name) / 2 - 1, 0))) {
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

RuntimeStatus windowing_create_user_window(RuntimeContext *context, GuestProcess *process,
                                           const WindowingUserWindowRequest *request,
                                           WindowingUserWindowResult *out_result)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingClass *window_class = windowing_user_find_class_locked(guest, request->atom, request->class_name,
                                                                    request->class_name_units, request->class_instance);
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
