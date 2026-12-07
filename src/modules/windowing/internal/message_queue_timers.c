#include "message_queue_internal.h"

enum { WINDOWING_TIMER_LIMIT = 1024 };

struct WindowingTimerEntry {
    WindowingTimerEntry *next;
    WindowingTimer timer;
    uint64_t deadline;
};

uint64_t windowing_queue_next_timer_deadline_locked(const WindowingThread *thread, uint64_t after_ms)
{
    uint64_t deadline = WINDOWING_NO_TIMER_DEADLINE;
    for (const WindowingTimerEntry *timer = thread->timers; timer; timer = timer->next) {
        if (timer->deadline > after_ms && timer->deadline < deadline) {
            deadline = timer->deadline;
        }
    }
    return deadline;
}

void windowing_queue_drop_timers_locked(WindowingThread *thread, WindowingHandle handle)
{
    WindowingTimerEntry **link = &thread->timers;
    while (*link) {
        WindowingTimerEntry *timer = *link;
        if (!handle || timer->timer.window == handle) {
            *link = timer->next;
            free(timer);
        } else {
            link = &timer->next;
        }
    }
}

static uint64_t future_deadline(uint64_t now, uint64_t period)
{
    return period >= WINDOWING_NO_TIMER_DEADLINE - now ? WINDOWING_NO_TIMER_DEADLINE : now + period;
}

bool windowing_queue_take_timer_locked(WindowingThread *thread, const WindowingMessageFilter *filter,
                                       WindowingMessage *out_message)
{
    uint64_t now = thread->guest->state->clock_ms;
    WindowingTimerEntry *ready = NULL;
    for (WindowingTimerEntry *timer = thread->timers; timer; timer = timer->next) {
        bool matches = !filter->window || filter->window == timer->timer.window ||
                       (filter->window == WINDOWING_THREAD_MESSAGES && !timer->timer.window);
        if (matches && windowing_queue_code_matches(filter, timer->timer.message) &&
            timer->deadline <= now && (!ready || timer->deadline < ready->deadline)) {
            ready = timer;
        }
    }
    if (!ready) {
        return false;
    }
    *out_message = (WindowingMessage){ .window = ready->timer.window, .parameter = ready->timer.identifier,
        .detail = ready->timer.callback, .time_ms = now, .code = ready->timer.message, .category = WINDOWING_QUEUE_TIMER };
    if (filter->remove) {
        uint64_t until_next = ready->timer.period_ms - (now - ready->deadline) % ready->timer.period_ms;
        ready->deadline = future_deadline(now, until_next);
    }
    return true;
}

static WindowingTimerEntry **timer_link(WindowingThread *thread, WindowingHandle handle, uint64_t identifier,
                                       uint32_t message)
{
    WindowingTimerEntry **link = &thread->timers;
    while (*link && ((*link)->timer.window != handle || (*link)->timer.identifier != identifier ||
                     (*link)->timer.message != message)) {
        link = &(*link)->next;
    }
    return link;
}

static uint64_t available_timer_id(WindowingThread *thread, uint32_t message)
{
    for (uint64_t identifier = 1; identifier <= WINDOWING_TIMER_LIMIT; ++identifier) {
        if (!*timer_link(thread, 0, identifier, message)) {
            return identifier;
        }
    }
    return 0;
}

static RuntimeStatus create_timer(WindowingThread *thread, const WindowingTimer *request, uint64_t *out_identifier)
{
    WindowingTimer timer = *request;
    if (!timer.message)
        timer.message = WINDOWING_WM_TIMER;
    timer.thread_id = thread->thread_id;
    WindowingTimerEntry **link = timer_link(thread, timer.window, timer.identifier, timer.message);
    if (!*link) {
        size_t count = 0;
        for (const WindowingTimerEntry *entry = thread->timers; entry; entry = entry->next) {
            ++count;
        }
        if (count >= WINDOWING_TIMER_LIMIT) {
            return RUNTIME_STATUS_LIMIT_REACHED;
        }
        if (!timer.window) {
            timer.identifier = available_timer_id(thread, timer.message);
            if (!timer.identifier) {
                return RUNTIME_STATUS_LIMIT_REACHED;
            }
        }
        *link = calloc(1, sizeof(**link));
        if (!*link) {
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        }
    }
    (*link)->timer = timer;
    (*link)->deadline = future_deadline(thread->guest->state->clock_ms, timer.period_ms);
    *out_identifier = timer.identifier;
    windowing_queue_refresh(thread, 0);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_set_timer(RuntimeContext *context, GuestProcess *process, const WindowingTimer *timer,
                                 uint64_t *out_identifier)
{
    if (!timer || (timer->message && timer->message != WINDOWING_WM_TIMER && timer->message != WINDOWING_WM_SYSTIMER) ||
        !timer->period_ms || timer->period_ms == WINDOWING_NO_TIMER_DEADLINE || !out_identifier) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingThread *thread;
    status = windowing_queue_target_thread_locked(guest, timer->thread_id, timer->window, &thread);
    if (status == RUNTIME_STATUS_OK) {
        status = create_timer(thread, timer, out_identifier);
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_kill_timer_message(RuntimeContext *context, GuestProcess *process, const WindowingTimer *timer)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingThread *thread;
    status = windowing_queue_target_thread_locked(guest, timer->thread_id, timer->window, &thread);
    if (status == RUNTIME_STATUS_OK) {
        uint32_t message = timer->message ? timer->message : WINDOWING_WM_TIMER;
        WindowingTimerEntry **link = timer_link(thread, timer->window, timer->identifier, message);
        if (*link) {
            WindowingTimerEntry *timer = *link;
            *link = timer->next;
            free(timer);
            windowing_queue_refresh(thread, 0);
        } else {
            status = RUNTIME_STATUS_NOT_FOUND;
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_kill_timer(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                  WindowingHandle window, uint64_t identifier)
{
    const WindowingTimer timer = {.thread_id = thread_id, .window = window, .identifier = identifier};
    return windowing_kill_timer_message(context, process, &timer);
}

static bool new_timer_due(const WindowingThread *thread, uint64_t previous, uint64_t now)
{
    for (const WindowingTimerEntry *timer = thread->timers; timer; timer = timer->next) {
        if (timer->deadline > previous && timer->deadline <= now) {
            return true;
        }
    }
    return false;
}

RuntimeStatus windowing_advance_timers(RuntimeContext *context, uint64_t now_ms)
{
    if (now_ms == WINDOWING_NO_TIMER_DEADLINE) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(context, &state);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    uint64_t previous = state->clock_ms;
    if (now_ms < previous) {
        status = RUNTIME_STATUS_INVALID_ARGUMENT;
    } else if (now_ms > previous) {
        state->clock_ms = now_ms;
        for (WindowingGuest *guest = state->guests; guest; guest = guest->next) {
            for (WindowingThread *thread = guest->threads; thread; thread = thread->next) {
                if (new_timer_due(thread, previous, now_ms)) {
                    windowing_queue_refresh(thread, WINDOWING_QUEUE_TIMER);
                }
            }
        }
    }
    windowing_unlock_state(state);
    return status;
}
