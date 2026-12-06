#include <errno.h>
#include <time.h>

#include "synchronization_internal.h"

struct PendingApc {
    PendingApc *next;
    uintptr_t value;
};

typedef struct ObjectWait {
    SyncSleep sleep;
    const SynchronizationSelectRequest *request;
    WaitLink *links;
} ObjectWait;

struct WaitLink {
    ObjectWait *wait;
    WaitQueue *queue;
    WaitLink *previous;
    WaitLink *next;
};

uint64_t sync_now(void)
{
#ifdef __SWITCH__
    return armTicksToNs(armGetSystemTick());
#else
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time) != 0) {
        abort();
    }
    return (uint64_t)time.tv_sec * SYNCHRONIZATION_NANOSECONDS_PER_SECOND + (uint64_t)time.tv_nsec;
#endif
}

uint64_t sync_deadline(uint64_t now, uint64_t delay)
{
    if (delay == SYNCHRONIZATION_INFINITE) {
        return SYNCHRONIZATION_INFINITE;
    }
    return delay >= SYNCHRONIZATION_INFINITE - now ? SYNCHRONIZATION_INFINITE - 1 : now + delay;
}

static void wake_sleep(SyncSleep *sleep)
{
#ifdef __SWITCH__
    if (R_FAILED(condvarWakeOne(&sleep->condition))) {
        abort();
    }
#else
    if (pthread_cond_signal(&sleep->condition) != 0) {
        abort();
    }
#endif
}

RuntimeStatus sync_sleep_initialize(SyncSleep *sleep)
{
#ifdef __SWITCH__
    condvarInit(&sleep->condition);
    return RUNTIME_STATUS_OK;
#else
    pthread_condattr_t attributes;
    int error = pthread_condattr_init(&attributes);
    if (error != 0) {
        return error == ENOMEM ? RUNTIME_STATUS_OUT_OF_MEMORY : RUNTIME_STATUS_INTERNAL_ERROR;
    }
    error = pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);
    if (error == 0) {
        error = pthread_cond_init(&sleep->condition, &attributes);
    }
    if (pthread_condattr_destroy(&attributes) != 0) {
        abort();
    }
    if (error == ENOMEM || error == EAGAIN) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    return error == 0 ? RUNTIME_STATUS_OK : RUNTIME_STATUS_INTERNAL_ERROR;
#endif
}

static void destroy_sleep(SyncSleep *sleep)
{
#ifndef __SWITCH__
    if (pthread_cond_destroy(&sleep->condition) != 0) {
        abort();
    }
#else
    (void)sleep;
#endif
}

void sync_complete_locked(SyncSleep *sleep, SynchronizationWaitReason reason, size_t index, uintptr_t apc)
{
    sleep->result = (SynchronizationWaitResult){ reason, index, apc };
    sleep->completed = true;
    if (sleep->thread->sleep == sleep) {
        sleep->detach(sleep);
        if (sleep->blocked) {
            wake_sleep(sleep);
        }
    }
}

static PendingApc *take_apc_locked(ApcQueue *queue)
{
    PendingApc *current = queue->first;
    if (!current) {
        return NULL;
    }
    queue->first = current->next;
    if (!queue->first) {
        queue->last = NULL;
    }
    return current;
}

bool sync_interrupt_locked(SyncSleep *sleep)
{
    SynchronizationThread *thread = sleep->thread;
    if (thread->exited || thread->terminating) {
        sync_complete_locked(sleep, SYNCHRONIZATION_THREAD_EXITED, SIZE_MAX, 0);
        return true;
    }
    if (thread->suspended && sleep->is_delay) {
        sync_complete_locked(sleep, SYNCHRONIZATION_THREAD_STOPPED, SIZE_MAX, 0);
        return true;
    }
    if (!sleep->interruptible) {
        return false;
    }
    SynchronizationWaitReason reason = SYNCHRONIZATION_KERNEL_APC;
    PendingApc *apc = take_apc_locked(&thread->kernel_apcs);
    if (!apc && sleep->alertable) {
        reason = SYNCHRONIZATION_USER_APC;
        apc = take_apc_locked(&thread->user_apcs);
    }
    if (apc) {
        sync_complete_locked(sleep, reason, SIZE_MAX, apc->value);
        free(apc);
        return true;
    }
    if (sleep->alertable && thread->alerted) {
        thread->alerted = false;
        sync_complete_locked(sleep, SYNCHRONIZATION_ALERTED, SIZE_MAX, 0);
        return true;
    }
    return false;
}

