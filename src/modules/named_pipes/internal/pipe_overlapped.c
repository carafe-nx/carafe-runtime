#include "named_pipes_internal.h"

#include <stdlib.h>

void pipe_endpoint_retain(PipeEndpoint *endpoint)
{
    atomic_fetch_add_explicit(&endpoint->references, 1, memory_order_relaxed);
}

void pipe_endpoint_release(void *context)
{
    PipeEndpoint *endpoint = context;
    if (atomic_fetch_sub_explicit(&endpoint->references, 1, memory_order_acq_rel) == 1) {
        pipe_instance_release(endpoint->instance);
        pipe_runtime_release(endpoint->runtime);
        free(endpoint);
    }
}

void pipe_schedule_ready(PipeEndpoint *endpoint, uint32_t directions)
{
    if (!endpoint || endpoint->closed || !endpoint->overlapped || endpoint->runtime->stopping) {
        return;
    }
    PipeRuntime *runtime = endpoint->runtime;
    if (!endpoint->notification) {
        pipe_endpoint_retain(endpoint);
        *runtime->notification_tail = endpoint;
        runtime->notification_tail = &endpoint->notification_next;
        pthread_cond_signal(&runtime->changed);
    }
    endpoint->notification |= directions;
}

static PipeEndpoint *take_notification(PipeRuntime *runtime)
{
    PipeEndpoint *endpoint = runtime->notifications;
    runtime->notifications = endpoint->notification_next;
    if (!runtime->notifications) {
        runtime->notification_tail = &runtime->notifications;
    }
    endpoint->notification_next = NULL;
    return endpoint;
}

void *pipe_dispatch_readiness(void *context)
{
    PipeRuntime *runtime = context;
    pthread_mutex_lock(&runtime->state_lock);
    for (;;) {
        while (!runtime->notifications && !runtime->stopping) {
            pthread_cond_wait(&runtime->changed, &runtime->state_lock);
        }
        if (!runtime->notifications) {
            break;
        }
        PipeEndpoint *endpoint = take_notification(runtime);
        uint32_t directions = endpoint->notification;
        bool notify = !runtime->stopping && !endpoint->closed;
        endpoint->notification = 0;
        pthread_mutex_unlock(&runtime->state_lock);
        if (notify) {
            async_poller_notify(runtime->poller, endpoint->readiness_id, directions);
        }
        pipe_endpoint_release(endpoint);
        pthread_mutex_lock(&runtime->state_lock);
    }
    pthread_mutex_unlock(&runtime->state_lock);
    return NULL;
}

static AsyncNtStatus start_listener(PipeEndpoint *endpoint)
{
    PipeInstance *instance = endpoint->instance;
    switch (instance->state) {
    case NAMED_PIPE_CONNECTED:
        return NAMED_PIPE_STATUS_PIPE_CONNECTED;
    case NAMED_PIPE_CLOSING:
        return NAMED_PIPE_STATUS_PIPE_CLOSING;
    case NAMED_PIPE_DISCONNECTED:
        instance->state = NAMED_PIPE_LISTENING;
        pthread_cond_broadcast(&endpoint->runtime->available);
        break;
    case NAMED_PIPE_LISTENING:
        break;
    }
    return ASYNC_STATUS_PENDING;
}

static AsyncResult start_operation(void *context, const AsyncOperation *operation)
{
    PipeEndpoint *endpoint = context;
    uint32_t direction = operation->registration.direction;
    AsyncResult result = {.status = ASYNC_STATUS_PENDING};
    pthread_mutex_lock(&endpoint->runtime->state_lock);
    if (endpoint->closed) {
        result.status = NAMED_PIPE_STATUS_INVALID_HANDLE;
    } else if (direction == ASYNC_LISTEN) {
        result.status = start_listener(endpoint);
    } else {
        pipe_schedule_ready(endpoint, direction);
    }
    pthread_mutex_unlock(&endpoint->runtime->state_lock);
    return result;
}

static bool transfer_ready(PipeEndpoint *endpoint, const AsyncRegistration *registration)
{
    AsyncNtStatus connection = pipe_connection_status(endpoint);
    if (!registration->count || connection != ASYNC_STATUS_SUCCESS || !pipe_peer(endpoint)) {
        return true;
    }
    if (registration->direction == ASYNC_READ) {
        return pipe_input(endpoint)->used != 0;
    }
    PipeRing *ring = pipe_output(endpoint);
    if (!endpoint->instance->message_type) {
        return pipe_ring_space(ring) != 0;
    }
    return registration->count > ring->capacity || pipe_ring_space(ring) >= registration->count;
}

