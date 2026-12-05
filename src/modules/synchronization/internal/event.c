#include "synchronization_internal.h"

static bool event_is_ready(void *state, const SynchronizationThread *thread)
{
    (void)thread;
    const WaitQueue *queue = state;
    return queue->value.event.signaled;
}

static bool consume_event(void *state, SynchronizationThread *thread)
{
    (void)thread;
    WaitQueue *queue = state;
    if (!queue->value.event.manual_reset) {
        queue->value.event.signaled = false;
    }
    return false;
}

const WaitableOps sync_event_operations = { event_is_ready, consume_event, NULL };

void sync_set_event_locked(WaitQueue *queue)
{
    if (!queue->value.event.signaled) {
        queue->value.event.signaled = true;
        if (queue->first) {
            sync_notify_locked(queue, sync_now());
        }
    }
}

RuntimeStatus sync_event_op(const SynchronizationEventRequest *request, bool *out_previous, bool direct)
{
    if (!request || !out_previous || request->operation < SYNCHRONIZATION_PULSE_EVENT ||
        request->operation > SYNCHRONIZATION_RESET_EVENT) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WaitQueue *queue = sync_typed_queue(request->object, SYNCHRONIZATION_EVENT);
    if (!queue) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = sync_lock(queue->domain, direct);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    *out_previous = queue->value.event.signaled;
    if (request->operation == SYNCHRONIZATION_SET_EVENT) {
        sync_set_event_locked(queue);
    } else {
        if (request->operation == SYNCHRONIZATION_PULSE_EVENT && queue->first) {
            queue->value.event.signaled = true;
            sync_notify_locked(queue, sync_now());
        }
        queue->value.event.signaled = false;
    }
    sync_unlock(queue->domain);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus synchronization_operate_event(const SynchronizationEventRequest *request, bool *out_previous)
{
    return sync_event_op(request, out_previous, false);
}

RuntimeStatus sync_query_event(ServerObject *object, SynchronizationEventState *out_state, bool direct)
{
    WaitQueue *queue = sync_typed_queue(object, SYNCHRONIZATION_EVENT);
    if (!queue || !out_state) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = sync_lock(queue->domain, direct);
    if (status == RUNTIME_STATUS_OK) {
        *out_state = queue->value.event;
        sync_unlock(queue->domain);
    }
    return status;
}
