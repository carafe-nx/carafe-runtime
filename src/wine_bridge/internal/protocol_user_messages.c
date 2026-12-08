#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <pthread.h>
#include <time.h>

#include "protocol_user_internal.h"
#include "hid_devices.h"

enum {
    WIRE_MESSAGE_ASCII = 0,
    WIRE_MESSAGE_UNICODE = 1,
    WIRE_MESSAGE_NOTIFY = 2,
    WIRE_MESSAGE_CALLBACK = 3,
    WIRE_MESSAGE_CALLBACK_RESULT = 4,
    WIRE_MESSAGE_OTHER_PROCESS = 5,
    WIRE_MESSAGE_POSTED = 6,
    WIRE_MESSAGE_HARDWARE = 7,
    WIRE_CALLBACK_RESULT_OFFSET = 16,
    WIRE_MESSAGE_REMOVE = 1,
    WIRE_MESSAGE_QUEUE_SHIFT = 16,
    WIRE_INPUT_MOUSE = 0,
    WIRE_INPUT_KEYBOARD = 1,
    WIRE_INPUT_DEVICE_KEYBOARD = 1,
    WIRE_INPUT_DEVICE_MOUSE = 2,
    WIRE_HID_GENERIC_PAGE = 0x00010000,
    WIRE_HID_MOUSE_USAGE = 0x00010002,
    WIRE_HID_GAMEPAD_USAGE = 0x00010005,
    WIRE_HID_KEYBOARD_USAGE = 0x00010006,
    WIRE_RAW_INPUT_REMOVE = 0x01,
    WIRE_RAW_INPUT_EXCLUDE = 0x10,
    WIRE_RAW_INPUT_PAGE_ONLY = 0x20,
    WIRE_RAW_INPUT_NO_LEGACY = WIRE_RAW_INPUT_EXCLUDE | WIRE_RAW_INPUT_PAGE_ONLY,
    WIRE_RAW_INPUT_SINK = 0x100,
    WIRE_RAW_MOUSE_HANDLE = 1,
    WIRE_RAW_KEYBOARD_HANDLE = 2,
    WIRE_HWMSG_INJECTED = 1,
    WIRE_KEY_EXTENDED = 1,
    WIRE_KEY_UP = 2,
    WIRE_KEY_UNICODE = 4,
    WIRE_CARET_POSITION = 0x01,
    WIRE_CARET_HIDE = 0x02,
    WIRE_CARET_STATE = 0x04,
    WIRE_CAPTURE_MENU = 0x01,
    WIRE_CAPTURE_MOVE_SIZE = 0x02,
    WIRE_SEND_LIMIT = 1024,
    WIRE_SEND_PAYLOAD_LIMIT = 16 * 1024 * 1024,
    WIRE_SEND_TICKS_PER_SECOND = 10000000,
    WIRE_SEND_NS_PER_TICK = 100,
    WIRE_TICKS_PER_MILLISECOND = 10000,
    WIRE_NS_PER_MILLISECOND = 1000000
};

static const uint32_t raw_input_usages[WINDOWING_RAW_TYPE_COUNT] = {
    [WINDOWING_RAW_MOUSE] = WIRE_HID_MOUSE_USAGE,
    [WINDOWING_RAW_KEYBOARD] = WIRE_HID_KEYBOARD_USAGE,
    [WINDOWING_RAW_HID] = WIRE_HID_GAMEPAD_USAGE
};

#define WIRE_STATUS_BUFFER_OVERFLOW UINT32_C(0x80000005)

typedef struct WireSentMessage {
    struct WireSentMessage *next;
    RuntimeContext *runtime;
    uint32_t process_id, sender, receiver;
    uint32_t user_window;
    int32_t type;
    uint64_t token, deadline;
    WindowingMessage message;
    bool buffered, delivered, replied, removed, collected, expired;
    void *payload;
    size_t payload_size;
} WireSentMessage;

static pthread_mutex_t send_lock = PTHREAD_MUTEX_INITIALIZER;
static WireSentMessage *sent_messages;
static size_t send_count, send_bytes;

static RuntimeStatus store_send_payload(WireSentMessage *send, WineBridgeBytes data);

static void lock_sends(void)
{
    if (pthread_mutex_lock(&send_lock))
        abort();
}

static void unlock_sends(void)
{
    if (pthread_mutex_unlock(&send_lock))
        abort();
}

static void free_send_payload(WireSentMessage *send)
{
    free(send->payload);
    send_bytes -= send->payload_size;
    send->payload = NULL;
    send->payload_size = 0;
}

static void remove_sent_message(WireSentMessage **link)
{
    WireSentMessage *send = *link;
    *link = send->next;
    --send_count;
    free_send_payload(send);
    free(send);
}

static void retire_wire_sends(RuntimeContext *runtime, uint32_t process_id)
{
    lock_sends();
    WireSentMessage **link = &sent_messages;
    while (*link) {
        WireSentMessage *send = *link;
        if (send->runtime == runtime && (!process_id || send->process_id == process_id))
            remove_sent_message(link);
        else
            link = &send->next;
    }
    unlock_sends();
}

