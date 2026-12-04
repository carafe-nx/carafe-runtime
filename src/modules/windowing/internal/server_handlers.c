#include "windowing_internal.h"

typedef union WindowingRequestPayload {
    WindowingServerQueueRequest queue;
    WindowingServerMessageRequest message;
    WindowingServerReplyRequest reply;
    WindowingServerThreadRequest thread;
    WindowingServerNamedRequest named;
    WindowingServerPositionRequest position;
    WindowingMessageFilter filter;
    WindowingTimer timer;
    WindowingCreateWindow create_window;
    WindowingInvalidation invalidate;
    WindowingHandle handle;
} WindowingRequestPayload;

typedef union WindowingReplyPayload {
    ServerObject *waitable;
    WindowingQueueStatus queue;
    WindowingMessage message;
    uint64_t value;
    WindowingHandle handle;
    WindowingPaint paint;
    WindowingWindowInfo window;
} WindowingReplyPayload;

typedef struct WindowingBinding {
    WindowingOpcode opcode;
    size_t input_size, output_size;
} WindowingBinding;

static const WindowingBinding bindings[] = {
    { WINDOWING_GET_QUEUE_WAITABLE, sizeof(WindowingServerThreadRequest), sizeof(ServerObject *) },
    { WINDOWING_SET_QUEUE_MASK, sizeof(WindowingServerQueueRequest), 0 },
    { WINDOWING_GET_QUEUE_STATUS, sizeof(WindowingServerQueueRequest), sizeof(WindowingQueueStatus) },
    { WINDOWING_SEND_MESSAGE, sizeof(WindowingServerMessageRequest), sizeof(uint64_t) },
    { WINDOWING_POST_QUIT, sizeof(WindowingServerThreadRequest), 0 },
    { WINDOWING_GET_MESSAGE, sizeof(WindowingMessageFilter), sizeof(WindowingMessage) },
    { WINDOWING_REPLY_MESSAGE, sizeof(WindowingServerReplyRequest), 0 },
    { WINDOWING_GET_MESSAGE_REPLY, sizeof(WindowingServerReplyRequest), sizeof(uint64_t) },
    { WINDOWING_SET_TIMER, sizeof(WindowingTimer), sizeof(uint64_t) },
    { WINDOWING_KILL_TIMER, sizeof(WindowingTimer), 0 },
    { WINDOWING_CREATE_WINDOW, sizeof(WindowingCreateWindow), sizeof(WindowingHandle) },
    { WINDOWING_DESTROY_WINDOW, sizeof(WindowingHandle), 0 },
    { WINDOWING_GET_WINDOW_TREE, sizeof(WindowingHandle), sizeof(WindowingWindowInfo) },
    { WINDOWING_POSITION_WINDOW, sizeof(WindowingServerPositionRequest), 0 },
    { WINDOWING_GET_UPDATE_REGION, sizeof(WindowingHandle), sizeof(WindowingPaint) },
    { WINDOWING_REDRAW_WINDOW, sizeof(WindowingInvalidation), 0 },
    { WINDOWING_CREATE_STATION, sizeof(WindowingServerNamedRequest), sizeof(WindowingHandle) },
    { WINDOWING_OPEN_STATION, sizeof(WindowingServerNamedRequest), sizeof(WindowingHandle) },
    { WINDOWING_GET_PROCESS_STATION, 0, sizeof(WindowingHandle) },
    { WINDOWING_SET_PROCESS_STATION, sizeof(WindowingHandle), 0 },
    { WINDOWING_CREATE_DESKTOP, sizeof(WindowingServerNamedRequest), sizeof(WindowingHandle) },
    { WINDOWING_OPEN_DESKTOP, sizeof(WindowingServerNamedRequest), sizeof(WindowingHandle) },
    { WINDOWING_GET_THREAD_DESKTOP, sizeof(WindowingServerThreadRequest), sizeof(WindowingHandle) },
    { WINDOWING_SET_THREAD_DESKTOP, sizeof(WindowingServerThreadRequest), 0 }
};

