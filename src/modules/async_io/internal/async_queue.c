#include "async_internal.h"

#include <stdlib.h>

enum { ASYNC_NT_SEVERITY_SHIFT = 30, ASYNC_NT_SEVERITY_ERROR = 3 };

static bool async_failed(AsyncResult result)
{
    return (result.status >> ASYNC_NT_SEVERITY_SHIFT) == ASYNC_NT_SEVERITY_ERROR;
}

bool async_should_post(AsyncResult result, bool was_pending, uint32_t flags)
{
    return was_pending || (!async_failed(result) && !(flags & ASYNC_SKIP_COMPLETION_PORT_ON_SUCCESS));
}

static RuntimeStatus deliver_notifications(PendingAsyncOperation *pending, const AsyncResult *result)
{
    const AsyncOperation *operation = &pending->operation;
    const AsyncRegistration *registration = &operation->registration;
    void *context = pending->delivery_context;
    RuntimeStatus status = RUNTIME_STATUS_OK;

    if (!pending->was_pending && async_failed(*result)) {
        return status;
    }

    if (registration->apc) {
        pending->delivery->queue_user_apc(context, operation, result);
    } else if (registration->apc_context && pending->port &&
               async_should_post(*result, pending->was_pending, pending->completion_flags)) {
        IoCompletionPacket packet = {pending->completion_key, registration->apc_context, *result};
        status = io_completion_port_post(pending->port, &packet);
        if (status == RUNTIME_STATUS_NOT_FOUND) {
            status = RUNTIME_STATUS_OK;
        }
    }

    if (registration->event &&
        (pending->was_pending || !(pending->completion_flags & ASYNC_SKIP_USER_EVENT_ON_IMMEDIATE_SUCCESS))) {
        pending->delivery->signal_event(context, operation);
    }
    return status;
}

RuntimeStatus async_finish_operation(AsyncQueue *queue, PendingAsyncOperation **link, AsyncResult result)
{
    PendingAsyncOperation *pending = *link;
    *link = pending->next;
    if (!*link) {
        queue->tail = link;
    }

    const AsyncOperation *operation = &pending->operation;
    AsyncEndpoint *endpoint = pending->endpoint;
    if (operation->registration.iosb) {
        pending->delivery->write_iosb(pending->delivery_context, operation, &result);
    }
    if (endpoint->operations.complete) {
        endpoint->operations.complete(endpoint->context, operation, &result);
    }

    RuntimeStatus status = deliver_notifications(pending, &result);
    io_completion_port_release(pending->port);
    async_release_endpoint_operation(endpoint);
    free(pending);
    return status;
}

static RuntimeStatus abort_operation(AsyncQueue *queue, PendingAsyncOperation **link, AsyncNtStatus status)
{
    PendingAsyncOperation *pending = *link;
    AsyncEndpoint *endpoint = pending->endpoint;
    if (endpoint->operations.cancel) {
        endpoint->operations.cancel(endpoint->context, &pending->operation);
    }
    return async_finish_operation(queue, link, (AsyncResult){.status = status});
}

static void record_abort(AsyncQueue *queue, PendingAsyncOperation **link, AsyncNtStatus result,
                         RuntimeStatus *status, size_t *count)
{
    RuntimeStatus delivery = abort_operation(queue, link, result);
    if (*status == RUNTIME_STATUS_OK) {
        *status = delivery;
    }
    ++*count;
}

static AsyncNtStatus endpoint_close_status(const PendingAsyncOperation *pending)
{
    return pending->operation.registration.direction == ASYNC_LISTEN ? ASYNC_STATUS_CANCELLED
                                                                     : ASYNC_STATUS_HANDLES_CLOSED;
}

RuntimeStatus async_abort_queued_endpoint_operations(AsyncQueue *queue, AsyncEndpoint *endpoint)
{
    RuntimeStatus status = RUNTIME_STATUS_OK;
    size_t count = 0;
    for (PendingAsyncOperation **link = &queue->head; *link;) {
        if ((*link)->endpoint == endpoint && (*link)->state != ASYNC_OPERATION_RUNNING) {
            record_abort(queue, link, endpoint_close_status(*link), &status, &count);
        } else {
            link = &(*link)->next;
        }
    }
    return status;
}

RuntimeStatus async_queue_create(AsyncQueue **out_queue)
{
    if (!out_queue) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }

    AsyncQueue *queue = calloc(1, sizeof(*queue));
    if (!queue) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    if (pthread_mutex_init(&queue->lock, NULL)) {
        free(queue);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    queue->poller.queue = queue;
    queue->tail = &queue->head;
    *out_queue = queue;
    return RUNTIME_STATUS_OK;
}