static void discard_apcs(ApcQueue *queue)
{
    PendingApc *apc;
    while ((apc = take_apc_locked(queue))) {
        free(apc);
    }
}

static void exit_thread_locked(SynchronizationThread *thread)
{
    thread->exited = true;
    if (thread->sleep && !thread->sleep->completed) {
        sync_interrupt_locked(thread->sleep);
    }
    sync_abandon_mutexes_locked(thread);
    discard_apcs(&thread->kernel_apcs);
    discard_apcs(&thread->user_apcs);
}

#ifndef __SWITCH__
static void cancel_sleep(void *data)
{
    SyncSleep *sleep = data;
    SynchronizationThread *thread = sleep->thread;
    sleep->blocked = false;
    exit_thread_locked(thread);
    thread->sleep = NULL;
    sync_unlock(thread->domain);
    destroy_sleep(sleep);
}
#endif

static RuntimeStatus sleep_until(SyncSleep *sleep, uint64_t deadline)
{
    SyncPlatformLock *lock = &sleep->thread->domain->lock;
#ifdef __SWITCH__
    uint64_t now = sync_now();
    uint64_t remaining = deadline == SYNCHRONIZATION_INFINITE ? deadline : deadline > now ? deadline - now : 0;
    Result result = condvarWaitTimeout(&sleep->condition, lock, remaining);
    if (R_SUCCEEDED(result) || (R_MODULE(result) == Module_Kernel && R_DESCRIPTION(result) == KernelError_TimedOut)) {
        return RUNTIME_STATUS_OK;
    }
#else
    struct timespec time;
    int error;
    pthread_cleanup_push(cancel_sleep, sleep);
    if (deadline == SYNCHRONIZATION_INFINITE) {
        error = pthread_cond_wait(&sleep->condition, lock);
    } else {
        time = (struct timespec){ (time_t)(deadline / SYNCHRONIZATION_NANOSECONDS_PER_SECOND),
                                 (long)(deadline % SYNCHRONIZATION_NANOSECONDS_PER_SECOND) };
        error = pthread_cond_timedwait(&sleep->condition, lock, &time);
    }
    pthread_cleanup_pop(0);
    if (error == 0 || error == ETIMEDOUT) {
        return RUNTIME_STATUS_OK;
    }
#endif
    return RUNTIME_STATUS_INTERNAL_ERROR;
}

