#include "orchestrator_state.h"

RuntimeStatus orchestrator_apply_priority(Orchestrator *orchestrator, OrchestratorTrackedThread *thread,
                                          uint32_t priority)
{
    if (thread->current_priority == priority) {
        return RUNTIME_STATUS_OK;
    }
    RuntimeStatus status = orchestrator->platform.set_priority(orchestrator->platform_data,
                                                               thread->registration.native_thread, priority);
    if (status == RUNTIME_STATUS_OK) {
        thread->current_priority = priority;
    }
    return status;
}

uint32_t orchestrator_target_priority(const OrchestratorTrackedThread *thread, uint32_t mask)
{
    if (mask == ORCHESTRATOR_SYSTEM_CORE) {
        return thread->registration.affinity_fixed ? thread->registration.current_priority
                                                   : ORCHESTRATOR_SYSTEM_PRIORITY;
    }
    if (thread->lock_wait_depth != 0 && thread->registration.base_priority == ORCHESTRATOR_PROGRAM_PRIORITY) {
        return ORCHESTRATOR_LOCK_WAIT_PRIORITY;
    }
    return thread->registration.base_priority;
}

static RuntimeStatus start_lock_wait(Orchestrator *orchestrator, OrchestratorThreadId thread_id)
{
    if (orchestrator == NULL || thread_id == 0) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    OrchestratorTrackedThread *thread = orchestrator_find_thread(orchestrator, thread_id);
    if (thread == NULL) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    if (thread->lock_wait_depth == UINT32_MAX) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    thread->lock_wait_depth++;
    RuntimeStatus status = orchestrator_apply_priority(
        orchestrator, thread, orchestrator_target_priority(thread, thread->current_core_mask));
    if (status != RUNTIME_STATUS_OK) {
        thread->lock_wait_depth--;
    }
    return status;
}

static RuntimeStatus end_lock_wait(Orchestrator *orchestrator, OrchestratorThreadId thread_id)
{
    if (orchestrator == NULL || thread_id == 0) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    OrchestratorTrackedThread *thread = orchestrator_find_thread(orchestrator, thread_id);
    if (thread == NULL) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    if (thread->lock_wait_depth == 0) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    thread->lock_wait_depth--;
    return orchestrator_apply_priority(orchestrator, thread,
                                       orchestrator_target_priority(thread, thread->current_core_mask));
}

RuntimeStatus orchestrator_lock_wait_started(Orchestrator *orchestrator, OrchestratorThreadId thread_id)
{
    if (!orchestrator)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    orchestrator_lock(orchestrator);
    RuntimeStatus status = start_lock_wait(orchestrator, thread_id);
    orchestrator_unlock(orchestrator);
    return status;
}

RuntimeStatus orchestrator_lock_wait_ended(Orchestrator *orchestrator, OrchestratorThreadId thread_id)
{
    if (!orchestrator)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    orchestrator_lock(orchestrator);
    RuntimeStatus status = end_lock_wait(orchestrator, thread_id);
    orchestrator_unlock(orchestrator);
    return status;
}