void async_queue_destroy(AsyncQueue *queue)
{
    if (!queue) {
        return;
    }
    while (queue->head) {
        abort_operation(queue, &queue->head, ASYNC_STATUS_CANCELLED);
    }
    while (queue->poller.endpoints) {
        AsyncEndpoint *endpoint = queue->poller.endpoints;
        queue->poller.endpoints = endpoint->next;
        async_retire_endpoint(endpoint);
    }
    pthread_mutex_destroy(&queue->lock);
    free(queue);
}

AsyncPoller *async_queue_poller(AsyncQueue *queue)
{
    return queue ? &queue->poller : NULL;
}

static bool valid_delivery(const AsyncRegistration *registration, const AsyncDeliveryOps *delivery)
{
    return (!registration->iosb || (delivery && delivery->write_iosb)) &&
           (!registration->event || (delivery && delivery->reset_event && delivery->signal_event)) &&
           (!registration->apc || (delivery && delivery->queue_user_apc));
}

static bool has_predecessor(const AsyncQueue *queue, const PendingAsyncOperation *pending)
{
    for (const PendingAsyncOperation *earlier = queue->head; earlier; earlier = earlier->next) {
        if (earlier->endpoint == pending->endpoint &&
            earlier->operation.registration.direction == pending->operation.registration.direction) {
            return true;
        }
    }
    return false;
}

static RuntimeStatus submit_operation(AsyncQueue *queue, PendingAsyncOperation *pending,
                                       AsyncSubmission *out_submission)
{
    const AsyncOperation *operation = &pending->operation;
    AsyncEndpoint *endpoint = pending->endpoint;
    if (operation->registration.event) {
        pending->delivery->reset_event(pending->delivery_context, operation);
    }

    AsyncResult result = {.status = ASYNC_STATUS_PENDING};
    if (endpoint->operations.start && !has_predecessor(queue, pending)) {
        result = endpoint->operations.start(endpoint->context, operation);
    }

    PendingAsyncOperation **link = queue->tail;
    *link = pending;
    queue->tail = &pending->next;
    ++endpoint->operation_count;
    *out_submission = (AsyncSubmission){.result = result};
    if (result.status != ASYNC_STATUS_PENDING && result.status != ASYNC_STATUS_ALERTED) {
        return async_finish_operation(queue, link, result);
    }

    pending->was_pending = result.status == ASYNC_STATUS_PENDING;
    pending->state = pending->was_pending ? ASYNC_OPERATION_WAITING : ASYNC_OPERATION_RUNNING;
    pending->result = result;
    out_submission->id = operation->id;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus register_operation(AsyncQueue *queue, uint32_t process_id,
                                        const AsyncRegistration *registration, const AsyncDeliveryOps *delivery,
                                        void *delivery_context, AsyncSubmission *out_submission)
{
    AsyncEndpoint *endpoint = async_find_endpoint(&queue->poller, process_id, registration->handle);
    if (!endpoint) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    if (!(endpoint->directions & registration->direction)) {
        return RUNTIME_STATUS_PERMISSION_DENIED;
    }
    if (queue->last_id == UINT64_MAX) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }

    PendingAsyncOperation *pending = calloc(1, sizeof(*pending));
    if (!pending) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    if (endpoint->port) {
        RuntimeStatus status = io_completion_port_retain(endpoint->port);
        if (status != RUNTIME_STATUS_OK) {
            free(pending);
            return status;
        }
    }

    pending->operation = (AsyncOperation){++queue->last_id, process_id, *registration};
    pending->endpoint = endpoint;
    pending->port = endpoint->port;
    pending->completion_key = endpoint->completion_key;
    pending->completion_flags = endpoint->completion_flags;
    pending->delivery_context = delivery_context;
    pending->delivery = delivery;
    return submit_operation(queue, pending, out_submission);
}

RuntimeStatus async_queue_register(AsyncQueue *queue, uint32_t process_id,
                                    const AsyncRegistration *registration, const AsyncDeliveryOps *delivery,
                                    void *delivery_context, AsyncSubmission *out_submission)
{
    if (!queue || !process_id || !registration || !registration->handle || !registration->thread_id ||
        !out_submission || !valid_delivery(registration, delivery)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    uint32_t direction = registration->direction;
    if (direction != ASYNC_READ && direction != ASYNC_WRITE && direction != ASYNC_LISTEN) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&queue->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }

    RuntimeStatus status = register_operation(queue, process_id, registration, delivery,
                                               delivery_context, out_submission);
    pthread_mutex_unlock(&queue->lock);
    return status;
}

static PendingAsyncOperation **find_operation(AsyncQueue *queue, uint32_t process_id, AsyncOperationId id)
{
    for (PendingAsyncOperation **link = &queue->head; *link; link = &(*link)->next) {
        const AsyncOperation *operation = &(*link)->operation;
        if (operation->id == id && operation->process_id == process_id) {
            return link;
        }
    }
    return NULL;
}

