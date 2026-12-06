#include "windowing_internal.h"

enum { WINDOWING_QUEUE_LIMIT = 4096, WINDOWING_TIMER_LIMIT = 1024 };

struct WindowingQueuedMessage {
    WindowingQueuedMessage *next;
    WindowingMessage message;
    WindowingSend *send;
};

struct WindowingSend {
    WindowingSend *next;
    WindowingThread *receiver;
    WindowingHandle window;
    uint64_t token, result;
    bool delivered, completed, cancelled;
};

struct WindowingTimerEntry {
    WindowingTimerEntry *next;
    WindowingTimer timer;
    uint64_t deadline;
};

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

static void remove_message(WindowingThread *thread, WindowingMessageList *list, WindowingQueuedMessage **link)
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

static uint64_t next_deadline(const WindowingThread *thread)
{
    uint64_t deadline = WINDOWING_NO_TIMER_DEADLINE;
    for (const WindowingTimerEntry *timer = thread->timers; timer; timer = timer->next) {
        if (timer->deadline < deadline) {
            deadline = timer->deadline;
        }
    }
    return deadline;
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
    for (const WindowingSend *send = thread->sends; send; send = send->next) {
        if (send->completed) {
            bits |= WINDOWING_QUEUE_SEND_RESULT;
            break;
        }
    }
    if (thread->window_count && windowing_find_paint(thread, 0)) {
        bits |= WINDOWING_QUEUE_PAINT;
    }
    if (next_deadline(thread) <= thread->guest->state->clock_ms) {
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

static RuntimeStatus enqueue(WindowingThread *thread, WindowingMessageList *list,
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
    return enqueue(window->thread, &window->thread->input, messages, count, NULL);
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
        remove_message(thread, &thread->input, oldest);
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
            remove_message(thread, list, link);
        } else {
            link = &(*link)->next;
        }
    }
}

static void cancel_sends_to(WindowingThread *receiver, WindowingHandle handle)
{
    for (WindowingThread *sender = receiver->guest->threads; sender; sender = sender->next) {
        bool cancelled = false;
        for (WindowingSend *send = sender->sends; send; send = send->next) {
            if (send->receiver == receiver && (!handle || send->window == handle) && !send->completed) {
                send->receiver = NULL;
                send->completed = true;
                send->cancelled = true;
                cancelled = true;
            }
        }
        if (cancelled) {
            windowing_queue_refresh(sender, WINDOWING_QUEUE_SEND_RESULT);
        }
    }
}

