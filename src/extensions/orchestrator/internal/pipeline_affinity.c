#include "orchestrator_state.h"

static OrchestratorTrackedThread *find_native_thread(Orchestrator *orchestrator, uintptr_t native_thread)
{
    for (size_t index = 0; index < orchestrator->thread_count; ++index)
        if (orchestrator->threads[index].registration.native_thread == native_thread)
            return &orchestrator->threads[index];
    return NULL;
}

static RuntimeStatus widen_pipeline_affinity(Orchestrator *orchestrator, OrchestratorTrackedThread *thread,
                                            uint32_t *out_token)
{
    const OrchestratorThreadRegistration *registration = &thread->registration;
    if (registration->affinity_fixed || registration->role == ORCHESTRATOR_SERVER_CONNECTION ||
        thread->pipeline_home_mask || thread->current_core_mask == ORCHESTRATOR_SYSTEM_CORE)
        return RUNTIME_STATUS_OK;
    uint32_t application_mask = registration->allowed_core_mask & ORCHESTRATOR_APPLICATION_CORES;
    if (!application_mask || !(application_mask & (application_mask - 1)))
        return RUNTIME_STATUS_OK;
    uint32_t original_mask = thread->current_core_mask, original_core = orchestrator_first_core(original_mask);
    if (orchestrator->platform.get_affinity) {
        RuntimeStatus status = orchestrator->platform.get_affinity(orchestrator->platform_data,
            registration->native_thread, &original_core, &original_mask);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    if (!original_mask || (original_mask & ~application_mask) != 0 ||
        (original_mask == application_mask && original_core == ORCHESTRATOR_NO_PREFERRED_CORE))
        return RUNTIME_STATUS_OK;
    if (!orchestrator->next_pipeline_token)
        return RUNTIME_STATUS_LIMIT_REACHED;
    RuntimeStatus status = orchestrator->platform.set_affinity(orchestrator->platform_data,
        registration->native_thread, ORCHESTRATOR_NO_PREFERRED_CORE, application_mask);
    if (status != RUNTIME_STATUS_OK)
        return status;
    thread->current_core_mask = application_mask;
    thread->pipeline_home_mask = original_mask;
    thread->pipeline_home_core = original_core;
    thread->pipeline_token = orchestrator->next_pipeline_token++;
    *out_token = thread->pipeline_token;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus orchestrator_restore_pipeline(Orchestrator *orchestrator, OrchestratorTrackedThread *thread)
{
    RuntimeStatus status = orchestrator->platform.set_affinity(orchestrator->platform_data,
        thread->registration.native_thread, thread->pipeline_home_core, thread->pipeline_home_mask);
    if (status == RUNTIME_STATUS_OK) {
        thread->current_core_mask = thread->pipeline_home_mask;
        thread->desired_core_mask = thread->pipeline_home_mask;
        thread->pipeline_home_mask = 0;
    }
    return status;
}

RuntimeStatus orchestrator_pipeline_begin(Orchestrator *orchestrator, uintptr_t native_thread, uint32_t *out_token)
{
    if (!orchestrator || !native_thread || !out_token)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_token = 0;
    orchestrator_lock(orchestrator);
    OrchestratorTrackedThread *thread = find_native_thread(orchestrator, native_thread);
    RuntimeStatus status = thread ? widen_pipeline_affinity(orchestrator, thread, out_token) : RUNTIME_STATUS_NOT_FOUND;
    orchestrator_unlock(orchestrator);
    return status;
}

RuntimeStatus orchestrator_pipeline_end(Orchestrator *orchestrator, uintptr_t native_thread, uint32_t token)
{
    if (!orchestrator || !native_thread)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (!token)
        return RUNTIME_STATUS_OK;
    orchestrator_lock(orchestrator);
    OrchestratorTrackedThread *thread = find_native_thread(orchestrator, native_thread);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (thread && thread->pipeline_token == token) {
        thread->pipeline_token = 0;
        status = orchestrator_restore_pipeline(orchestrator, thread);
    }
    orchestrator_unlock(orchestrator);
    return status;
}

RuntimeStatus orchestrator_current_pipeline_begin(RuntimeContext *runtime, uint32_t *out_token)
{
    if (!out_token)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_token = 0;
    Orchestrator *orchestrator = orchestrator_runtime_instance(runtime);
    uintptr_t native_thread = orchestrator_current_native_thread();
    return orchestrator && native_thread ? orchestrator_pipeline_begin(orchestrator, native_thread, out_token)
                                          : RUNTIME_STATUS_NOT_SUPPORTED;
}

RuntimeStatus orchestrator_current_pipeline_end(RuntimeContext *runtime, uint32_t token)
{
    if (!token)
        return RUNTIME_STATUS_OK;
    Orchestrator *orchestrator = orchestrator_runtime_instance(runtime);
    uintptr_t native_thread = orchestrator_current_native_thread();
    return orchestrator && native_thread ? orchestrator_pipeline_end(orchestrator, native_thread, token)
                                          : RUNTIME_STATUS_NOT_SUPPORTED;
}