static RuntimeStatus dispatch_queue(RuntimeContext *context, GuestProcess *process, WindowingOpcode opcode,
                                    const WindowingRequestPayload *input, WindowingReplyPayload *output)
{
    switch (opcode) {
    case WINDOWING_GET_QUEUE_WAITABLE:
        return windowing_get_queue_waitable(context, process, input->thread.thread_id, &output->waitable);
    case WINDOWING_SET_QUEUE_MASK:
        return windowing_set_queue_mask(context, process, input->queue.thread_id,
                                        input->queue.wake_mask, input->queue.changed_mask);
    case WINDOWING_GET_QUEUE_STATUS:
        return windowing_get_queue_status(context, process, input->queue.thread_id,
                                          input->queue.acknowledge_mask, &output->queue);
    case WINDOWING_SEND_MESSAGE:
        if (input->message.posted) {
            output->value = 0;
            return windowing_post_message(context, process, input->message.thread_id, &input->message.message);
        }
        return windowing_send_message(context, process, input->message.thread_id, &input->message.message, &output->value);
    case WINDOWING_POST_QUIT:
        return windowing_post_quit(context, process, input->thread.thread_id, input->thread.exit_code);
    case WINDOWING_GET_MESSAGE:
        return windowing_get_message(context, process, &input->filter, &output->message);
    case WINDOWING_REPLY_MESSAGE:
        return windowing_reply_message(context, process, input->reply.thread_id, input->reply.token, input->reply.result);
    case WINDOWING_GET_MESSAGE_REPLY:
        return windowing_take_send_result(context, process, input->reply.thread_id, input->reply.token, &output->value);
    case WINDOWING_SET_TIMER:
        return windowing_set_timer(context, process, &input->timer, &output->value);
    case WINDOWING_KILL_TIMER:
        return windowing_kill_timer(context, process, input->timer.thread_id, input->timer.window, input->timer.identifier);
    default:
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
}

static RuntimeStatus dispatch_window(RuntimeContext *context, GuestProcess *process, WindowingOpcode opcode,
                                     const WindowingRequestPayload *input, WindowingReplyPayload *output)
{
    switch (opcode) {
    case WINDOWING_CREATE_WINDOW:
        return windowing_create_window(context, process, &input->create_window, &output->handle);
    case WINDOWING_DESTROY_WINDOW:
        return windowing_destroy_window(context, process, input->handle);
    case WINDOWING_GET_WINDOW_TREE:
        return windowing_get_window(context, process, input->handle, &output->window);
    case WINDOWING_POSITION_WINDOW:
        return windowing_position_window(context, process, input->position.window,
                                         input->position.bounds, input->position.visible);
    case WINDOWING_GET_UPDATE_REGION:
        return windowing_take_paint(context, process, input->handle, &output->paint);
    case WINDOWING_REDRAW_WINDOW:
        return windowing_invalidate(context, process, &input->invalidate);
    default:
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
}

static RuntimeStatus dispatch_scope(RuntimeContext *context, GuestProcess *process, WindowingOpcode opcode,
                                    const WindowingRequestPayload *input, WindowingReplyPayload *output)
{
    switch (opcode) {
    case WINDOWING_CREATE_STATION:
    case WINDOWING_OPEN_STATION:
        return windowing_station(context, process, input->named.name, opcode == WINDOWING_CREATE_STATION, &output->handle);
    case WINDOWING_CREATE_DESKTOP:
    case WINDOWING_OPEN_DESKTOP:
        return windowing_desktop(context, process, input->named.station, input->named.name,
                                opcode == WINDOWING_CREATE_DESKTOP, &output->handle);
    case WINDOWING_GET_PROCESS_STATION:
    case WINDOWING_GET_THREAD_DESKTOP: {
        WindowingDesktopScope scope;
        uint32_t thread_id = opcode == WINDOWING_GET_THREAD_DESKTOP ? input->thread.thread_id : 0;
        RuntimeStatus status = windowing_get_scope(context, process, thread_id, &scope);
        if (status == RUNTIME_STATUS_OK) {
            output->handle = opcode == WINDOWING_GET_THREAD_DESKTOP ? scope.desktop : scope.station;
        }
        return status;
    }
    case WINDOWING_SET_PROCESS_STATION:
        return windowing_select_station(context, process, input->handle);
    case WINDOWING_SET_THREAD_DESKTOP:
        return windowing_select_desktop(context, process, input->thread.thread_id, input->thread.handle);
    default:
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
}

static RuntimeStatus dispatch_payload(RuntimeContext *context, GuestProcess *process, WindowingOpcode opcode,
                                      const WindowingRequestPayload *input, WindowingReplyPayload *output)
{
    if (opcode <= WINDOWING_KILL_TIMER) {
        return dispatch_queue(context, process, opcode, input, output);
    }
    if (opcode <= WINDOWING_REDRAW_WINDOW) {
        return dispatch_window(context, process, opcode, input, output);
    }
    return dispatch_scope(context, process, opcode, input, output);
}

static const WindowingBinding *find_binding(uint32_t opcode)
{
    for (size_t index = 0; index < sizeof(bindings) / sizeof(bindings[0]); ++index) {
        if (bindings[index].opcode == opcode) {
            return &bindings[index];
        }
    }
    return NULL;
}

static RuntimeStatus dispatch(RuntimeContext *context, GuestProcess *process, const ServerRequest *request,
                              ServerReply *reply)
{
    const WindowingBinding *binding = find_binding(request->opcode);
    if (!binding || request->size != binding->input_size || reply->capacity < binding->output_size) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingRequestPayload input = {0};
    WindowingReplyPayload output = {0};
    if (binding->input_size) {
        memcpy(&input, request->data, binding->input_size);
    }
    RuntimeStatus status = dispatch_payload(context, process, binding->opcode, &input, &output);
    bool existing_scope = status == RUNTIME_STATUS_ALREADY_EXISTS &&
                          (binding->opcode == WINDOWING_CREATE_STATION || binding->opcode == WINDOWING_CREATE_DESKTOP);
    if (binding->output_size && (status == RUNTIME_STATUS_OK || existing_scope)) {
        memcpy(reply->data, &output, binding->output_size);
        reply->size = binding->output_size;
    }
    return status;
}

int windowing_register_handlers(ServerBus *bus, HotPath *hot_path)
{
    (void)hot_path;
    for (size_t index = 0; index < sizeof(bindings) / sizeof(bindings[0]); ++index) {
        RuntimeStatus status = server_bus_register_handler(bus, bindings[index].opcode, dispatch);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
    }
    return RUNTIME_STATUS_OK;
}