static void retire_process_sends(RuntimeContext *runtime, GuestProcess *process)
{
    retire_wire_sends(runtime, processes_guest_process_id(process));
}

static void shutdown_wire_sends(RuntimeContext *runtime)
{
    retire_wire_sends(runtime, 0);
}

static const char *const wire_send_dependencies[] = {"wine_bridge", NULL};
static const RuntimeModule wire_send_module = {
    .name = "wine_bridge_user_sends", .dependencies = wire_send_dependencies,
    .on_process_exited = retire_process_sends, .shutdown = shutdown_wire_sends
};
CARAFE_REGISTER_MODULE(wire_send_module);

static uint64_t send_clock_ticks(void)
{
#if CARAFE_SWITCH_WINE_FRONTEND
    extern unsigned long long horizon_interrupt_time(void);
    return horizon_interrupt_time();
#else
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now))
        return UINT64_MAX;
    return (uint64_t)now.tv_sec * WIRE_SEND_TICKS_PER_SECOND + (uint64_t)now.tv_nsec / WIRE_SEND_NS_PER_TICK;
#endif
}

uint64_t wire_user_clock_ms(void)
{
    static _Atomic uint64_t high_water_ms;
    uint64_t ticks = send_clock_ticks();
    uint64_t previous = atomic_load_explicit(&high_water_ms, memory_order_relaxed);
    if (ticks == UINT64_MAX)
        return previous;
    uint64_t now = ticks / WIRE_TICKS_PER_MILLISECOND;
    while (now > previous) {
        if (atomic_compare_exchange_weak_explicit(&high_water_ms, &previous, now,
                                                  memory_order_relaxed, memory_order_relaxed))
            return now;
    }
    return previous;
}

RuntimeStatus wire_user_advance_timers(RuntimeContext *runtime)
{
    lock_sends();
    RuntimeStatus status = windowing_advance_timers(runtime, wire_user_clock_ms());
    unlock_sends();
    return status;
}

static WireSentMessage **find_outgoing_send(WireFrame *frame)
{
    WireSentMessage **link = &sent_messages;
    while (*link) {
        WireSentMessage *send = *link;
        if (send->runtime == frame->connection->runtime && send->process_id == wire_pid(frame) &&
            send->sender == frame->connection->thread_id && !send->collected &&
            send->type != WIRE_MESSAGE_NOTIFY && send->type != WIRE_MESSAGE_CALLBACK &&
            send->type != WIRE_MESSAGE_CALLBACK_RESULT)
            break;
        link = &send->next;
    }
    return link;
}

static bool send_deadline_reached(const WireSentMessage *send)
{
    return send && send->deadline != UINT64_MAX && send_clock_ticks() >= send->deadline;
}

static bool matching_wire_send(WireFrame *frame, const WireSentMessage *send)
{
    return send->runtime == frame->connection->runtime && send->process_id == wire_pid(frame);
}

static RuntimeStatus complete_windowing_send(WireFrame *frame, WireSentMessage *send, uint64_t result)
{
    return windowing_reply_message(send->runtime, frame->connection->process, send->receiver, send->token, result);
}

static RuntimeStatus take_windowing_send(WireFrame *frame, WireSentMessage *send, uint64_t *result)
{
    return windowing_take_send_result(send->runtime, frame->connection->process, send->sender, send->token, result);
}

