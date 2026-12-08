#include "message_queue_internal.h"

struct WindowingSend {
    WindowingSend *next;
    WindowingThread *receiver;
    WindowingHandle window;
    uint64_t token, result;
    bool delivered, completed, cancelled;
};

void windowing_queue_cancel_sends_to_locked(WindowingThread *receiver, WindowingHandle handle)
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

void windowing_queue_discard_outgoing_sends_locked(WindowingThread *thread)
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
                windowing_queue_remove_locked(receiver, &receiver->sent, link);
                windowing_queue_refresh(receiver, 0);
            }
        }
        free(send);
    }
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
    RuntimeStatus status = windowing_queue_enqueue_locked(receiver, &receiver->sent, &sent, 1, send);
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
    if (!windowing_queue_valid_message(message) || !message->window || !out_token) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingThread *receiver, *sender;
    status = windowing_queue_target_thread_locked(guest, 0, message->window, &receiver);
    if (status == RUNTIME_STATUS_OK) {
        status = windowing_thread_get(guest, sender_thread_id, &sender);
        if (status == RUNTIME_STATUS_OK) {
            status = enqueue_send(sender, receiver, message, out_token);
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_send_notification(RuntimeContext *runtime, GuestProcess *process, uint32_t receiver_thread_id,
                                          const WindowingMessage *message, uint64_t *out_token)
{
    if (!receiver_thread_id || !windowing_queue_valid_message(message) || !out_token)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(runtime, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingThread *receiver;
    status = windowing_thread_get(guest, receiver_thread_id, &receiver);
    if (status == RUNTIME_STATUS_OK && guest->state->next_send == UINT64_MAX)
        status = RUNTIME_STATUS_LIMIT_REACHED;
    if (status == RUNTIME_STATUS_OK) {
        WindowingMessage sent = *message;
        sent.category = WINDOWING_QUEUE_SENT;
        sent.send_token = guest->state->next_send + 1;
        status = windowing_queue_enqueue_locked(receiver, &receiver->sent, &sent, 1, NULL);
        if (status == RUNTIME_STATUS_OK)
            *out_token = ++guest->state->next_send;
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

bool windowing_queue_has_send_result_locked(const WindowingThread *thread)
{
    for (const WindowingSend *send = thread->sends; send; send = send->next) {
        if (send->completed)
            return true;
    }
    return false;
}

void windowing_queue_take_sent_locked(WindowingThread *thread, WindowingMessage *out_message)
{
    WindowingQueuedMessage *sent = thread->sent.head;
    *out_message = sent->message;
    if (sent->send)
        sent->send->delivered = true;
    windowing_queue_remove_locked(thread, &thread->sent, &thread->sent.head);
}