static RuntimeStatus sleep_loop_locked(SyncSleep *sleep, uint64_t (*recheck)(SyncSleep *))
{
    while (!sleep->completed) {
        if (sync_interrupt_locked(sleep)) {
            break;
        }
        uint64_t next_deadline = recheck ? recheck(sleep) : SYNCHRONIZATION_INFINITE;
        if (sleep->completed) {
            break;
        }
        if (sync_now() >= sleep->deadline) {
            sync_complete_locked(sleep, SYNCHRONIZATION_TIMED_OUT, SIZE_MAX, 0);
            break;
        }
        if (sleep->deadline < next_deadline) {
            next_deadline = sleep->deadline;
        }
        sleep->blocked = true;
        RuntimeStatus status = sleep_until(sleep, next_deadline);
        sleep->blocked = false;
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus sync_sleep_locked(SyncSleep *sleep, uint64_t (*recheck)(SyncSleep *),
                               SynchronizationWaitResult *out_result)
{
    SynchronizationThread *thread = sleep->thread;
    thread->sleep = sleep;
    RuntimeStatus status = sleep_loop_locked(sleep, recheck);
    if (!sleep->completed) {
        sleep->detach(sleep);
    }
    thread->sleep = NULL;
    sync_unlock(thread->domain);
    destroy_sleep(sleep);
    if (status == RUNTIME_STATUS_OK) {
        *out_result = sleep->result;
    }
    return status;
}

RuntimeStatus synchronization_thread_create(SynchronizationDomain *domain, SynchronizationThread **out_thread)
{
    if (!domain || !out_thread) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    SynchronizationThread *thread = calloc(1, sizeof(*thread));
    if (!thread) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    sync_domain_retain(domain);
    thread->domain = domain;
    *out_thread = thread;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus synchronization_thread_exit(SynchronizationThread *thread)
{
    if (!thread) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = sync_lock(thread->domain, false);
    if (status == RUNTIME_STATUS_OK) {
        exit_thread_locked(thread);
        sync_unlock(thread->domain);
    }
    return status;
}

RuntimeStatus synchronization_thread_set_stop(SynchronizationThread *thread, bool suspended, bool terminating)
{
    if (!thread)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RuntimeStatus status = sync_lock(thread->domain, false);
    if (status != RUNTIME_STATUS_OK)
        return status;
    thread->suspended = suspended;
    thread->terminating = terminating;
    SyncSleep *sleep = thread->sleep;
    if (sleep && !sleep->completed && (terminating || (suspended && sleep->is_delay)))
        sync_interrupt_locked(sleep);
    sync_unlock(thread->domain);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus synchronization_thread_delay_pending(SynchronizationThread *thread, bool *out_pending)
{
    if (!thread || !out_pending)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RuntimeStatus status = sync_lock(thread->domain, false);
    if (status == RUNTIME_STATUS_OK) {
        *out_pending = thread->sleep && thread->sleep->is_delay && !thread->sleep->completed;
        sync_unlock(thread->domain);
    }
    return status;
}

RuntimeStatus synchronization_thread_destroy(SynchronizationThread *thread)
{
    if (!thread) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    SynchronizationDomain *domain = thread->domain;
    RuntimeStatus status = sync_lock(domain, false);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (thread->sleep) {
        sync_unlock(domain);
        return RUNTIME_STATUS_BUSY;
    }
    exit_thread_locked(thread);
    sync_unlock(domain);
    free(thread);
    sync_domain_release(domain);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus synchronization_thread_alert(SynchronizationThread *thread)
{
    if (!thread) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = sync_lock(thread->domain, false);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (thread->exited) {
        sync_unlock(thread->domain);
        return RUNTIME_STATUS_PERMISSION_DENIED;
    }
    thread->alerted = true;
    if (thread->sleep && !thread->sleep->completed) {
        sync_interrupt_locked(thread->sleep);
    }
    sync_unlock(thread->domain);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus synchronization_queue_apc(SynchronizationThread *thread, bool kernel, uintptr_t value)
{
    if (!thread) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    PendingApc *apc = malloc(sizeof(*apc));
    if (!apc) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    *apc = (PendingApc){ .value = value };
    RuntimeStatus status = sync_lock(thread->domain, false);
    if (status != RUNTIME_STATUS_OK) {
        free(apc);
        return status;
    }
    if (thread->exited) {
        sync_unlock(thread->domain);
        free(apc);
        return RUNTIME_STATUS_PERMISSION_DENIED;
    }
    ApcQueue *queue = kernel ? &thread->kernel_apcs : &thread->user_apcs;
    if (queue->last) {
        queue->last->next = apc;
    } else {
        queue->first = apc;
    }
    queue->last = apc;
    if (thread->sleep && !thread->sleep->completed) {
        sync_interrupt_locked(thread->sleep);
    }
    sync_unlock(thread->domain);
    return RUNTIME_STATUS_OK;
}

static WaitQueue *selection_queue(const ObjectWait *wait, size_t index)
{
    return synchronization_wait_queue(wait->request->objects[index]);
}

static bool waitable_ready(WaitQueue *queue, const SynchronizationThread *thread, uint64_t *now,
                           uint64_t *next_deadline)
{
    if (queue->kind == SYNCHRONIZATION_TIMER) {
        if (*now == SYNCHRONIZATION_INFINITE) {
            *now = sync_now();
        }
        sync_refresh_timer_locked(queue, *now);
        const TimerState *timer = &queue->value.timer;
        if (!timer->signaled && timer->deadline < *next_deadline) {
            *next_deadline = timer->deadline;
        }
    }
    return queue->operations->is_ready(queue->state, thread);
}

static SynchronizationWaitReason consume_waitable(WaitQueue *queue, SynchronizationThread *thread)
{
    return queue->operations->consume(queue->state, thread) ? SYNCHRONIZATION_ABANDONED : SYNCHRONIZATION_SIGNALED;
}

static void check_wait_all(ObjectWait *wait, uint64_t now, uint64_t *next_deadline)
{
    SynchronizationThread *thread = wait->sleep.thread;
    bool all_ready = true;
    for (size_t index = 0; index < wait->request->count; ++index) {
        if (!waitable_ready(selection_queue(wait, index), thread, &now, next_deadline)) {
            all_ready = false;
        }
    }
    if (!all_ready) {
        return;
    }
    size_t abandoned_index = SIZE_MAX;
    for (size_t index = 0; index < wait->request->count; ++index) {
        if (consume_waitable(selection_queue(wait, index), thread) == SYNCHRONIZATION_ABANDONED &&
            abandoned_index == SIZE_MAX) {
            abandoned_index = index;
        }
    }
    if (abandoned_index == SIZE_MAX) {
        sync_complete_locked(&wait->sleep, SYNCHRONIZATION_SIGNALED, 0, 0);
    } else {
        sync_complete_locked(&wait->sleep, SYNCHRONIZATION_ABANDONED, abandoned_index, 0);
    }
}

static uint64_t check_object_wait(ObjectWait *wait, uint64_t now)
{
    uint64_t next_deadline = SYNCHRONIZATION_INFINITE;
    if (wait->request->count == 0) {
        return next_deadline;
    }
    if (wait->request->wait_all) {
        check_wait_all(wait, now, &next_deadline);
        return next_deadline;
    }
    SynchronizationThread *thread = wait->sleep.thread;
    for (size_t index = 0; index < wait->request->count; ++index) {
        WaitQueue *queue = selection_queue(wait, index);
        if (waitable_ready(queue, thread, &now, &next_deadline)) {
            SynchronizationWaitReason reason = consume_waitable(queue, thread);
            sync_complete_locked(&wait->sleep, reason, index, 0);
            break;
        }
    }
    return next_deadline;
}

static uint64_t recheck_object_wait(SyncSleep *sleep)
{
    uint64_t now = sync_now();
    return check_object_wait((ObjectWait *)sleep, now < sleep->deadline ? now : sleep->deadline);
}

void sync_notify_locked(WaitQueue *queue, uint64_t now)
{
    for (WaitLink *link = queue->first; link;) {
        WaitLink *next = link->next;
        ObjectWait *wait = link->wait;
        if (now >= wait->sleep.deadline) {
            sync_complete_locked(&wait->sleep, SYNCHRONIZATION_TIMED_OUT, SIZE_MAX, 0);
        } else {
            check_object_wait(wait, now);
        }
        link = next;
    }
}

void sync_recheck_locked(WaitQueue *queue)
{
    for (WaitLink *link = queue->first; link; link = link->next) {
        wake_sleep(&link->wait->sleep);
    }
}

static void detach_object_wait(SyncSleep *sleep)
{
    ObjectWait *wait = (ObjectWait *)sleep;
    for (size_t index = 0; index < wait->request->count; ++index) {
        WaitLink *link = &wait->links[index];
        WaitQueue *queue = link->queue;
        if (!queue) {
            continue;
        }
        if (link->previous) {
            link->previous->next = link->next;
        } else {
            queue->first = link->next;
        }
        if (link->next) {
            link->next->previous = link->previous;
        } else {
            queue->last = link->previous;
        }
        link->queue = NULL;
    }
}

static bool duplicate_queue(const ObjectWait *wait, const WaitQueue *queue, size_t index)
{
    for (size_t previous = 0; previous < index; ++previous) {
        if (selection_queue(wait, previous) == queue) {
            return true;
        }
    }
    return false;
}

static RuntimeStatus wait_queued_locked(ObjectWait *wait, SynchronizationWaitResult *out_result)
{
    RuntimeStatus status = sync_sleep_initialize(&wait->sleep);
    if (status != RUNTIME_STATUS_OK) {
        sync_unlock(wait->sleep.thread->domain);
        return status;
    }
    WaitLink links[SYNCHRONIZATION_MAX_WAIT_OBJECTS];
    wait->links = links;
    for (size_t index = 0; index < wait->request->count; ++index) {
        WaitQueue *queue = selection_queue(wait, index);
        WaitLink *link = &links[index];
        if (!wait->request->wait_all && duplicate_queue(wait, queue, index)) {
            link->queue = NULL;
            continue;
        }
        *link = (WaitLink){ .wait = wait, .queue = queue, .previous = queue->last };
        if (queue->last) {
            queue->last->next = link;
        } else {
            queue->first = link;
        }
        queue->last = link;
    }
    return sync_sleep_locked(&wait->sleep, recheck_object_wait, out_result);
}

static RuntimeStatus signal_object_locked(WaitQueue *queue, SynchronizationThread *thread)
{
    uint32_t previous;
    switch (queue->kind) {
    case SYNCHRONIZATION_EVENT:
        sync_set_event_locked(queue);
        return RUNTIME_STATUS_OK;
    case SYNCHRONIZATION_MUTEX:
        return sync_release_mutex_locked(queue, thread, &previous);
    case SYNCHRONIZATION_SEMAPHORE:
        return sync_release_semaphore_locked(queue, 1, &previous);
    default:
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
}

static bool validate_selection(const ObjectWait *wait)
{
    const SynchronizationSelectRequest *request = wait->request;
    for (size_t index = 0; index < request->count; ++index) {
        WaitQueue *queue = selection_queue(wait, index);
        if (!queue || queue->domain != request->thread->domain || !queue->operations ||
            (request->wait_all && duplicate_queue(wait, queue, index))) {
            return false;
        }
    }
    return true;
}

static bool direct_needs_queue(const SynchronizationThread *thread, const SynchronizationSelectRequest *request)
{
    return request->alertable || request->signal || thread->exited || thread->terminating ||
           (!request->count && thread->suspended) || thread->kernel_apcs.first;
}

static RuntimeStatus select_locked(ObjectWait *wait, WaitQueue *signal, bool direct,
                                   SynchronizationWaitResult *out_result)
{
    SynchronizationThread *thread = wait->sleep.thread;
    if (thread->sleep || (direct && direct_needs_queue(thread, wait->request))) {
        sync_unlock(thread->domain);
        return RUNTIME_STATUS_BUSY;
    }
    if (signal && !thread->exited && !thread->terminating) {
        RuntimeStatus status = signal_object_locked(signal, thread);
        if (status != RUNTIME_STATUS_OK) {
            sync_unlock(thread->domain);
            return status;
        }
    }
    if (!sync_interrupt_locked(&wait->sleep)) {
        check_object_wait(wait, SYNCHRONIZATION_INFINITE);
    }
    if (wait->sleep.completed || wait->request->timeout_nanoseconds == 0) {
        *out_result = wait->sleep.completed ? wait->sleep.result :
                      (SynchronizationWaitResult){ SYNCHRONIZATION_TIMED_OUT, SIZE_MAX, 0 };
        sync_unlock(thread->domain);
        return RUNTIME_STATUS_OK;
    }
    if (direct) {
        sync_unlock(thread->domain);
        return RUNTIME_STATUS_BUSY;
    }
    return wait_queued_locked(wait, out_result);
}

RuntimeStatus sync_select(const SynchronizationSelectRequest *request, SynchronizationWaitResult *out_result,
                          bool direct)
{
    if (!request || !request->thread || !out_result || request->count > SYNCHRONIZATION_MAX_WAIT_OBJECTS ||
        (request->count && !request->objects)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (request->keyed_event) {
        if (request->count || request->signal) {
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
        return direct ? RUNTIME_STATUS_BUSY : sync_keyed_select(request, out_result);
    }
    SynchronizationDomain *domain = request->thread->domain;
    WaitQueue *signal = synchronization_wait_queue(request->signal);
    if (request->signal && (!signal || signal->domain != domain || request->count != 1)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    ObjectWait wait = { .sleep = { .thread = request->thread, .alertable = request->alertable,
                                  .interruptible = true, .is_delay = !request->count, .detach = detach_object_wait },
                        .request = request };
    if (!validate_selection(&wait)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (!direct) {
        wait.sleep.deadline = sync_deadline(sync_now(), request->timeout_nanoseconds);
    }
    RuntimeStatus status = sync_lock(domain, direct);
    return status == RUNTIME_STATUS_OK ? select_locked(&wait, signal, direct, out_result) : status;
}

RuntimeStatus synchronization_select(const SynchronizationSelectRequest *request,
                                     SynchronizationWaitResult *out_result)
{
    return sync_select(request, out_result, false);
}