static AsyncResult check_readiness(void *context, const AsyncOperation *operation)
{
    PipeEndpoint *endpoint = context;
    AsyncResult result = {.status = ASYNC_STATUS_PENDING};
    pthread_mutex_lock(&endpoint->runtime->state_lock);
    if (!endpoint->closed) {
        if (operation->registration.direction == ASYNC_LISTEN) {
            NamedPipeState state = endpoint->instance->state;
            if (state == NAMED_PIPE_CONNECTED || state == NAMED_PIPE_CLOSING) {
                result.status = ASYNC_STATUS_SUCCESS;
            }
        } else if (transfer_ready(endpoint, &operation->registration)) {
            result.status = ASYNC_STATUS_ALERTED;
        }
    }
    pthread_mutex_unlock(&endpoint->runtime->state_lock);
    return result;
}

static void complete_operation(void *context, const AsyncOperation *operation, const AsyncResult *result)
{
    (void)result;
    PipeEndpoint *endpoint = context;
    pthread_mutex_lock(&endpoint->runtime->state_lock);
    pipe_schedule_ready(endpoint, operation->registration.direction);
    pthread_mutex_unlock(&endpoint->runtime->state_lock);
}

RuntimeStatus pipe_register_async_endpoint(PipeEndpoint *endpoint)
{
    static const AsyncEndpointOps operations = {
        .start = start_operation,
        .ready = check_readiness,
        .complete = complete_operation,
        .release = pipe_endpoint_release
    };
    if (!endpoint->overlapped) {
        return RUNTIME_STATUS_OK;
    }
    uint32_t directions = ((endpoint->access & NAMED_PIPE_READ_ACCESS) ? ASYNC_READ : 0) |
                          ((endpoint->access & NAMED_PIPE_WRITE_ACCESS) ? ASYNC_WRITE : 0) |
                          (endpoint->server ? ASYNC_LISTEN : 0);
    pipe_endpoint_retain(endpoint);
    RuntimeStatus status = async_poller_register(endpoint->runtime->poller, endpoint->process_id,
                                                 endpoint->handle, directions, endpoint->overlapped,
                                                 &operations, endpoint, &endpoint->readiness_id);
    if (status != RUNTIME_STATUS_OK) {
        pipe_endpoint_release(endpoint);
    }
    return status;
}

RuntimeStatus named_pipes_retry(RuntimeContext *context, GuestProcess *process, const AsyncOperation *operation,
                                void *buffer, size_t size, size_t *transferred, AsyncResult *out_result)
{
    if (!operation || !out_result || !transferred || *transferred > size || (!buffer && size) ||
        size != operation->registration.count ||
        (operation->registration.direction != ASYNC_READ && operation->registration.direction != ASYNC_WRITE)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    PipeRuntime *runtime = pipe_runtime_find(context);
    if (!runtime || pthread_mutex_lock(&runtime->state_lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    PipeProcess *binding = pipe_find_process(runtime, process);
    bool authorized = binding && binding->id == operation->process_id;
    pthread_mutex_unlock(&runtime->state_lock);
    if (!authorized) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    ServerHandle handle = operation->registration.handle;
    uint32_t direction = operation->registration.direction;
    void *remaining_buffer = buffer ? (unsigned char *)buffer + *transferred : NULL;
    size_t remaining = size - *transferred;
    *out_result = direction == ASYNC_READ
        ? named_pipes_read(context, process, handle, remaining_buffer, remaining)
        : named_pipes_write(context, process, handle, remaining_buffer, remaining);
    *transferred += (size_t)out_result->information;
    out_result->information = *transferred;
    if (direction == ASYNC_WRITE && out_result->status == ASYNC_STATUS_SUCCESS && *transferred < size) {
        out_result->status = ASYNC_STATUS_PENDING;
    }
    RuntimeStatus status = async_queue_set_result(runtime->queue, operation->process_id, operation->id,
                                                 *out_result, true);
    if (status == RUNTIME_STATUS_OK && out_result->status == ASYNC_STATUS_PENDING) {
        pthread_mutex_lock(&runtime->state_lock);
        pipe_schedule_ready(pipe_find_endpoint(runtime, process, handle), direction);
        pthread_mutex_unlock(&runtime->state_lock);
    }
    return status;
}
