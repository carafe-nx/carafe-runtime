#include "message_queue_internal.h"

static void initialize_list(WindowingMessageList *list)
{
    list->head = NULL;
    list->tail = &list->head;
}

static WindowingQueuedMessage *make_message(const WindowingMessage *message, WindowingSend *send)
{
    WindowingQueuedMessage *entry = malloc(sizeof(*entry));
    if (entry) {
        *entry = (WindowingQueuedMessage){ .message = *message, .send = send };
    }
    return entry;
}

static void append_message(WindowingMessageList *list, WindowingQueuedMessage *entry)
{
    *list->tail = entry;
    list->tail = &entry->next;
}

void windowing_queue_remove_locked(WindowingThread *thread, WindowingMessageList *list,
                                   WindowingQueuedMessage **link)
{
    WindowingQueuedMessage *entry = *link;
    *link = entry->next;
    if (!entry->next) {
        list->tail = link;
    }
    --thread->pending_count;
    if (entry->message.raw_size)
        --thread->pending_raw_input;
    free(entry);
}

static bool waitable_ready(void *state, const SynchronizationThread *thread)
{
    (void)thread;
    return *(const bool *)state;
}

static bool waitable_consume(void *state, SynchronizationThread *thread)
{
    (void)state;
    (void)thread;
    return false;
}

static void update_waitable(void *state, void *argument)
{
    *(bool *)state = *(const bool *)argument;
}

static void set_waitable(WindowingThread *thread, bool ready)
{
    if (thread->wait_queue &&
        synchronization_wait_queue_update(thread->wait_queue, update_waitable, &ready) != RUNTIME_STATUS_OK) {
        abort();
    }
}

static const WaitableOps waitable_operations = {
    .is_ready = waitable_ready,
    .consume = waitable_consume,
    .destroy = free
};

WindowingThread *windowing_thread_find(WindowingGuest *guest, uint32_t thread_id)
{
    WindowingThread *thread = guest->threads;
    while (thread && thread->thread_id != thread_id) {
        thread = thread->next;
    }
    return thread;
}

RuntimeStatus windowing_thread_get(WindowingGuest *guest, uint32_t thread_id, WindowingThread **out_thread)
{
    if (!thread_id) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingThread *thread = windowing_thread_find(guest, thread_id);
    if (!thread) {
        thread = calloc(1, sizeof(*thread));
        if (!thread) {
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        }
        thread->guest = guest;
        thread->thread_id = thread_id;
        thread->desktop = guest->desktop;
        initialize_list(&thread->posted);
        initialize_list(&thread->sent);
        initialize_list(&thread->input);
        thread->next = guest->threads;
        guest->threads = thread;
    }
    *out_thread = thread;
    return RUNTIME_STATUS_OK;
}

static bool queue_signaled(const WindowingThread *thread)
{
    return (thread->wake_bits & thread->wake_mask) || (thread->changed_bits & thread->changed_mask);
}

static uint32_t queue_bits(const WindowingThread *thread)
{
    uint32_t bits = 0;
    for (const WindowingQueuedMessage *input = thread->input.head; input; input = input->next) {
        bits |= input->message.category;
    }
    if (thread->posted.head || thread->quit_pending) {
        bits |= WINDOWING_QUEUE_POSTED | WINDOWING_QUEUE_ALL_POSTED;
    }
    if (thread->sent.head) {
        bits |= WINDOWING_QUEUE_SENT;
    }
    if (windowing_queue_has_send_result_locked(thread)) {
        bits |= WINDOWING_QUEUE_SEND_RESULT;
    }
    if (thread->window_count && windowing_find_paint(thread, 0)) {
        bits |= WINDOWING_QUEUE_PAINT;
    }
    if (windowing_queue_next_timer_deadline_locked(thread, 0) <= thread->guest->state->clock_ms) {
        bits |= WINDOWING_QUEUE_TIMER;
    }
    return bits;
}