RuntimeStatus async_queue_get_result(AsyncQueue *queue, uint32_t process_id, AsyncOperationId id,
                                      AsyncResult *out_result)
{
    if (!queue || !process_id || !id || !out_result) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&queue->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }

    PendingAsyncOperation **link = find_operation(queue, process_id, id);
    if (link) {
        *out_result = (*link)->result;
    }
    RuntimeStatus status = link ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_FOUND;
    pthread_mutex_unlock(&queue->lock);
    return status;
}

static RuntimeStatus apply_result(AsyncQueue *queue, PendingAsyncOperation **link, AsyncResult result,
                                  bool mark_pending)
{
    if (!link) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    if ((*link)->state != ASYNC_OPERATION_RUNNING) {
        return RUNTIME_STATUS_BUSY;
    }
    if (result.status != ASYNC_STATUS_PENDING) {
        (*link)->was_pending |= mark_pending;
        return async_finish_operation(queue, link, result);
    }
    if ((*link)->endpoint->retired) {
        (*link)->was_pending = true;
        return abort_operation(queue, link, endpoint_close_status(*link));
    }
    (*link)->state = ASYNC_OPERATION_WAITING;
    (*link)->was_pending = true;
    (*link)->result = result;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus async_queue_set_result(AsyncQueue *queue, uint32_t process_id, AsyncOperationId id,
                                      AsyncResult result, bool mark_pending)
{
    if (!queue || !process_id || !id || result.status == ASYNC_STATUS_ALERTED) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&queue->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }

    RuntimeStatus status = apply_result(queue, find_operation(queue, process_id, id), result, mark_pending);
    pthread_mutex_unlock(&queue->lock);
    return status;
}

RuntimeStatus async_queue_take_ready(AsyncQueue *queue, uint32_t process_id, uint32_t thread_id,
                                      AsyncOperation *out_operation, AsyncResult *out_result)
{
    if (!queue || !process_id || !thread_id || !out_operation || !out_result) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&queue->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }

    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    for (PendingAsyncOperation *pending = queue->head; pending; pending = pending->next) {
        const AsyncOperation *operation = &pending->operation;
        if (pending->state == ASYNC_OPERATION_READY && operation->process_id == process_id &&
            operation->registration.thread_id == thread_id) {
            pending->state = ASYNC_OPERATION_RUNNING;
            *out_operation = *operation;
            *out_result = pending->result;
            status = RUNTIME_STATUS_OK;
            break;
        }
    }
    pthread_mutex_unlock(&queue->lock);
    return status;
}

static bool matches_cancel(const PendingAsyncOperation *pending, uint32_t process_id, ServerHandle handle,
                           uint64_t iosb, uint32_t thread_id)
{
    const AsyncRegistration *registration = &pending->operation.registration;
    return pending->state != ASYNC_OPERATION_RUNNING && pending->operation.process_id == process_id &&
           registration->handle == handle && (!iosb || registration->iosb == iosb) &&
           (!thread_id || registration->thread_id == thread_id);
}

RuntimeStatus async_queue_cancel(AsyncQueue *queue, uint32_t process_id, ServerHandle handle,
                                  uint64_t iosb, uint32_t thread_id, size_t *out_count)
{
    if (!queue || !process_id || !handle || !out_count) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&queue->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }

    RuntimeStatus status = RUNTIME_STATUS_OK;
    *out_count = 0;
    for (PendingAsyncOperation **link = &queue->head; *link;) {
        if (matches_cancel(*link, process_id, handle, iosb, thread_id)) {
            record_abort(queue, link, ASYNC_STATUS_CANCELLED, &status, out_count);
        } else {
            link = &(*link)->next;
        }
    }
    pthread_mutex_unlock(&queue->lock);
    return *out_count ? status : RUNTIME_STATUS_NOT_FOUND;
}

static void remove_process_endpoints(AsyncPoller *poller, uint32_t process_id)
{
    for (AsyncEndpoint **link = &poller->endpoints; *link;) {
        AsyncEndpoint *endpoint = *link;
        if (endpoint->process_id == process_id) {
            *link = endpoint->next;
            async_retire_endpoint(endpoint);
        } else {
            link = &endpoint->next;
        }
    }
}

RuntimeStatus async_queue_cancel_process(AsyncQueue *queue, uint32_t process_id, size_t *out_count)
{
    if (!queue || !process_id || !out_count) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&queue->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }

    RuntimeStatus status = RUNTIME_STATUS_OK;
    *out_count = 0;
    for (PendingAsyncOperation **link = &queue->head; *link;) {
        if ((*link)->operation.process_id == process_id) {
            record_abort(queue, link, ASYNC_STATUS_CANCELLED, &status, out_count);
        } else {
            link = &(*link)->next;
        }
    }
    remove_process_endpoints(&queue->poller, process_id);
    pthread_mutex_unlock(&queue->lock);
    return status;
}
