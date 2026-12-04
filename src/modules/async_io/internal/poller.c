#include "async_internal.h"

#include <stdlib.h>

enum {
    ASYNC_ENDPOINT_DIRECTIONS = ASYNC_READ | ASYNC_WRITE | ASYNC_LISTEN,
    ASYNC_COMPLETION_MODES = ASYNC_SKIP_COMPLETION_PORT_ON_SUCCESS | ASYNC_SKIP_USER_EVENT_ON_IMMEDIATE_SUCCESS
};

AsyncEndpoint *async_find_endpoint(AsyncPoller *poller, uint32_t process_id, ServerHandle handle)
{
    for (AsyncEndpoint *endpoint = poller->endpoints; endpoint; endpoint = endpoint->next) {
        if (endpoint->process_id == process_id && endpoint->handle == handle) {
            return endpoint;
        }
    }
    return NULL;
}

void async_release_endpoint(AsyncEndpoint *endpoint)
{
    if (atomic_fetch_sub_explicit(&endpoint->references, 1, memory_order_acq_rel) != 1) {
        return;
    }
    if (endpoint->operations.release) {
        endpoint->operations.release(endpoint->context);
    }
    io_completion_port_release(endpoint->port);
    free(endpoint);
}

static AsyncEndpoint **find_endpoint_id(AsyncPoller *poller, AsyncEndpointId id)
{
    for (AsyncEndpoint **link = &poller->endpoints; *link; link = &(*link)->next) {
        if ((*link)->id == id) {
            return link;
        }
    }
    return NULL;
}

