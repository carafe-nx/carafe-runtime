#include "named_pipes_internal.h"
#include "runtime.h"

#include <string.h>

static AsyncNtStatus check_listener(const PipeEndpoint *endpoint)
{
    if (!endpoint) {
        return NAMED_PIPE_STATUS_INVALID_HANDLE;
    }
    if (!endpoint->server) {
        return NAMED_PIPE_STATUS_INVALID_PARAMETER;
    }
    if (endpoint->instance->state == NAMED_PIPE_CONNECTED) {
        return NAMED_PIPE_STATUS_PIPE_CONNECTED;
    }
    if (endpoint->instance->state == NAMED_PIPE_CLOSING) {
        return NAMED_PIPE_STATUS_PIPE_CLOSING;
    }
    return endpoint->overlapped ? ASYNC_STATUS_PENDING : NAMED_PIPE_STATUS_NOT_SUPPORTED;
}

static RuntimeStatus listen_on_pipe(PipeRuntime *runtime, GuestProcess *process, AsyncRegistration registration,
                                    AsyncSubmission *out_submission)
{
    if (pthread_mutex_lock(&runtime->control_lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    pthread_mutex_lock(&runtime->state_lock);
    PipeEndpoint *endpoint = pipe_find_endpoint(runtime, process, registration.handle);
    AsyncNtStatus status = check_listener(endpoint);
    pthread_mutex_unlock(&runtime->state_lock);
    RuntimeStatus dispatch_status = RUNTIME_STATUS_OK;
    if (status == ASYNC_STATUS_PENDING) {
        registration.direction = ASYNC_LISTEN;
        ServerBus *bus = runtime_server_bus(runtime->context);
        ServerRequest request = {ASYNC_OPCODE_REGISTER, &registration, sizeof(registration)};
        ServerReply reply = {out_submission, sizeof(*out_submission), 0};
        dispatch_status = server_bus_dispatch(bus, runtime->context, process, &request, &reply);
        if (dispatch_status == RUNTIME_STATUS_OK && out_submission->result.status == ASYNC_STATUS_PENDING) {
            pthread_mutex_lock(&runtime->state_lock);
            if (endpoint->instance->state == NAMED_PIPE_DISCONNECTED) {
                endpoint->instance->state = NAMED_PIPE_LISTENING;
                pthread_cond_broadcast(&runtime->available);
            }
            pthread_mutex_unlock(&runtime->state_lock);
        }
    } else {
        out_submission->result.status = status;
    }
    pthread_mutex_unlock(&runtime->control_lock);
    return dispatch_status;
}

RuntimeStatus named_pipes_ioctl(RuntimeContext *context, GuestProcess *process,
                                const NamedPipeIoctlRequest *request, NamedPipeIoctlReply *out_reply)
{
    if (!context || !process || !request || !out_reply) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    PipeRuntime *runtime = pipe_runtime_find(context);
    if (!runtime) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    *out_reply = (NamedPipeIoctlReply){0};
    switch (request->code) {
    case NAMED_PIPE_FSCTL_LISTEN:
        return listen_on_pipe(runtime, process, request->registration, &out_reply->submission);
    case NAMED_PIPE_FSCTL_PEEK:
        out_reply->submission.result = pipe_peek(runtime, process, request, &out_reply->peek);
        break;
    case NAMED_PIPE_FSCTL_DISCONNECT:
        out_reply->submission.result.status = pipe_disconnect(runtime, process, request->registration.handle);
        break;
    case NAMED_PIPE_FSCTL_WAIT:
        out_reply->submission.result.status = pipe_wait_available(runtime, request->name, request->timeout_nanoseconds);
        break;
    default:
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus handle_create(RuntimeContext *context, GuestProcess *process,
                                   const ServerRequest *request, ServerReply *reply)
{
    NamedPipeCreateRequest input;
    NamedPipeOpenReply output;
    if (!process || request->size != sizeof(input) || reply->capacity < sizeof(output)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    memcpy(&input, request->data, sizeof(input));
    output = named_pipes_create(context, process, &input);
    memcpy(reply->data, &output, sizeof(output));
    reply->size = sizeof(output);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus handle_set_info(RuntimeContext *context, GuestProcess *process,
                                     const ServerRequest *request, ServerReply *reply)
{
    NamedPipeSetInfoRequest input;
    if (!process || request->size != sizeof(input) || reply->capacity < sizeof(AsyncNtStatus)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    memcpy(&input, request->data, sizeof(input));
    AsyncNtStatus output = named_pipes_set_info(context, process, &input);
    memcpy(reply->data, &output, sizeof(output));
    reply->size = sizeof(output);
    return RUNTIME_STATUS_OK;
}

int pipe_register_handlers(ServerBus *bus, HotPath *hot_path)
{
    (void)hot_path;
    RuntimeStatus status = server_bus_register_handler(bus, NAMED_PIPE_OPCODE_CREATE, handle_create);
    if (status == RUNTIME_STATUS_OK) {
        status = server_bus_register_handler(bus, NAMED_PIPE_OPCODE_SET_INFO, handle_set_info);
    }
    return status;
}