void windowing_queue_refresh(WindowingThread *thread, uint32_t fresh_bits)
{
    bool was_signaled = queue_signaled(thread);
    uint32_t bits = queue_bits(thread);
    thread->changed_bits = (thread->changed_bits | ~thread->wake_bits | fresh_bits) & bits;
    thread->wake_bits = bits;
    windowing_update_shared_queue(thread);
    bool signaled = queue_signaled(thread);
    if (was_signaled != signaled) {
        set_waitable(thread, signaled);
    }
}

static void acknowledge_changes(WindowingThread *thread, uint32_t mask)
{
    bool was_signaled = queue_signaled(thread);
    thread->changed_bits &= ~mask;
    windowing_update_shared_queue(thread);
    if (was_signaled && !queue_signaled(thread)) {
        set_waitable(thread, false);
    }
}

RuntimeStatus windowing_queue_enqueue_locked(WindowingThread *thread, WindowingMessageList *list,
                                             const WindowingMessage *messages, size_t count, WindowingSend *send)
{
    if (count > WINDOWING_QUEUE_LIMIT - thread->pending_count) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    WindowingMessageList pending;
    initialize_list(&pending);
    uint32_t categories = 0;
    for (size_t index = 0; index < count; ++index) {
        WindowingQueuedMessage *entry = make_message(&messages[index], send);
        if (!entry) {
            while (pending.head) {
                WindowingQueuedMessage *next = pending.head->next;
                free(pending.head);
                pending.head = next;
            }
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        }
        append_message(&pending, entry);
        if (entry->message.input_origin) {
            if (!++thread->guest->state->next_input_id)
                ++thread->guest->state->next_input_id;
            entry->message.input_id = thread->guest->state->next_input_id;
        }
        categories |= entry->message.category;
    }
    if (pending.head) {
        *list->tail = pending.head;
        list->tail = pending.tail;
        thread->pending_count += (uint32_t)count;
        windowing_queue_refresh(thread, categories | (list == &thread->posted ? WINDOWING_QUEUE_ALL_POSTED : 0));
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_queue_input(WindowingWindow *window, const WindowingMessage *messages, size_t count)
{
    return windowing_queue_enqueue_locked(window->thread, &window->thread->input, messages, count, NULL);
}

RuntimeStatus windowing_queue_raw_input(WindowingWindow *window, const WindowingMessage *message)
{
    WindowingThread *thread = window->thread;
    if (thread->pending_raw_input == WINDOWING_HID_QUEUE_DEFAULT) {
        WindowingQueuedMessage **oldest = &thread->input.head;
        while (*oldest && !(*oldest)->message.raw_size)
            oldest = &(*oldest)->next;
        if (!*oldest)
            return RUNTIME_STATUS_INTERNAL_ERROR;
        windowing_queue_remove_locked(thread, &thread->input, oldest);
    }
    RuntimeStatus status = windowing_queue_input(window, message, 1);
    if (status == RUNTIME_STATUS_OK)
        ++thread->pending_raw_input;
    return status;
}

static void drop_messages(WindowingThread *thread, WindowingMessageList *list, WindowingHandle handle)
{
    WindowingQueuedMessage **link = &list->head;
    while (*link) {
        if (!handle || (*link)->message.window == handle) {
            windowing_queue_remove_locked(thread, list, link);
        } else {
            link = &(*link)->next;
        }
    }
}

void windowing_queue_drop_window(WindowingWindow *window)
{
    WindowingHandle handle = window->object.handle;
    WindowingThread *thread = window->thread;
    drop_messages(thread, &thread->posted, handle);
    drop_messages(thread, &thread->input, handle);
    drop_messages(thread, &thread->sent, handle);
    windowing_queue_drop_timers_locked(thread, handle);
    windowing_queue_cancel_sends_to_locked(thread, handle);
    windowing_queue_refresh(thread, 0);
}

void windowing_thread_destroy(WindowingThread *thread)
{
    windowing_detach_thread_input_locked(thread->guest->state, thread->thread_id, 0, true);
    thread->attached_input = NULL;
    WindowingThread **link = &thread->guest->threads;
    while (*link != thread) {
        link = &(*link)->next;
    }
    *link = thread->next;
    drop_messages(thread, &thread->posted, 0);
    drop_messages(thread, &thread->input, 0);
    drop_messages(thread, &thread->sent, 0);
    windowing_queue_drop_timers_locked(thread, 0);
    windowing_queue_cancel_sends_to_locked(thread, 0);
    windowing_queue_discard_outgoing_sends_locked(thread);
    windowing_clipboard_drop_thread(thread);
    windowing_hooks_drop_thread(thread);
    windowing_release_session_object(thread->guest->state, &thread->queue_locator);
    windowing_release_session_object(thread->guest->state, &thread->input_locator);
    set_waitable(thread, true);
    server_object_release(thread->waitable);
    free(thread);
}

RuntimeStatus windowing_exit_thread(RuntimeContext *context, GuestProcess *process, uint32_t thread_id)
{
    if (!thread_id) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingThread *thread = windowing_thread_find(guest, thread_id);
    if (thread) {
        for (WindowingWindow *window = guest->windows; window;) {
            WindowingWindow *next = window->next;
            if (window->thread == thread) {
                windowing_detach_foreign_children(window);
                windowing_destroy_window_tree(window);
            }
            window = next;
        }
        windowing_thread_destroy(thread);
    } else {
        status = RUNTIME_STATUS_NOT_FOUND;
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_queue_target_thread_locked(WindowingGuest *guest, uint32_t thread_id,
                                                   WindowingHandle handle, WindowingThread **out_thread)
{
    if (!handle) {
        return windowing_thread_get(guest, thread_id, out_thread);
    }
    WindowingWindow *window = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_WINDOW);
    if (!window || (thread_id && window->thread->thread_id != thread_id)) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    *out_thread = window->thread;
    return RUNTIME_STATUS_OK;
}

bool windowing_queue_valid_message(const WindowingMessage *message)
{
    return message && message->code != WINDOWING_WM_QUIT && !message->category && !message->send_token;
}

RuntimeStatus windowing_post_message(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                    const WindowingMessage *message)
{
    if (!windowing_queue_valid_message(message)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingThread *thread;
    status = windowing_queue_target_thread_locked(guest, thread_id, message->window, &thread);
    if (status == RUNTIME_STATUS_OK) {
        WindowingMessage posted = *message;
        posted.category = WINDOWING_QUEUE_POSTED;
        status = windowing_queue_enqueue_locked(thread, &thread->posted, &posted, 1, NULL);
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_post_quit(RuntimeContext *context, GuestProcess *process, uint32_t thread_id, uint32_t exit_code)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingThread *thread;
    status = windowing_thread_get(guest, thread_id, &thread);
    if (status == RUNTIME_STATUS_OK) {
        thread->quit_pending = true;
        thread->quit_code = exit_code;
        windowing_queue_refresh(thread, WINDOWING_QUEUE_POSTED | WINDOWING_QUEUE_ALL_POSTED);
    }
    windowing_unlock_state(guest->state);
    return status;
}

bool windowing_queue_code_matches(const WindowingMessageFilter *filter, uint32_t code)
{
    return (!filter->first_code && !filter->last_code) ||
           (code >= filter->first_code && code <= filter->last_code);
}

static bool queued_message_matches(const WindowingMessageFilter *filter, const WindowingMessage *message)
{
    enum { WM_NCMOUSEMOVE = 0x00a0, WM_LBUTTONDBLCLK = 0x0203, WM_NCLBUTTONDBLCLK = 0x00a3 };
    uint32_t code = message->code;
    if (windowing_queue_code_matches(filter, code))
        return true;
    if (message->category != WINDOWING_QUEUE_MOUSE_MOVE && message->category != WINDOWING_QUEUE_MOUSE_BUTTON)
        return false;
    if (windowing_queue_code_matches(filter, code - WINDOWING_WM_MOUSEMOVE + WM_NCMOUSEMOVE))
        return true;
    if (code != WINDOWING_WM_LEFT_DOWN && code != WINDOWING_WM_RIGHT_DOWN)
        return false;
    return windowing_queue_code_matches(filter, code - WINDOWING_WM_LEFT_DOWN + WM_LBUTTONDBLCLK) ||
           windowing_queue_code_matches(filter, code - WINDOWING_WM_LEFT_DOWN + WM_NCLBUTTONDBLCLK);
}

static bool window_matches(WindowingGuest *guest, WindowingHandle requested, WindowingHandle candidate)
{
    if (requested == WINDOWING_THREAD_MESSAGES) {
        return !candidate;
    }
    if (!requested || requested == candidate) {
        return true;
    }
    if (!candidate) {
        return false;
    }
    WindowingWindow *ancestor = windowing_lookup_handle(guest, requested, WINDOWING_OBJECT_WINDOW);
    WindowingWindow *window = windowing_lookup_handle(guest, candidate, WINDOWING_OBJECT_WINDOW);
    return windowing_is_descendant(window, ancestor);
}

static bool take_queued_message(WindowingThread *thread, WindowingMessageList *list,
                                const WindowingMessageFilter *filter, WindowingMessage *out_message)
{
    WindowingQueuedMessage **link = &list->head;
    if (list == &thread->input && filter->skip_input_id) {
        while (*link && (*link)->message.input_id != filter->skip_input_id)
            link = &(*link)->next;
        link = *link ? &(*link)->next : &list->head;
    }
    while (*link) {
        WindowingMessage *message = &(*link)->message;
        if ((message->category & filter->categories) && queued_message_matches(filter, message) &&
            window_matches(thread->guest, filter->window, message->window)) {
            *out_message = *message;
            if (filter->remove && !(filter->acknowledge_input && message->input_id && !message->raw_size)) {
                windowing_queue_remove_locked(thread, list, link);
            }
            return true;
        }
        link = &(*link)->next;
    }
    return false;
}

RuntimeStatus windowing_accept_input(RuntimeContext *context, GuestProcess *process, uint32_t thread_id, uint32_t id)
{
    if (!id)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingThread *thread = windowing_thread_find(guest, thread_id);
    if (thread) {
        WindowingQueuedMessage **link = &thread->input.head;
        while (*link && (*link)->message.input_id != id)
            link = &(*link)->next;
        if (*link) {
            windowing_queue_remove_locked(thread, &thread->input, link);
            windowing_queue_refresh(thread, 0);
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

static bool read_message(WindowingThread *thread, const WindowingMessageFilter *filter, WindowingMessage *out_message)
{
    uint64_t now = thread->guest->state->clock_ms;
    if (thread->sent.head) {
        windowing_queue_take_sent_locked(thread, out_message);
        return true;
    }
    uint32_t observed = filter->categories & ~(WINDOWING_QUEUE_SENT | WINDOWING_QUEUE_SEND_RESULT);
    if (observed & WINDOWING_QUEUE_INPUT) {
        observed |= WINDOWING_QUEUE_INPUT;
    }
    if (observed & WINDOWING_QUEUE_POSTED) {
        observed |= WINDOWING_QUEUE_TIMER;
    }
    if (filter->first_code || (filter->last_code && filter->last_code != UINT32_MAX)) {
        observed &= ~WINDOWING_QUEUE_ALL_POSTED;
    }
    acknowledge_changes(thread, observed);
    if (filter->categories & (WINDOWING_QUEUE_POSTED | WINDOWING_QUEUE_ALL_POSTED)) {
        if (take_queued_message(thread, &thread->posted, filter, out_message)) {
            return true;
        }
        if (thread->quit_pending) {
            *out_message = (WindowingMessage){ .parameter = thread->quit_code, .time_ms = now,
                .code = WINDOWING_WM_QUIT, .category = WINDOWING_QUEUE_POSTED };
            if (filter->remove) {
                thread->quit_pending = false;
            }
            return true;
        }
    }
    if ((filter->categories & WINDOWING_QUEUE_INPUT) && take_queued_message(thread, &thread->input, filter, out_message)) {
        return true;
    }
    if ((filter->categories & WINDOWING_QUEUE_PAINT) && windowing_queue_code_matches(filter, WINDOWING_WM_PAINT)) {
        WindowingWindow *paint = windowing_find_paint(thread, filter->window);
        if (paint) {
            if (filter->remove)
                paint->paint.flags &= ~WINDOWING_PAINT_INTERNAL;
            *out_message = (WindowingMessage){ .window = paint->object.handle, .time_ms = now,
                .code = WINDOWING_WM_PAINT, .category = WINDOWING_QUEUE_PAINT };
            return true;
        }
    }
    return (filter->categories & WINDOWING_QUEUE_TIMER) &&
           windowing_queue_take_timer_locked(thread, filter, out_message);
}

RuntimeStatus windowing_get_message(RuntimeContext *context, GuestProcess *process, const WindowingMessageFilter *filter,
                                    WindowingMessage *out_message)
{
    if (!filter || !out_message || (filter->categories & ~WINDOWING_QUEUE_ALL) ||
        filter->first_code > filter->last_code) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingThread *thread;
    status = windowing_thread_get(guest, filter->thread_id, &thread);
    if (status == RUNTIME_STATUS_OK) {
        WindowingMessageFilter effective = *filter;
        if (!effective.categories) {
            effective.categories = WINDOWING_QUEUE_ALL;
        }
        if (!read_message(thread, &effective, out_message)) {
            status = RUNTIME_STATUS_NOT_FOUND;
        }
        windowing_queue_refresh(thread, 0);
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_get_queue_status(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                         uint32_t acknowledge_mask, WindowingQueueStatus *out_status)
{
    if (!out_status || (acknowledge_mask & ~WINDOWING_QUEUE_ALL)) {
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
        *out_status = (WindowingQueueStatus){ thread->wake_bits, thread->changed_bits,
                                             windowing_queue_next_timer_deadline_locked(thread, guest->state->clock_ms) };
        acknowledge_changes(thread, acknowledge_mask);
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_set_queue_mask(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                      uint32_t wake_mask, uint32_t changed_mask)
{
    if ((wake_mask | changed_mask) & ~WINDOWING_QUEUE_ALL) {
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
        bool was_signaled = queue_signaled(thread);
        thread->wake_mask = wake_mask;
        thread->changed_mask = changed_mask;
        windowing_update_shared_queue(thread);
        if (was_signaled != queue_signaled(thread)) {
            set_waitable(thread, !was_signaled);
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

static RuntimeStatus acquire_waitable(WindowingThread *thread, ServerObject **out_waitable)
{
    if (!thread->waitable) {
        bool *ready = malloc(sizeof(*ready));
        if (!ready) {
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        }
        *ready = queue_signaled(thread);
        RuntimeStatus status = synchronization_waitable_create(thread->guest->state->synchronization,
            &waitable_operations, ready, &thread->waitable);
        if (status != RUNTIME_STATUS_OK) {
            free(ready);
            return status;
        }
        thread->wait_queue = synchronization_wait_queue(thread->waitable);
    }
    RuntimeStatus status = server_object_retain(thread->waitable);
    if (status == RUNTIME_STATUS_OK) {
        *out_waitable = thread->waitable;
    }
    return status;
}

RuntimeStatus windowing_get_queue_waitable(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                           ServerObject **out_waitable)
{
    if (!out_waitable) {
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
        status = acquire_waitable(thread, out_waitable);
    }
    windowing_unlock_state(guest->state);
    return status;
}
