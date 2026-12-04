#include "synchronization_internal.h"

static bool timer_is_ready(void *state, const SynchronizationThread *thread)
{
    (void)thread;
    const WaitQueue *queue = state;
    return queue->value.timer.signaled;
}

static bool consume_timer(void *state, SynchronizationThread *thread)
{
    (void)thread;
    WaitQueue *queue = state;
    if (!queue->value.timer.manual_reset) {
        queue->value.timer.signaled = false;
    }
    return false;
}

const WaitableOps sync_timer_operations = { timer_is_ready, consume_timer, NULL };

void sync_refresh_timer_locked(WaitQueue *queue, uint64_t now)
{
    TimerState *timer = &queue->value.timer;
    if (timer->deadline > now) {
        return;
    }
    timer->signaled = true;
    if (!timer->period) {
        timer->deadline = SYNCHRONIZATION_INFINITE;
        return;
    }
    uint64_t missed = (now - timer->deadline) % timer->period;
    timer->deadline = sync_deadline(now, timer->period - missed);
}

static RuntimeStatus change_timer(ServerObject *object, uint64_t delay, uint64_t period, bool *out_previous)
{
    WaitQueue *queue = sync_typed_queue(object, SYNCHRONIZATION_TIMER);
    if (!queue || !out_previous) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = sync_lock(queue->domain, false);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    uint64_t now = sync_now();
    sync_refresh_timer_locked(queue, now);
    TimerState *timer = &queue->value.timer;
    *out_previous = timer->signaled;
    timer->deadline = sync_deadline(now, delay);
    timer->period = period;
    timer->signaled = false;
    if (delay == 0 && queue->first) {
        sync_notify_locked(queue, now);
    }
    sync_recheck_locked(queue);
    sync_unlock(queue->domain);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus synchronization_set_timer(const SynchronizationTimerRequest *request, bool *out_previous)
{
    if (!request || request->delay_nanoseconds == SYNCHRONIZATION_INFINITE ||
        request->period_nanoseconds == SYNCHRONIZATION_INFINITE) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    return change_timer(request->object, request->delay_nanoseconds, request->period_nanoseconds, out_previous);
}

RuntimeStatus synchronization_cancel_timer(ServerObject *object, bool *out_previous)
{
    return change_timer(object, SYNCHRONIZATION_INFINITE, 0, out_previous);
}

RuntimeStatus synchronization_query_timer(ServerObject *object, SynchronizationTimerState *out_state)
{
    WaitQueue *queue = sync_typed_queue(object, SYNCHRONIZATION_TIMER);
    if (!queue || !out_state) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = sync_lock(queue->domain, false);
    if (status == RUNTIME_STATUS_OK) {
        uint64_t now = sync_now();
        sync_refresh_timer_locked(queue, now);
        const TimerState *timer = &queue->value.timer;
        bool armed = timer->deadline != SYNCHRONIZATION_INFINITE;
        *out_state = (SynchronizationTimerState){ timer->signaled, armed, armed ? timer->deadline - now : 0 };
        sync_unlock(queue->domain);
    }
    return status;
}