static RuntimeStatus register_endpoint(AsyncPoller *poller, AsyncEndpoint *endpoint, AsyncEndpointId *out_id)
{
    if (poller->queue->closing) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    if (async_find_endpoint(poller, endpoint->process_id, endpoint->handle)) {
        return RUNTIME_STATUS_ALREADY_EXISTS;
    }
    if (poller->last_id == UINT64_MAX) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    endpoint->id = ++poller->last_id;
    endpoint->next = poller->endpoints;
    poller->endpoints = endpoint;
    *out_id = endpoint->id;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus async_poller_register(AsyncPoller *poller, uint32_t process_id, ServerHandle handle,
                                     uint32_t directions, bool overlapped, const AsyncEndpointOps *operations,
                                     void *endpoint_context, AsyncEndpointId *out_id)
{
    if (!poller || !process_id || !handle || !directions || (directions & ~ASYNC_ENDPOINT_DIRECTIONS) ||
        !operations || !operations->ready || !out_id) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }

    AsyncEndpoint *endpoint = malloc(sizeof(*endpoint));
    if (!endpoint) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    *endpoint = (AsyncEndpoint){.process_id = process_id, .handle = handle, .directions = directions,
                               .overlapped = overlapped, .operations = *operations, .context = endpoint_context};
    atomic_init(&endpoint->references, 1);
    if (pthread_mutex_lock(&poller->queue->lock)) {
        free(endpoint);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    RuntimeStatus status = register_endpoint(poller, endpoint, out_id);
    pthread_mutex_unlock(&poller->queue->lock);
    if (status != RUNTIME_STATUS_OK) {
        free(endpoint);
    }
    return status;
}

RuntimeStatus async_poller_unregister(AsyncPoller *poller, AsyncEndpointId id)
{
    if (!poller || !id) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }

    AsyncQueue *queue = poller->queue;
    if (pthread_mutex_lock(&queue->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    AsyncEndpoint **endpoint_link = find_endpoint_id(poller, id);
    if (!endpoint_link) {
        pthread_mutex_unlock(&queue->lock);
        return RUNTIME_STATUS_NOT_FOUND;
    }

    AsyncEndpoint *endpoint = *endpoint_link;
    *endpoint_link = endpoint->next;
    endpoint->retired = true;
    AsyncCompletionList completions = {.tail = &completions.head};
    async_abort_queued_endpoint_operations(queue, endpoint, &completions);
    pthread_mutex_unlock(&queue->lock);
    RuntimeStatus status = async_deliver_completions(queue, &completions);
    async_release_endpoint(endpoint);
    return status;
}

static PendingAsyncOperation *dispatch_endpoint(AsyncQueue *queue, AsyncEndpoint *endpoint,
                                                 uint32_t *directions, AsyncCompletionList *completions)
{
    for (PendingAsyncOperation **link = &queue->head; *link && *directions;) {
        PendingAsyncOperation *pending = *link;
        uint32_t direction = pending->operation.registration.direction;
        if (pending->endpoint != endpoint || !(*directions & direction)) {
            link = &pending->next;
            continue;
        }
        *directions &= ~direction;
        if (pending->state != ASYNC_OPERATION_WAITING) {
            link = &pending->next;
            continue;
        }

        AsyncResult result = endpoint->operations.ready(endpoint->context, &pending->operation);
        if (result.status == ASYNC_STATUS_ALERTED) {
            pending->state = ASYNC_OPERATION_READY;
            pending->result = result;
            atomic_fetch_add_explicit(&queue->ready_count, 1, memory_order_relaxed);
            if (pending->delivery.wake_system_apc) {
                ++pending->wake_count;
                return pending;
            }
        } else if (result.status != ASYNC_STATUS_PENDING) {
            async_finish_operation(queue, link, result, false, completions);
            continue;
        }
        link = &pending->next;
    }
    *directions = 0;
    return NULL;
}

RuntimeStatus async_poller_notify(AsyncPoller *poller, AsyncEndpointId id, uint32_t directions)
{
    if (!poller || !id || !directions || (directions & ~ASYNC_ENDPOINT_DIRECTIONS)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    AsyncQueue *queue = poller->queue;
    RuntimeStatus status = RUNTIME_STATUS_OK;
    bool found_endpoint = false;
    while (directions) {
        if (pthread_mutex_lock(&queue->lock)) {
            return RUNTIME_STATUS_INTERNAL_ERROR;
        }
        AsyncEndpoint **link = find_endpoint_id(poller, id);
        AsyncCompletionList completions = {.tail = &completions.head};
        PendingAsyncOperation *wake = link ? dispatch_endpoint(queue, *link, &directions, &completions) : NULL;
        bool endpoint_active = link != NULL;
        found_endpoint |= endpoint_active;
        pthread_mutex_unlock(&queue->lock);
        RuntimeStatus delivery = async_deliver_completions(queue, &completions);
        if (status == RUNTIME_STATUS_OK) {
            status = delivery;
        }
        if (wake) {
            delivery = async_deliver_wake(queue, wake);
            if (status == RUNTIME_STATUS_OK) {
                status = delivery;
            }
        }
        if (!endpoint_active) {
            break;
        }
    }
    if (!found_endpoint) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    return status;
}

static RuntimeStatus associate_endpoint_port(AsyncEndpoint *endpoint, IoCompletionPort *port, uint64_t key)
{
    if (!endpoint) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    if (!endpoint->overlapped) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (endpoint->port) {
        return RUNTIME_STATUS_ALREADY_EXISTS;
    }

    RuntimeStatus status = io_completion_port_retain_open(port);
    if (status == RUNTIME_STATUS_OK) {
        endpoint->port = port;
        endpoint->completion_key = key;
    }
    return status;
}

RuntimeStatus async_queue_associate_port(AsyncQueue *queue, uint32_t process_id, ServerHandle handle,
                                         IoCompletionPort *port, uint64_t key)
{
    if (!queue || !process_id || !handle || !port) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&queue->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }

    AsyncEndpoint *endpoint = async_find_endpoint(&queue->poller, process_id, handle);
    RuntimeStatus status = associate_endpoint_port(endpoint, port, key);
    pthread_mutex_unlock(&queue->lock);
    return status;
}

RuntimeStatus async_queue_set_completion_mode(AsyncQueue *queue, uint32_t process_id, ServerHandle handle,
                                               uint32_t flags)
{
    if (!queue || !process_id || !handle || (flags & ~ASYNC_COMPLETION_MODES)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&queue->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }

    AsyncEndpoint *endpoint = async_find_endpoint(&queue->poller, process_id, handle);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (endpoint) {
        status = endpoint->overlapped ? RUNTIME_STATUS_OK : RUNTIME_STATUS_INVALID_ARGUMENT;
        if (status == RUNTIME_STATUS_OK) {
            endpoint->completion_flags |= flags;
        }
    }
    pthread_mutex_unlock(&queue->lock);
    return status;
}

RuntimeStatus async_queue_post_completion(AsyncQueue *queue, uint32_t process_id, ServerHandle handle,
                                           uint64_t value, AsyncResult result, bool was_pending)
{
    if (!queue || !process_id || !handle || result.status == ASYNC_STATUS_PENDING ||
        result.status == ASYNC_STATUS_ALERTED) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&queue->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }

    AsyncEndpoint *endpoint = async_find_endpoint(&queue->poller, process_id, handle);
    if (!endpoint || !endpoint->port || !async_should_post(result, was_pending, endpoint->completion_flags)) {
        RuntimeStatus status = endpoint ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_FOUND;
        pthread_mutex_unlock(&queue->lock);
        return status;
    }
    IoCompletionPort *port = endpoint->port;
    IoCompletionPacket packet = {endpoint->completion_key, value, result};
    RuntimeStatus status = io_completion_port_retain(port);
    pthread_mutex_unlock(&queue->lock);
    if (status == RUNTIME_STATUS_OK) {
        status = io_completion_port_post(port, &packet);
        io_completion_port_release(port);
    }
    return status;
}