RuntimeStatus wire_user_limit_queue_wait(WireFrame *frame, uint64_t *timeout_ns, WireQueueDeadline *deadline)
{
    WineBridgeConnection *connection = frame->connection;
    RuntimeStatus status = wire_user_advance_timers(connection->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingQueueStatus queue;
    status = windowing_get_queue_status(connection->runtime, connection->process, connection->thread_id, 0, &queue);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (queue.next_timer_ms != WINDOWING_NO_TIMER_DEADLINE) {
        uint64_t now = wire_user_clock_ms();
        uint64_t remaining = queue.next_timer_ms > now ? queue.next_timer_ms - now : 0;
        if (remaining <= UINT64_MAX / WIRE_NS_PER_MILLISECOND && remaining * WIRE_NS_PER_MILLISECOND < *timeout_ns) {
            *timeout_ns = remaining * WIRE_NS_PER_MILLISECOND;
            *deadline = WIRE_QUEUE_WAIT_TIMER;
        }
    }
    lock_sends();
    const WireSentMessage *send = *find_outgoing_send(frame);
    uint64_t send_deadline = send ? send->deadline : UINT64_MAX;
    unlock_sends();
    if (send_deadline < INT64_MAX) {
        uint64_t remaining;
        status = wire_timeout(-(int64_t)send_deadline, true, &remaining);
        if (status == RUNTIME_STATUS_OK && remaining <= *timeout_ns) {
            *timeout_ns = remaining;
            *deadline = WIRE_QUEUE_WAIT_SEND;
        }
    }
    return status;
}

WineBridgeNtStatus wire_user_get_queue_handle(WireFrame *frame)
{
    WindowingServerThreadRequest request = {.thread_id = frame->connection->thread_id};
    ServerObject *waitable;
    WineBridgeNtStatus answer = wire_call(frame, false, WINDOWING_GET_QUEUE_WAITABLE, &request, sizeof(request),
                                          &waitable, sizeof(waitable), NULL);
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    ServerHandle native;
    RuntimeStatus status = processes_handle_allocate(frame->connection->runtime, wire_pid(frame), waitable,
                                                      WIRE_SYNCHRONIZE, false, &native);
    server_object_release(waitable);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WireHandle handle = {.kind = WIRE_HANDLE_WAITABLE, .native = native, .identity = frame->connection->thread_id};
    status = wire_publish(frame, handle, false, &frame->output.get_msg_queue_handle.handle);
    if (status != RUNTIME_STATUS_OK) {
        RuntimeStatus cleanup = processes_handle_close(frame->connection->runtime, wire_pid(frame), native);
        if (cleanup != RUNTIME_STATUS_OK)
            return wire_status(cleanup);
    }
    return wire_status(status);
}

WineBridgeNtStatus wire_user_queue_status(WireFrame *frame, bool set)
{
    RuntimeStatus status = wire_user_advance_timers(frame->connection->runtime);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WindowingServerQueueRequest request = {.thread_id = frame->connection->thread_id};
    if (set) {
        request.wake_mask = frame->input.set_queue_mask.wake_mask & WINDOWING_QUEUE_ALL;
        request.changed_mask = frame->input.set_queue_mask.changed_mask & WINDOWING_QUEUE_ALL;
        WineBridgeNtStatus answer = wire_call(frame, false, WINDOWING_SET_QUEUE_MASK, &request, sizeof(request),
                                              NULL, 0, NULL);
        if (answer != WINE_BRIDGE_STATUS_SUCCESS)
            return answer;
    } else {
        request.acknowledge_mask = frame->input.get_queue_status.clear_bits & WINDOWING_QUEUE_ALL;
    }
    WindowingQueueStatus reply;
    WineBridgeNtStatus answer = wire_call(frame, false, WINDOWING_GET_QUEUE_STATUS, &request, sizeof(request),
                                          &reply, sizeof(reply), NULL);
    if (answer == WINE_BRIDGE_STATUS_SUCCESS) {
        if (request.wake_mask & WINDOWING_QUEUE_SEND_RESULT || !set) {
            lock_sends();
            if (send_deadline_reached(*find_outgoing_send(frame))) {
                reply.wake_bits |= WINDOWING_QUEUE_SEND_RESULT;
                reply.changed_bits |= WINDOWING_QUEUE_SEND_RESULT;
            }
            unlock_sends();
        }
        if (set) {
            frame->output.set_queue_mask.wake_bits = reply.wake_bits;
            frame->output.set_queue_mask.changed_bits = reply.changed_bits;
        } else {
            frame->output.get_queue_status.wake_bits = reply.wake_bits;
            frame->output.get_queue_status.changed_bits = reply.changed_bits;
        }
    }
    return answer;
}

static RuntimeStatus send_callback_result(WireFrame *frame, WireSentMessage *send, uint64_t value)
{
    WireSentMessage *callback = calloc(1, sizeof(*callback));
    if (!callback)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    WindowingMessage message = {.code = send->message.code,
        .x = send->message.x, .y = send->message.y, .time_ms = send->message.time_ms};
    *callback = (WireSentMessage){.runtime = send->runtime, .process_id = send->process_id,
        .sender = send->receiver, .receiver = send->sender, .user_window = send->user_window,
        .type = WIRE_MESSAGE_CALLBACK_RESULT, .deadline = UINT64_MAX};
    RuntimeStatus status = windowing_send_notification(send->runtime, frame->connection->process,
                                                       send->sender, &message, &callback->token);
    if (status != RUNTIME_STATUS_OK) {
        free(callback);
        return status;
    }
    if (send->payload_size >= WIRE_CALLBACK_RESULT_OFFSET + sizeof(value))
        memcpy((unsigned char *)send->payload + WIRE_CALLBACK_RESULT_OFFSET, &value, sizeof(value));
    callback->payload = send->payload;
    callback->payload_size = send->payload_size;
    send->payload = NULL;
    send->payload_size = 0;
    callback->next = send->next;
    send->next = callback;
    ++send_count;
    return RUNTIME_STATUS_OK;
}

WineBridgeNtStatus wire_user_reply_message(WireFrame *frame)
{
    const WireReplyMessageRequest *input = &frame->input.reply_message;
    lock_sends();
    WireSentMessage **link = &sent_messages;
    while (*link && (!matching_wire_send(frame, *link) || (*link)->receiver != frame->connection->thread_id ||
                      !(*link)->delivered || (*link)->removed))
        link = &(*link)->next;
    WireSentMessage *send = *link;
    if (!send) {
        unlock_sends();
        return WINE_BRIDGE_STATUS_INVALID_HANDLE;
    }
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (send->type == WIRE_MESSAGE_CALLBACK) {
        if (!send->replied)
            status = send_callback_result(frame, send, input->result);
        if (status == RUNTIME_STATUS_OK) {
            send->replied = true;
            if (input->remove)
                remove_sent_message(link);
        }
        unlock_sends();
        return wire_status(status);
    }
    if (!send->replied) {
        if (!send->collected)
            status = store_send_payload(send, frame->data);
        if (status == RUNTIME_STATUS_OK) {
            status = complete_windowing_send(frame, send, input->result);
            send->replied = status == RUNTIME_STATUS_OK;
            if (status == RUNTIME_STATUS_NOT_FOUND)
                send->collected = true;
            if (status != RUNTIME_STATUS_OK)
                free_send_payload(send);
        }
    }
    if (input->remove) {
        send->removed = true;
        if (send->collected) {
            uint64_t unused;
            if (send->replied)
                (void)take_windowing_send(frame, send, &unused);
            remove_sent_message(link);
        }
    }
    unlock_sends();
    return wire_status(status);
}

WineBridgeNtStatus wire_user_get_message_result(WireFrame *frame)
{
    lock_sends();
    WireSentMessage **link = find_outgoing_send(frame);
    WireSentMessage *send = *link;
    if (!send) {
        unlock_sends();
        return WINE_BRIDGE_STATUS_INVALID_HANDLE;
    }
    uint64_t result;
    RuntimeStatus status = take_windowing_send(frame, send, &result);
    bool cancel = frame->input.get_message_result.cancel != 0;
    WineBridgeNtStatus answer;
    if (status == RUNTIME_STATUS_BUSY && !cancel && !send_deadline_reached(send)) {
        answer = WIRE_STATUS_PENDING;
    } else if (status == RUNTIME_STATUS_BUSY || send->expired) {
        send->collected = true;
        send->expired = true;
        free_send_payload(send);
        answer = WIRE_STATUS_TIMEOUT;
    } else if (status == RUNTIME_STATUS_OK) {
        frame->output.get_message_result.result = result;
        size_t size = send->payload_size < frame->reply->capacity ? send->payload_size : frame->reply->capacity;
        if (size)
            memcpy(frame->reply->data, send->payload, size);
        frame->reply->size = size;
        send->collected = true;
        free_send_payload(send);
        answer = WINE_BRIDGE_STATUS_SUCCESS;
    } else {
        send->collected = true;
        send->removed = true;
        answer = wire_status(status);
    }
    if (send->collected && send->removed)
        remove_sent_message(link);
    unlock_sends();
    return answer;
}

static WineBridgeNtStatus copy_sent_message(WireFrame *frame, WireSentMessage **link)
{
    WireSentMessage *send = *link;
    const WindowingMessage *message = &send->message;
    WireGetMessageReply *output = &frame->output.get_message;
    output->win = send->user_window;
    output->msg = message->code;
    output->wparam = message->parameter;
    output->lparam = message->detail;
    output->type = send->type;
    output->x = message->x;
    output->y = message->y;
    output->time = (uint32_t)message->time_ms;
    size_t size = send->type == WIRE_MESSAGE_CALLBACK ? 0 : send->payload_size;
    output->total = (uint32_t)size;
    if (size > frame->reply->capacity)
        return WIRE_STATUS_BUFFER_OVERFLOW;
    if (size)
        memcpy(frame->reply->data, send->payload, size);
    frame->reply->size = size;
    send->buffered = false;
    send->delivered = true;
    if (send->type == WIRE_MESSAGE_NOTIFY || send->type == WIRE_MESSAGE_CALLBACK_RESULT)
        remove_sent_message(link);
    else if (send->type != WIRE_MESSAGE_CALLBACK)
        free_send_payload(send);
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static bool discard_expired_send(WireFrame *frame, WireSentMessage **link)
{
    WireSentMessage *send = *link;
    if (!send->expired && !send_deadline_reached(send))
        return false;
    send->expired = true;
    send->removed = true;
    send->buffered = false;
    (void)complete_windowing_send(frame, send, 0);
    if (send->collected) {
        uint64_t unused;
        (void)take_windowing_send(frame, send, &unused);
        remove_sent_message(link);
    }
    return true;
}

static WineBridgeNtStatus take_wire_message(WireFrame *frame, const WindowingMessageFilter *request,
                                           WindowingMessage *result, bool *out_sent)
{
    *out_sent = false;
    for (WireSentMessage **link = &sent_messages; *link; ) {
        WireSentMessage *send = *link;
        if (matching_wire_send(frame, send) && send->receiver == request->thread_id && send->buffered) {
            if (!discard_expired_send(frame, link)) {
                *out_sent = true;
                return copy_sent_message(frame, link);
            }
            if (*link != send)
                continue;
        }
        link = &send->next;
    }
    for (;;) {
        WineBridgeNtStatus answer = wire_call(frame, false, WINDOWING_GET_MESSAGE, request, sizeof(*request),
                                              result, sizeof(*result), NULL);
        if (answer != WINE_BRIDGE_STATUS_SUCCESS || !result->send_token)
            return answer;
        WireSentMessage **link = &sent_messages;
        while (*link && (!matching_wire_send(frame, *link) || (*link)->token != result->send_token))
            link = &(*link)->next;
        if (!*link)
            return WINE_BRIDGE_STATUS_INVALID_HANDLE;
        if (!discard_expired_send(frame, link)) {
            (*link)->message = *result;
            (*link)->buffered = true;
            *out_sent = true;
            return copy_sent_message(frame, link);
        }
    }
}

static RuntimeStatus store_send_payload(WireSentMessage *send, WineBridgeBytes data)
{
    if (data.size > WIRE_SEND_PAYLOAD_LIMIT - send_bytes)
        return RUNTIME_STATUS_LIMIT_REACHED;
    if (data.size) {
        send->payload = malloc(data.size);
        if (!send->payload)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        memcpy(send->payload, data.data, data.size);
        send->payload_size = data.size;
        send_bytes += data.size;
    }
    return RUNTIME_STATUS_OK;
}

WineBridgeNtStatus wire_user_send_message(WireFrame *frame)
{
    const WireSendMessageRequest *input = &frame->input.send_message;
    bool posted = input->type == WIRE_MESSAGE_POSTED;
    bool asynchronous = input->type == WIRE_MESSAGE_NOTIFY || input->type == WIRE_MESSAGE_CALLBACK;
    if (!posted && !asynchronous && input->type != WIRE_MESSAGE_ASCII && input->type != WIRE_MESSAGE_UNICODE &&
        input->type != WIRE_MESSAGE_OTHER_PROCESS)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    WindowingServerMessageRequest request = {
        .thread_id = posted ? input->id : frame->connection->thread_id, .posted = posted,
        .message = {.code = input->msg, .parameter = input->wparam, .detail = input->lparam}
    };
    RuntimeStatus status = wire_user_optional_window(frame, input->win, &request.message.window);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    uint64_t token;
    if (posted)
        return wire_call(frame, false, WINDOWING_SEND_MESSAGE, &request, sizeof(request), &token, sizeof(token), NULL);
    if (request.message.window || !asynchronous) {
        WindowingWindowInfo window;
        status = windowing_get_window(frame->connection->runtime, frame->connection->process, request.message.window, &window);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
        if (input->id != window.window.thread_id)
            return WIRE_STATUS_INVALID_WINDOW_HANDLE;
    }
    uint64_t deadline = UINT64_MAX;
    if (!asynchronous && input->timeout != WIRE_INFINITE) {
        uint64_t now = send_clock_ticks();
        if (now == UINT64_MAX)
            return WINE_BRIDGE_STATUS_IO_DEVICE_ERROR;
        uint64_t duration = input->timeout < 0 ? UINT64_C(0) - (uint64_t)input->timeout : 0;
        deadline = duration > INT64_MAX - now ? INT64_MAX - 1 : now + duration;
    }
    lock_sends();
    if (send_count >= WIRE_SEND_LIMIT) {
        unlock_sends();
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    }
    WireSentMessage *send = calloc(1, sizeof(*send));
    if (!send) {
        unlock_sends();
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    }
    *send = (WireSentMessage){.runtime = frame->connection->runtime, .process_id = wire_pid(frame),
        .sender = request.thread_id, .receiver = input->id, .user_window = input->win,
        .type = input->type, .deadline = deadline};
    status = store_send_payload(send, frame->data);
    WineBridgeNtStatus answer = wire_status(status);
    if (status == RUNTIME_STATUS_OK && asynchronous) {
        request.message.window = 0;
        answer = wire_status(windowing_send_notification(send->runtime, frame->connection->process, send->receiver,
                                                        &request.message, &send->token));
    } else if (status == RUNTIME_STATUS_OK) {
        answer = wire_call(frame, false, WINDOWING_SEND_MESSAGE, &request, sizeof(request), &send->token,
                           sizeof(send->token), NULL);
    }
    if (answer == WINE_BRIDGE_STATUS_SUCCESS) {
        send->next = sent_messages;
        sent_messages = send;
        ++send_count;
    } else {
        free_send_payload(send);
        free(send);
    }
    unlock_sends();
    return answer;
}

WineBridgeNtStatus wire_user_get_message(WireFrame *frame)
{
    const WireGetMessageRequest *input = &frame->input.get_message;
    if (input->internal)
        return WIRE_STATUS_PENDING;
    WindowingMessageFilter request = {
        .thread_id = frame->connection->thread_id, .categories = (input->flags >> WIRE_MESSAGE_QUEUE_SHIFT) &
                                                                 WINDOWING_QUEUE_ALL,
        .first_code = input->get_first, .last_code = input->get_last ? input->get_last : UINT32_MAX,
        .remove = (input->flags & WIRE_MESSAGE_REMOVE) != 0,
        .acknowledge_input = true, .skip_input_id = input->hw_id
    };
    if (input->get_win == UINT32_MAX || input->get_win == 1) {
        request.window = WINDOWING_THREAD_MESSAGES;
    } else {
        RuntimeStatus status = wire_user_optional_window(frame, input->get_win, &request.window);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
    }
    WindowingMessage result;
    bool sent;
    RuntimeStatus status = wire_user_advance_timers(frame->connection->runtime);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    lock_sends();
    WineBridgeNtStatus answer = take_wire_message(frame, &request, &result, &sent);
    unlock_sends();
    if (sent)
        return answer;
    if (answer == WINE_BRIDGE_STATUS_INVALID_HANDLE) {
        RuntimeStatus status = windowing_set_queue_mask(frame->connection->runtime, frame->connection->process,
            request.thread_id, input->wake_mask & WINDOWING_QUEUE_ALL, input->changed_mask & WINDOWING_QUEUE_ALL);
        return status == RUNTIME_STATUS_OK ? WIRE_STATUS_PENDING : wire_status(status);
    }
    if (answer != WINE_BRIDGE_STATUS_SUCCESS)
        return answer;
    WireGetMessageReply *output = &frame->output.get_message;
    status = wire_user_export_window(frame, result.window, &output->win);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    output->msg = result.code;
    output->wparam = result.parameter;
    output->lparam = result.detail;
    output->type = result.input_id ? WIRE_MESSAGE_HARDWARE : WIRE_MESSAGE_POSTED;
    output->x = result.x;
    output->y = result.y;
    output->time = (uint32_t)result.time_ms;
    if (result.input_id) {
        WireHardwareMessageData hardware = {
            .info = result.input_info, .size = sizeof(hardware), .id = result.input_id, .flags = result.input_flags,
            .device = result.category == WINDOWING_QUEUE_KEY ? WIRE_INPUT_DEVICE_KEYBOARD : WIRE_INPUT_DEVICE_MOUSE,
            .origin = result.input_origin
        };
        uint32_t hid[2] = {result.raw_size, 1};
        size_t hid_size = result.raw_size && result.raw_type == WINDOWING_RAW_HID ? sizeof(hid) : 0;
        if (result.raw_size) {
            hardware.size += hid_size + result.raw_size;
            hardware.device = result.raw_type == WINDOWING_RAW_HID ? 0 :
                result.raw_type == WINDOWING_RAW_KEYBOARD ? WIRE_INPUT_DEVICE_KEYBOARD : WIRE_INPUT_DEVICE_MOUSE;
            hardware.raw_input[0] = result.raw_type;
            hardware.raw_input[1] = result.raw_device;
            hardware.raw_input[2] = (uint32_t)result.parameter;
            hardware.raw_input[3] = raw_input_usages[result.raw_type];
        }
        output->total = hardware.size;
        if (frame->reply->capacity < hardware.size)
            return WIRE_STATUS_BUFFER_OVERFLOW;
        memcpy(frame->reply->data, &hardware, sizeof(hardware));
        if (result.raw_size) {
            uint8_t *payload = (uint8_t *)frame->reply->data + sizeof(hardware);
            memcpy(payload, hid, hid_size);
            memcpy(payload + hid_size, result.raw_report, result.raw_size);
        }
        frame->reply->size = hardware.size;
    }
    return WINE_BRIDGE_STATUS_SUCCESS;
}

WineBridgeNtStatus wire_user_update_rawinput_devices(WireFrame *frame)
{
    if (frame->data.size % sizeof(WireRawInputRegistration))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    WireRawInputRegistration selected[WINDOWING_RAW_TYPE_COUNT] = {0}, page = {0};
    for (size_t offset = 0; offset < frame->data.size; offset += sizeof(WireRawInputRegistration)) {
        WireRawInputRegistration entry;
        memcpy(&entry, (const uint8_t *)frame->data.data + offset, sizeof(entry));
        if (entry.usage == WIRE_HID_GENERIC_PAGE && (entry.flags & WIRE_RAW_INPUT_PAGE_ONLY))
            page = entry;
        for (size_t type = 0; type < WINDOWING_RAW_TYPE_COUNT; ++type)
            if (entry.usage == raw_input_usages[type])
                selected[type] = entry;
    }
    const uint32_t handles[WINDOWING_RAW_TYPE_COUNT] = {
        [WINDOWING_RAW_MOUSE] = WIRE_RAW_MOUSE_HANDLE, [WINDOWING_RAW_KEYBOARD] = WIRE_RAW_KEYBOARD_HANDLE,
        [WINDOWING_RAW_HID] = wine_hid_rawinput_handle
    };
    WindowingRawInputRegistration registrations[WINDOWING_RAW_TYPE_COUNT] = {0};
    for (size_t type = 0; type < WINDOWING_RAW_TYPE_COUNT; ++type) {
        WireRawInputRegistration entry = selected[type].usage ? selected[type] : page;
        bool no_legacy = type != WINDOWING_RAW_HID && entry.usage == raw_input_usages[type] &&
                         (entry.flags & WIRE_RAW_INPUT_NO_LEGACY) == WIRE_RAW_INPUT_NO_LEGACY;
        if (entry.usage && !(entry.flags & WIRE_RAW_INPUT_REMOVE) &&
            (!(entry.flags & WIRE_RAW_INPUT_EXCLUDE) || no_legacy)) {
            registrations[type] = (WindowingRawInputRegistration){.device = handles[type], .target = entry.target,
                .input_sink = (entry.flags & WIRE_RAW_INPUT_SINK) != 0, .no_legacy = no_legacy};
        }
    }
    WineBridgeConnection *connection = frame->connection;
    return wire_status(windowing_register_raw_input(connection->runtime, connection->process, registrations));
}

static void pack_raw_input(uint8_t *output, const WindowingMessage *message, uint32_t size, uint32_t header_size)
{
    uint32_t header[] = {message->raw_type, size};
    const uint64_t parameters[] = {message->raw_device, message->parameter};
    const uint32_t hid[] = {message->raw_size, 1};
    memcpy(output, header, sizeof(header));
    size_t handle_size = (header_size - sizeof(header)) / 2;
    for (size_t index = 0; index < sizeof(parameters) / sizeof(*parameters); ++index)
        memcpy(output + sizeof(header) + index * handle_size, &parameters[index], handle_size);
    if (message->raw_type == WINDOWING_RAW_HID) {
        memcpy(output + header_size, hid, sizeof(hid));
        output += sizeof(hid);
    }
    memcpy(output + header_size, message->raw_report, message->raw_size);
}

WineBridgeNtStatus wire_user_get_rawinput_buffer(WireFrame *frame)
{
    enum { RAWINPUT_HEADER_32 = 16, RAWINPUT_HEADER_64 = 24, RAWHID_HEADER = 8 };
    const WireGetRawInputBufferRequest *input = &frame->input.get_rawinput_buffer;
    if (frame->data.size || (input->header_size != RAWINPUT_HEADER_32 && input->header_size != RAWINPUT_HEADER_64))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    WineBridgeConnection *connection = frame->connection;
    const WindowingMessageFilter filter = {.thread_id = connection->thread_id, .categories = WINDOWING_QUEUE_RAW_INPUT,
        .first_code = WINDOWING_WM_INPUT, .last_code = WINDOWING_WM_INPUT};
    size_t alignment = input->header_size == RAWINPUT_HEADER_32 ? 4 : 8;
    size_t capacity = frame->reply->capacity & ~(alignment - 1);
    WireGetRawInputBufferReply *reply = &frame->output.get_rawinput_buffer;
    for (;;) {
        WindowingMessage message;
        RuntimeStatus status = windowing_get_message(connection->runtime, connection->process, &filter, &message);
        if (status == RUNTIME_STATUS_NOT_FOUND)
            return WINE_BRIDGE_STATUS_SUCCESS;
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
        uint32_t size = input->header_size + message.raw_size;
        if (message.raw_type == WINDOWING_RAW_HID)
            size += RAWHID_HEADER;
        if (!input->read_data) {
            reply->next_size = size;
            return WINE_BRIDGE_STATUS_SUCCESS;
        }
        size_t padded_size = (size + alignment - 1) & ~(alignment - 1);
        if (padded_size > capacity - frame->reply->size) {
            reply->next_size = size;
            return reply->count ? WINE_BRIDGE_STATUS_SUCCESS : WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
        }
        status = windowing_accept_input(connection->runtime, connection->process, connection->thread_id, message.input_id);
        if (status != RUNTIME_STATUS_OK)
            return wire_status(status);
        uint8_t *destination = (uint8_t *)frame->reply->data + frame->reply->size;
        pack_raw_input(destination, &message, size, input->header_size);
        memset(destination + size, 0, padded_size - size);
        frame->reply->size += padded_size;
        reply->time = (uint32_t)message.time_ms;
        ++reply->count;
    }
}

WineBridgeNtStatus wire_user_send_hardware_message(WireFrame *frame)
{
    const WireSendHardwareMessageRequest *input = &frame->input.send_hardware_message;
    WindowingHardwareInput hardware = {
        .window = input->window,
        .origin = input->flags & WIRE_HWMSG_INJECTED ? WINDOWING_INPUT_INJECTED : WINDOWING_INPUT_HARDWARE
    };
    if (input->input.type == WIRE_INPUT_MOUSE) {
        const size_t point_size = 2 * sizeof(int32_t);
        if (frame->data.size % point_size || frame->data.size / point_size != input->input.mouse.raw_count)
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        hardware.x = input->input.mouse.x;
        hardware.y = input->input.mouse.y;
        hardware.mouse_data = input->input.mouse.data;
        hardware.flags = input->input.mouse.flags;
        hardware.info = input->input.mouse.info;
        hardware.time = input->input.mouse.time;
    } else if (input->input.type == WIRE_INPUT_KEYBOARD) {
        if (frame->data.size || input->input.keyboard.virtual_key > UINT8_MAX)
            return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
        uint32_t flags = input->input.keyboard.flags;
        hardware.keyboard = true;
        hardware.unicode_packet = (flags & WIRE_KEY_UNICODE) && !input->input.keyboard.virtual_key;
        if (hardware.unicode_packet)
            hardware.unicode = input->input.keyboard.scan;
        hardware.key = (WindowingKeyInput){
            .virtual_key = (uint8_t)input->input.keyboard.virtual_key,
            .scan_code = input->input.keyboard.scan,
            .down = !(flags & WIRE_KEY_UP), .extended = (flags & WIRE_KEY_EXTENDED) != 0
        };
        hardware.info = input->input.keyboard.info;
        hardware.time = input->input.keyboard.time;
    } else {
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    }
    WineBridgeConnection *connection = frame->connection;
    WindowingCursorPosition position = {0};
    RuntimeStatus status = windowing_send_hardware_input(connection->runtime, connection->process,
                                                        connection->thread_id, &hardware, &position);
    WireSendHardwareMessageReply *output = &frame->output.send_hardware_message;
    output->previous_x = position.previous_x;
    output->previous_y = position.previous_y;
    output->x = position.x;
    output->y = position.y;
    return wire_status(status);
}

WineBridgeNtStatus wire_user_change_cursor(WireFrame *frame)
{
    const WireSetCursorRequest *input = &frame->input.set_cursor;
    WindowingCursorChange change = {
        .flags = input->flags, .handle = input->handle, .count = input->show_count, .x = input->x, .y = input->y,
        .clip = {input->clip[0], input->clip[1], input->clip[2], input->clip[3]}
    };
    WindowingCursorResult result;
    WineBridgeConnection *connection = frame->connection;
    RuntimeStatus status = windowing_change_cursor(connection->runtime, connection->process,
                                                   connection->thread_id, &change, &result);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WireSetCursorReply *output = &frame->output.set_cursor;
    output->previous_handle = result.previous_handle;
    output->previous_count = result.previous_count;
    output->previous_x = result.position.previous_x;
    output->previous_y = result.position.previous_y;
    output->x = result.position.x;
    output->y = result.position.y;
    output->clip[0] = result.clip.left;
    output->clip[1] = result.clip.top;
    output->clip[2] = result.clip.right;
    output->clip[3] = result.clip.bottom;
    output->changed = result.changed;
    return WINE_BRIDGE_STATUS_SUCCESS;
}

WineBridgeNtStatus wire_user_caret_request(WireFrame *frame, bool set_window)
{
    WineBridgeConnection *connection = frame->connection;
    WindowingCaret previous = {0};
    RuntimeStatus status;
    if (set_window) {
        const WireSetCaretWindowRequest *request = &frame->input.set_caret_window;
        status = windowing_set_caret_window(connection->runtime, connection->process, connection->thread_id,
                                           request->window, request->width, request->height, &previous);
    } else {
        const WireSetCaretInfoRequest *request = &frame->input.set_caret_info;
        WindowingCaretChange change = {
            .window = request->window, .x = request->x, .y = request->y, .hide_delta = request->hide,
            .state = (WindowingCaretState)request->state, .move = request->flags & WIRE_CARET_POSITION,
            .change_hide = request->flags & WIRE_CARET_HIDE, .change_state = request->flags & WIRE_CARET_STATE
        };
        status = windowing_set_caret_info(connection->runtime, connection->process, connection->thread_id,
                                         &change, &previous);
    }
    frame->output.caret.window = previous.window;
    frame->output.caret.bounds = (WireRectangle){previous.bounds.left, previous.bounds.top,
                                                previous.bounds.right, previous.bounds.bottom};
    frame->output.caret.hide = previous.hide_count;
    frame->output.caret.state = previous.visible;
    return wire_status(status);
}

WineBridgeNtStatus wire_user_set_foreground_window(WireFrame *frame)
{
    WineBridgeConnection *connection = frame->connection;
    const WireSetForegroundWindowRequest *request = &frame->input.set_foreground_window;
    WindowingForegroundChange change;
    RuntimeStatus status = windowing_set_foreground_window(connection->runtime, connection->process,
        connection->thread_id, request->window, request->internal != 0, &change);
    if (status == RUNTIME_STATUS_OK) {
        frame->output.set_foreground_window.previous = change.previous;
        frame->output.set_foreground_window.notify_previous = change.notify_previous;
        frame->output.set_foreground_window.notify_new = change.notify_new;
    }
    return wire_status(status);
}

WineBridgeNtStatus wire_user_set_capture_window(WireFrame *frame)
{
    WineBridgeConnection *connection = frame->connection;
    const WireSetCaptureWindowRequest *request = &frame->input.set_capture_window;
    WindowingCaptureChange change;
    RuntimeStatus status = windowing_set_capture_window(connection->runtime, connection->process,
        connection->thread_id, request->window, request->flags & WIRE_CAPTURE_MENU,
        request->flags & WIRE_CAPTURE_MOVE_SIZE, &change);
    if (status == RUNTIME_STATUS_OK) {
        frame->output.set_capture_window.previous = change.previous;
        frame->output.set_capture_window.window = change.window;
    }
    return wire_status(status);
}

WineBridgeNtStatus wire_user_window_layered_info(WireFrame *frame, bool set)
{
    const WireSetWindowLayeredInfoRequest *request = &frame->input.set_window_layered_info;
    WindowingHandle window;
    RuntimeStatus status = wire_user_optional_window(frame, set ? request->window : frame->input.get_window_layered_info.window,
                                          &window);
    if (status != RUNTIME_STATUS_OK || !window)
        return WIRE_STATUS_INVALID_WINDOW_HANDLE;
    WindowingLayeredAttributes attributes = {0};
    if (set)
        attributes = (WindowingLayeredAttributes){request->color_key, request->alpha, request->flags};
    status = windowing_layered_attributes(frame->connection->runtime, frame->connection->process, window,
                                          set, &attributes);
    if (status == RUNTIME_STATUS_NOT_FOUND)
        return WIRE_STATUS_INVALID_WINDOW_HANDLE;
    if (!set && status == RUNTIME_STATUS_OK) {
        frame->output.get_window_layered_info.color_key = attributes.color_key;
        frame->output.get_window_layered_info.alpha = attributes.alpha;
        frame->output.get_window_layered_info.flags = attributes.flags;
    }
    return wire_status(status);
}
