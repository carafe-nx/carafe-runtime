#include "synchronization_internal.h"

static bool mutex_is_ready(void *state, const SynchronizationThread *thread)
{
    const WaitQueue *queue = state;
    const MutexState *mutex = &queue->value.mutex;
    return !mutex->owner || (mutex->owner == thread && mutex->recursion < UINT32_MAX);
}

void sync_acquire_mutex_locked(WaitQueue *queue, SynchronizationThread *thread)
{
    MutexState *mutex = &queue->value.mutex;
    if (!mutex->owner) {
        mutex->owner = thread;
        mutex->next_owned = thread->owned_mutexes;
        if (mutex->next_owned) {
            mutex->next_owned->value.mutex.previous_owned = queue;
        }
        thread->owned_mutexes = queue;
    }
    ++mutex->recursion;
    mutex->abandoned = false;
}

static bool consume_mutex(void *state, SynchronizationThread *thread)
{
    WaitQueue *queue = state;
    bool abandoned = queue->value.mutex.abandoned;
    sync_acquire_mutex_locked(queue, thread);
    return abandoned;
}

const WaitableOps sync_mutex_operations = { mutex_is_ready, consume_mutex, NULL };

void sync_unlink_mutex_locked(WaitQueue *queue)
{
    MutexState *mutex = &queue->value.mutex;
    if (!mutex->owner) {
        return;
    }
    if (mutex->previous_owned) {
        mutex->previous_owned->value.mutex.next_owned = mutex->next_owned;
    } else {
        mutex->owner->owned_mutexes = mutex->next_owned;
    }
    if (mutex->next_owned) {
        mutex->next_owned->value.mutex.previous_owned = mutex->previous_owned;
    }
    mutex->owner = NULL;
    mutex->previous_owned = NULL;
    mutex->next_owned = NULL;
    mutex->recursion = 0;
}

void sync_abandon_mutexes_locked(SynchronizationThread *thread)
{
    while (thread->owned_mutexes) {
        WaitQueue *queue = thread->owned_mutexes;
        sync_unlink_mutex_locked(queue);
        queue->value.mutex.abandoned = true;
        if (queue->first) {
            sync_notify_locked(queue, sync_now());
        }
    }
}

RuntimeStatus sync_release_mutex_locked(WaitQueue *queue, SynchronizationThread *thread, uint32_t *out_previous)
{
    MutexState *mutex = &queue->value.mutex;
    if (mutex->owner != thread) {
        return RUNTIME_STATUS_PERMISSION_DENIED;
    }
    *out_previous = mutex->recursion;
    if (--mutex->recursion == 0) {
        sync_unlink_mutex_locked(queue);
        if (queue->first) {
            sync_notify_locked(queue, sync_now());
        }
    }
    return RUNTIME_STATUS_OK;
}

static WaitQueue *mutex_request_queue(const SynchronizationMutexRequest *request)
{
    if (!request || !request->thread) {
        return NULL;
    }
    WaitQueue *queue = sync_typed_queue(request->object, SYNCHRONIZATION_MUTEX);
    return queue && queue->domain == request->thread->domain ? queue : NULL;
}

RuntimeStatus sync_release_mutex(const SynchronizationMutexRequest *request, uint32_t *out_previous, bool direct)
{
    WaitQueue *queue = mutex_request_queue(request);
    if (!queue || !out_previous) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = sync_lock(queue->domain, direct);
    if (status == RUNTIME_STATUS_OK) {
        status = sync_release_mutex_locked(queue, request->thread, out_previous);
        sync_unlock(queue->domain);
    }
    return status;
}

RuntimeStatus sync_query_mutex(const SynchronizationMutexRequest *request, SynchronizationMutexState *out_state,
                               bool direct)
{
    WaitQueue *queue = mutex_request_queue(request);
    if (!queue || !out_state) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = sync_lock(queue->domain, direct);
    if (status == RUNTIME_STATUS_OK) {
        const MutexState *mutex = &queue->value.mutex;
        *out_state = (SynchronizationMutexState){ mutex->recursion, mutex->owner == request->thread,
                                                 mutex->abandoned };
        sync_unlock(queue->domain);
    }
    return status;
}