static void drop_timers(WindowingThread *thread, WindowingHandle handle)
{
    WindowingTimerEntry **link = &thread->timers;
    while (*link) {
        WindowingTimerEntry *timer = *link;
        if (!handle || timer->timer.window == handle) {
            *link = timer->next;
            free(timer);
        } else {
            link = &timer->next;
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
    drop_timers(thread, handle);
    cancel_sends_to(thread, handle);
    windowing_queue_refresh(thread, 0);
}

static void discard_outgoing_sends(WindowingThread *thread)
{
    while (thread->sends) {
        WindowingSend *send = thread->sends;
        thread->sends = send->next;
        if (send->receiver && !send->delivered) {
            WindowingThread *receiver = send->receiver;
            WindowingQueuedMessage **link = &receiver->sent.head;
            while (*link && (*link)->send != send) {
                link = &(*link)->next;
            }
            if (*link) {
                remove_message(receiver, &receiver->sent, link);
                windowing_queue_refresh(receiver, 0);
            }
        }
        free(send);
    }
}

void windowing_thread_destroy(WindowingThread *thread)
{
    WindowingThread **link = &thread->guest->threads;
    while (*link != thread) {
        link = &(*link)->next;
    }
    *link = thread->next;
    drop_messages(thread, &thread->posted, 0);
    drop_messages(thread, &thread->input, 0);
    drop_messages(thread, &thread->sent, 0);
    drop_timers(thread, 0);
    cancel_sends_to(thread, 0);
    discard_outgoing_sends(thread);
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

static RuntimeStatus target_thread(WindowingGuest *guest, uint32_t thread_id, WindowingHandle handle,
                                   WindowingThread **out_thread)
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

static bool valid_message(const WindowingMessage *message)
{
    return message && message->code != WINDOWING_WM_QUIT && !message->category && !message->send_token;
}

RuntimeStatus windowing_post_message(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                    const WindowingMessage *message)
{
    if (!valid_message(message)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingThread *thread;
    status = target_thread(guest, thread_id, message->window, &thread);
    if (status == RUNTIME_STATUS_OK) {
        WindowingMessage posted = *message;
        posted.category = WINDOWING_QUEUE_POSTED;
        status = enqueue(thread, &thread->posted, &posted, 1, NULL);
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

static RuntimeStatus enqueue_send(WindowingThread *sender, WindowingThread *receiver, const WindowingMessage *message,
                                  uint64_t *out_token)
{
    WindowingState *state = sender->guest->state;
    if (sender == receiver || sender->desktop != receiver->desktop) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    size_t count = 0;
    for (const WindowingSend *send = sender->sends; send; send = send->next) {
        ++count;
    }
    if (count >= WINDOWING_QUEUE_LIMIT || state->next_send == UINT64_MAX) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    WindowingSend *send = calloc(1, sizeof(*send));
    if (!send) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    WindowingMessage sent = *message;
    sent.send_token = state->next_send + 1;
    sent.category = WINDOWING_QUEUE_SENT;
    RuntimeStatus status = enqueue(receiver, &receiver->sent, &sent, 1, send);
    if (status != RUNTIME_STATUS_OK) {
        free(send);
        return status;
    }
    send->receiver = receiver;
    send->window = message->window;
    send->token = ++state->next_send;
    send->next = sender->sends;
    sender->sends = send;
    *out_token = send->token;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_send_message(RuntimeContext *context, GuestProcess *process, uint32_t sender_thread_id,
                                    const WindowingMessage *message, uint64_t *out_token)
{
    if (!valid_message(message) || !message->window || !out_token) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingThread *receiver, *sender;
    status = target_thread(guest, 0, message->window, &receiver);
    if (status == RUNTIME_STATUS_OK) {
        status = windowing_thread_get(guest, sender_thread_id, &sender);
        if (status == RUNTIME_STATUS_OK) {
            status = enqueue_send(sender, receiver, message, out_token);
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

static WindowingSend **send_link(WindowingThread *sender, uint64_t token)
{
    WindowingSend **link = &sender->sends;
    while (*link && (*link)->token != token) {
        link = &(*link)->next;
    }
    return link;
}

static RuntimeStatus reply_send(WindowingGuest *guest, uint32_t receiver_thread_id, uint64_t token, uint64_t result)
{
    for (WindowingThread *sender = guest->threads; sender; sender = sender->next) {
        WindowingSend *send = *send_link(sender, token);
        if (!send) {
            continue;
        }
        if (send->completed || !send->receiver || send->receiver->thread_id != receiver_thread_id) {
            return RUNTIME_STATUS_NOT_FOUND;
        }
        if (!send->delivered) {
            return RUNTIME_STATUS_BUSY;
        }
        send->completed = true;
        send->receiver = NULL;
        send->result = result;
        windowing_queue_refresh(sender, WINDOWING_QUEUE_SEND_RESULT);
        return RUNTIME_STATUS_OK;
    }
    return RUNTIME_STATUS_NOT_FOUND;
}

RuntimeStatus windowing_reply_message(RuntimeContext *context, GuestProcess *process, uint32_t receiver_thread_id,
                                     uint64_t token, uint64_t result)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        status = reply_send(guest, receiver_thread_id, token, result);
        windowing_unlock_state(guest->state);
    }
    return status;
}

RuntimeStatus windowing_take_send_result(RuntimeContext *context, GuestProcess *process, uint32_t sender_thread_id,
                                        uint64_t token, uint64_t *out_result)
{
    if (!out_result) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingThread *sender = windowing_thread_find(guest, sender_thread_id);
    WindowingSend **link = sender ? send_link(sender, token) : NULL;
    WindowingSend *send = link ? *link : NULL;
    if (!send) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (!send->completed) {
        status = RUNTIME_STATUS_BUSY;
    } else {
        *link = send->next;
        status = send->cancelled ? RUNTIME_STATUS_NOT_FOUND : RUNTIME_STATUS_OK;
        *out_result = send->result;
        free(send);
        windowing_queue_refresh(sender, 0);
    }
    windowing_unlock_state(guest->state);
    return status;
}

static bool code_matches(const WindowingMessageFilter *filter, uint32_t code)
{
    return (!filter->first_code && !filter->last_code) ||
           (code >= filter->first_code && code <= filter->last_code);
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
        if ((message->category & filter->categories) && code_matches(filter, message->code) &&
            window_matches(thread->guest, filter->window, message->window)) {
            *out_message = *message;
            if (filter->remove && !(filter->acknowledge_input && message->input_id)) {
                remove_message(thread, list, link);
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
            remove_message(thread, &thread->input, link);
            windowing_queue_refresh(thread, 0);
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

static uint64_t future_deadline(uint64_t now, uint64_t period)
{
    return period >= WINDOWING_NO_TIMER_DEADLINE - now ? WINDOWING_NO_TIMER_DEADLINE : now + period;
}

static bool take_timer(WindowingThread *thread, const WindowingMessageFilter *filter, WindowingMessage *out_message)
{
    uint64_t now = thread->guest->state->clock_ms;
    WindowingTimerEntry *ready = NULL;
    for (WindowingTimerEntry *timer = thread->timers; timer; timer = timer->next) {
        bool matches = !filter->window || filter->window == timer->timer.window ||
                       (filter->window == WINDOWING_THREAD_MESSAGES && !timer->timer.window);
        if (matches && timer->deadline <= now && (!ready || timer->deadline < ready->deadline)) {
            ready = timer;
        }
    }
    if (!ready) {
        return false;
    }
    *out_message = (WindowingMessage){ .window = ready->timer.window, .parameter = ready->timer.identifier,
        .detail = ready->timer.callback, .time_ms = now, .code = WINDOWING_WM_TIMER, .category = WINDOWING_QUEUE_TIMER };
    if (filter->remove) {
        uint64_t until_next = ready->timer.period_ms - (now - ready->deadline) % ready->timer.period_ms;
        ready->deadline = future_deadline(now, until_next);
    }
    return true;
}

static bool read_message(WindowingThread *thread, const WindowingMessageFilter *filter, WindowingMessage *out_message)
{
    uint64_t now = thread->guest->state->clock_ms;
    if (thread->sent.head) {
        WindowingQueuedMessage *sent = thread->sent.head;
        *out_message = sent->message;
        sent->send->delivered = true;
        remove_message(thread, &thread->sent, &thread->sent.head);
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
    if ((filter->categories & WINDOWING_QUEUE_PAINT) && code_matches(filter, WINDOWING_WM_PAINT)) {
        WindowingWindow *paint = windowing_find_paint(thread, filter->window);
        if (paint) {
            if (filter->remove)
                paint->paint.flags &= ~WINDOWING_PAINT_INTERNAL;
            *out_message = (WindowingMessage){ .window = paint->object.handle, .time_ms = now,
                .code = WINDOWING_WM_PAINT, .category = WINDOWING_QUEUE_PAINT };
            return true;
        }
    }
    return (filter->categories & WINDOWING_QUEUE_TIMER) && code_matches(filter, WINDOWING_WM_TIMER) &&
           take_timer(thread, filter, out_message);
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
        *out_status = (WindowingQueueStatus){ thread->wake_bits, thread->changed_bits, next_deadline(thread) };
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

static WindowingTimerEntry **timer_link(WindowingThread *thread, WindowingHandle handle, uint64_t identifier)
{
    WindowingTimerEntry **link = &thread->timers;
    while (*link && ((*link)->timer.window != handle || (*link)->timer.identifier != identifier)) {
        link = &(*link)->next;
    }
    return link;
}

static uint64_t available_timer_id(WindowingThread *thread)
{
    for (uint64_t identifier = 1; identifier <= WINDOWING_TIMER_LIMIT; ++identifier) {
        if (!*timer_link(thread, 0, identifier)) {
            return identifier;
        }
    }
    return 0;
}

static RuntimeStatus create_timer(WindowingThread *thread, const WindowingTimer *request, uint64_t *out_identifier)
{
    WindowingTimer timer = *request;
    timer.thread_id = thread->thread_id;
    WindowingTimerEntry **link = timer_link(thread, timer.window, timer.identifier);
    if (!*link) {
        size_t count = 0;
        for (const WindowingTimerEntry *entry = thread->timers; entry; entry = entry->next) {
            ++count;
        }
        if (count >= WINDOWING_TIMER_LIMIT) {
            return RUNTIME_STATUS_LIMIT_REACHED;
        }
        if (!timer.window) {
            timer.identifier = available_timer_id(thread);
            if (!timer.identifier) {
                return RUNTIME_STATUS_LIMIT_REACHED;
            }
        }
        *link = calloc(1, sizeof(**link));
        if (!*link) {
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        }
    }
    (*link)->timer = timer;
    (*link)->deadline = future_deadline(thread->guest->state->clock_ms, timer.period_ms);
    *out_identifier = timer.identifier;
    windowing_queue_refresh(thread, 0);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_set_timer(RuntimeContext *context, GuestProcess *process, const WindowingTimer *timer,
                                 uint64_t *out_identifier)
{
    if (!timer || !timer->period_ms || timer->period_ms == WINDOWING_NO_TIMER_DEADLINE || !out_identifier) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingThread *thread;
    status = target_thread(guest, timer->thread_id, timer->window, &thread);
    if (status == RUNTIME_STATUS_OK) {
        status = create_timer(thread, timer, out_identifier);
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_kill_timer(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                  WindowingHandle window, uint64_t identifier)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingThread *thread;
    status = target_thread(guest, thread_id, window, &thread);
    if (status == RUNTIME_STATUS_OK) {
        WindowingTimerEntry **link = timer_link(thread, window, identifier);
        if (*link) {
            WindowingTimerEntry *timer = *link;
            *link = timer->next;
            free(timer);
            windowing_queue_refresh(thread, 0);
        } else {
            status = RUNTIME_STATUS_NOT_FOUND;
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

static bool new_timer_due(const WindowingThread *thread, uint64_t previous, uint64_t now)
{
    for (const WindowingTimerEntry *timer = thread->timers; timer; timer = timer->next) {
        if (timer->deadline > previous && timer->deadline <= now) {
            return true;
        }
    }
    return false;
}

RuntimeStatus windowing_advance_timers(RuntimeContext *context, uint64_t now_ms)
{
    if (now_ms == WINDOWING_NO_TIMER_DEADLINE) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(context, &state);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    uint64_t previous = state->clock_ms;
    if (now_ms < previous) {
        status = RUNTIME_STATUS_INVALID_ARGUMENT;
    } else if (now_ms > previous) {
        state->clock_ms = now_ms;
        for (WindowingGuest *guest = state->guests; guest; guest = guest->next) {
            for (WindowingThread *thread = guest->threads; thread; thread = thread->next) {
                if (new_timer_due(thread, previous, now_ms)) {
                    windowing_queue_refresh(thread, WINDOWING_QUEUE_TIMER);
                }
            }
        }
    }
    windowing_unlock_state(state);
    return status;
}
