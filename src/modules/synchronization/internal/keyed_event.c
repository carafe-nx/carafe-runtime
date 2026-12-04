#include "synchronization_internal.h"

static bool meet_partner_locked(WaitQueue *queue, const Rendezvous *request, uint64_t now)
{
    for (Rendezvous *waiter = queue->value.keyed_waiters; waiter;) {
        Rendezvous *next = waiter->next;
        if (waiter->key == request->key && waiter->release != request->release) {
            if (now < waiter->sleep.deadline) {
                sync_complete_locked(&waiter->sleep, SYNCHRONIZATION_SIGNALED, SIZE_MAX, 0);
                return true;
            }
            sync_complete_locked(&waiter->sleep, SYNCHRONIZATION_TIMED_OUT, SIZE_MAX, 0);
        }
        waiter = next;
    }
    return false;
}

RuntimeStatus sync_keyed_select(const SynchronizationSelectRequest *request,
                               SynchronizationWaitResult *out_result)
{
    WaitQueue *queue = sync_typed_queue(request->keyed_event, SYNCHRONIZATION_KEYED_EVENT);
    if (!queue || queue->domain != request->thread->domain || (request->key & 1u)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    Rendezvous waiter = { .sleep = { .thread = request->thread,
                                     .deadline = sync_deadline(sync_now(), request->timeout_nanoseconds),
                                     .detach = sync_rendezvous_detach,
                                     .alertable = request->alertable, .interruptible = true },
                          .key = request->key, .release = request->release_key };
    RuntimeStatus status = sync_lock(queue->domain, false);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (request->thread->sleep) {
        sync_unlock(queue->domain);
        return RUNTIME_STATUS_BUSY;
    }
    uint64_t now = sync_now();
    if (!sync_interrupt_locked(&waiter.sleep)) {
        if (meet_partner_locked(queue, &waiter, now)) {
            sync_complete_locked(&waiter.sleep, SYNCHRONIZATION_SIGNALED, SIZE_MAX, 0);
        } else if (now >= waiter.sleep.deadline) {
            sync_complete_locked(&waiter.sleep, SYNCHRONIZATION_TIMED_OUT, SIZE_MAX, 0);
        }
    }
    if (waiter.sleep.completed) {
        *out_result = waiter.sleep.result;
        sync_unlock(queue->domain);
        return RUNTIME_STATUS_OK;
    }
    status = sync_sleep_initialize(&waiter.sleep);
    if (status != RUNTIME_STATUS_OK) {
        sync_unlock(queue->domain);
        return status;
    }
    sync_rendezvous_append(&queue->value.keyed_waiters, &waiter);
    return sync_sleep_locked(&waiter.sleep, NULL, out_result);
}
