#include "synchronization_internal.h"

static bool semaphore_is_ready(void *state, const SynchronizationThread *thread)
{
    (void)thread;
    const WaitQueue *queue = state;
    return queue->value.semaphore.count != 0;
}

static bool consume_semaphore(void *state, SynchronizationThread *thread)
{
    (void)thread;
    WaitQueue *queue = state;
    --queue->value.semaphore.count;
    return false;
}

const WaitableOps sync_semaphore_operations = { semaphore_is_ready, consume_semaphore, NULL };

RuntimeStatus sync_release_semaphore_locked(WaitQueue *queue, uint32_t count, uint32_t *out_previous)
{
    SynchronizationSemaphoreState *semaphore = &queue->value.semaphore;
    if (count > semaphore->maximum - semaphore->count) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    *out_previous = semaphore->count;
    semaphore->count += count;
    if (queue->first) {
        sync_notify_locked(queue, sync_now());
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus sync_release_semaphore(const SynchronizationSemaphoreRequest *request, uint32_t *out_previous,
                                     bool direct)
{
    if (!request || !request->count || !out_previous) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WaitQueue *queue = sync_typed_queue(request->object, SYNCHRONIZATION_SEMAPHORE);
    if (!queue) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = sync_lock(queue->domain, direct);
    if (status == RUNTIME_STATUS_OK) {
        status = sync_release_semaphore_locked(queue, request->count, out_previous);
        sync_unlock(queue->domain);
    }
    return status;
}

RuntimeStatus sync_query_semaphore(ServerObject *object, SynchronizationSemaphoreState *out_state, bool direct)
{
    WaitQueue *queue = sync_typed_queue(object, SYNCHRONIZATION_SEMAPHORE);
    if (!queue || !out_state) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = sync_lock(queue->domain, direct);
    if (status == RUNTIME_STATUS_OK) {
        *out_state = queue->value.semaphore;
        sync_unlock(queue->domain);
    }
    return status;
}
