#include "orchestrator_state.h"

#include <stdlib.h>

RuntimeStatus orchestrator_create(const OrchestratorPlatformOps *ops, void *platform_data,
                                  uint32_t available_core_mask, Orchestrator **out_orchestrator)
{
    if (out_orchestrator == NULL) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    *out_orchestrator = NULL;
    if (ops == NULL || ops->set_affinity == NULL || ops->set_priority == NULL ||
        (available_core_mask & ~(uint32_t)ORCHESTRATOR_ALL_CORES) != 0 ||
        (available_core_mask & ORCHESTRATOR_APPLICATION_CORES) == 0) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    Orchestrator *orchestrator = calloc(1, sizeof(*orchestrator));
    if (orchestrator == NULL) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    orchestrator->platform = *ops;
    orchestrator->platform_data = platform_data;
    orchestrator->available_core_mask = available_core_mask;
    *out_orchestrator = orchestrator;
    return RUNTIME_STATUS_OK;
}

void orchestrator_destroy(Orchestrator *orchestrator)
{
    free(orchestrator);
}

OrchestratorTrackedThread *orchestrator_find_thread(Orchestrator *orchestrator, OrchestratorThreadId thread_id)
{
    for (size_t index = 0; index < orchestrator->thread_count; index++) {
        if (orchestrator->threads[index].registration.thread_id == thread_id) {
            return &orchestrator->threads[index];
        }
    }
    return NULL;
}

bool orchestrator_prefers_system_core(OrchestratorThreadRole role)
{
    return role == ORCHESTRATOR_DXVK_QUEUE || role == ORCHESTRATOR_MESA_COMPILER ||
           role == ORCHESTRATOR_MESA_QUEUE;
}

uint32_t orchestrator_home_mask(const OrchestratorTrackedThread *thread)
{
    uint32_t allowed = thread->registration.allowed_core_mask;
    if (orchestrator_prefers_system_core(thread->registration.role) && (allowed & ORCHESTRATOR_SYSTEM_CORE) != 0) {
        return ORCHESTRATOR_SYSTEM_CORE;
    }
    return allowed & ORCHESTRATOR_APPLICATION_CORES;
}

static bool valid_registration(const Orchestrator *orchestrator,
                               const OrchestratorThreadRegistration *registration)
{
    return registration != NULL && registration->process != NULL &&
           registration->thread_id != 0 && registration->native_thread != 0 &&
           registration->role >= ORCHESTRATOR_GUEST_WORKER && registration->role <= ORCHESTRATOR_SERVER_CONNECTION &&
           registration->base_priority <= ORCHESTRATOR_SYSTEM_PRIORITY &&
           registration->current_priority <= ORCHESTRATOR_SYSTEM_PRIORITY &&
           (registration->allowed_core_mask & ~orchestrator->available_core_mask) == 0 &&
           registration->current_core_mask != 0 &&
           (registration->current_core_mask & ~registration->allowed_core_mask) == 0 &&
           (registration->affinity_fixed || orchestrator_prefers_system_core(registration->role) ||
            (registration->allowed_core_mask & ORCHESTRATOR_APPLICATION_CORES) != 0) &&
           (registration->role == ORCHESTRATOR_SERVER_CONNECTION
                ? registration->client_thread_id != 0 : registration->client_thread_id == 0);
}

static void set_role_affinity(OrchestratorTrackedThread *thread)
{
    if (thread->registration.affinity_fixed) {
        return;
    }
    uint32_t home = orchestrator_home_mask(thread);
    uint32_t current_at_home = thread->current_core_mask & home;
    thread->desired_core_mask = current_at_home != 0 ? current_at_home : home;
}

RuntimeStatus orchestrator_thread_created(Orchestrator *orchestrator,
                                          const OrchestratorThreadRegistration *registration)
{
    if (orchestrator == NULL || !valid_registration(orchestrator, registration)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    for (size_t index = 0; index < orchestrator->thread_count; index++) {
        const OrchestratorThreadRegistration *existing = &orchestrator->threads[index].registration;
        if (existing->thread_id == registration->thread_id || existing->native_thread == registration->native_thread) {
            return RUNTIME_STATUS_ALREADY_EXISTS;
        }
    }
    if (registration->role == ORCHESTRATOR_SERVER_CONNECTION) {
        OrchestratorTrackedThread *client = orchestrator_find_thread(orchestrator, registration->client_thread_id);
        if (client == NULL || client->registration.process != registration->process ||
            client->registration.role == ORCHESTRATOR_SERVER_CONNECTION) {
            return RUNTIME_STATUS_NOT_FOUND;
        }
    }
    if (orchestrator->thread_count == ORCHESTRATOR_MAX_THREADS) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    OrchestratorTrackedThread *thread = &orchestrator->threads[orchestrator->thread_count++];
    *thread = (OrchestratorTrackedThread){
        .registration = *registration,
        .current_core_mask = registration->current_core_mask,
        .desired_core_mask = registration->current_core_mask,
        .current_priority = registration->current_priority
    };
    set_role_affinity(thread);
    return RUNTIME_STATUS_OK;
}

static void remove_thread(Orchestrator *orchestrator, size_t index)
{
    orchestrator->threads[index] = orchestrator->threads[--orchestrator->thread_count];
    if (orchestrator->thread_count == 0) {
        orchestrator->policy = (OrchestratorPolicyState){0};
    }
}

RuntimeStatus orchestrator_thread_exited(Orchestrator *orchestrator, OrchestratorThreadId thread_id)
{
    if (orchestrator == NULL || thread_id == 0) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    OrchestratorTrackedThread *thread = orchestrator_find_thread(orchestrator, thread_id);
    if (thread == NULL) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    remove_thread(orchestrator, (size_t)(thread - orchestrator->threads));
    for (size_t index = 0; index < orchestrator->thread_count; index++) {
        OrchestratorTrackedThread *remaining = &orchestrator->threads[index];
        if (remaining->registration.client_thread_id == thread_id) {
            remaining->registration.client_thread_id = 0;
            set_role_affinity(remaining);
        }
    }
    return RUNTIME_STATUS_OK;
}

void orchestrator_process_exited(Orchestrator *orchestrator, GuestProcess *process)
{
    if (orchestrator == NULL || process == NULL) {
        return;
    }
    size_t index = 0;
    while (index < orchestrator->thread_count) {
        if (orchestrator->threads[index].registration.process == process) {
            remove_thread(orchestrator, index);
        } else {
            index++;
        }
    }
}

RuntimeStatus orchestrator_thread_sample(Orchestrator *orchestrator, OrchestratorThreadId thread_id,
                                         uint32_t load_permille)
{
    if (orchestrator == NULL || thread_id == 0 || load_permille > ORCHESTRATOR_FULL_CORE_PERMILLE) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    OrchestratorTrackedThread *thread = orchestrator_find_thread(orchestrator, thread_id);
    if (thread == NULL) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    thread->load_permille = load_permille;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus orchestrator_thread_stalled(Orchestrator *orchestrator, OrchestratorThreadId thread_id,
                                          bool stalled)
{
    if (orchestrator == NULL || thread_id == 0) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    OrchestratorTrackedThread *thread = orchestrator_find_thread(orchestrator, thread_id);
    if (thread == NULL) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    thread->stalled = stalled;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus orchestrator_mesa_queue_registered(Orchestrator *orchestrator, OrchestratorThreadId thread_id,
                                                 OrchestratorThreadRole role)
{
    if (orchestrator == NULL || thread_id == 0 ||
        (role != ORCHESTRATOR_MESA_COMPILER && role != ORCHESTRATOR_MESA_QUEUE)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    OrchestratorTrackedThread *thread = orchestrator_find_thread(orchestrator, thread_id);
    if (thread == NULL) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    if (thread->registration.role == role) {
        return RUNTIME_STATUS_OK;
    }
    if (thread->registration.role != ORCHESTRATOR_GUEST_WORKER) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    thread->registration.role = role;
    set_role_affinity(thread);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus apply_affinity(Orchestrator *orchestrator, OrchestratorTrackedThread *thread)
{
    uint32_t target = thread->desired_core_mask;
    if (thread->current_core_mask == target) {
        return RUNTIME_STATUS_OK;
    }
    if (target == ORCHESTRATOR_SYSTEM_CORE) {
        RuntimeStatus status = orchestrator_apply_priority(orchestrator, thread, ORCHESTRATOR_SYSTEM_PRIORITY);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
    }
    RuntimeStatus status = orchestrator->platform.set_affinity(orchestrator->platform_data,
                                                               thread->registration.native_thread,
                                                               orchestrator_first_core(target), target);
    if (status == RUNTIME_STATUS_OK) {
        thread->current_core_mask = target;
    }
    return status;
}

static RuntimeStatus apply_thread_plan(Orchestrator *orchestrator, OrchestratorTrackedThread *thread,
                                       uint32_t *affinities_changed)
{
    uint32_t previous_mask = thread->current_core_mask;
    RuntimeStatus affinity_status = apply_affinity(orchestrator, thread);
    if (thread->current_core_mask != previous_mask) {
        (*affinities_changed)++;
    }
    RuntimeStatus priority_status = orchestrator_apply_priority(
        orchestrator, thread, orchestrator_target_priority(thread, thread->current_core_mask));
    return affinity_status != RUNTIME_STATUS_OK ? affinity_status : priority_status;
}

RuntimeStatus orchestrator_rebalance(Orchestrator *orchestrator, const OrchestratorCoreSample *sample,
                                      OrchestratorRebalanceResult *out_result)
{
    if (orchestrator == NULL) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    for (uint32_t core = 0; sample != NULL && core < ORCHESTRATOR_CORE_COUNT; core++) {
        if (sample->busy_permille[core] > ORCHESTRATOR_FULL_CORE_PERMILLE) {
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
    }
    OrchestratorPlan plan;
    orchestrator_plan(orchestrator, sample, &plan);
    orchestrator->policy = plan.policy;
    RuntimeStatus first_error = RUNTIME_STATUS_OK;
    for (size_t index = 0; index < orchestrator->thread_count; index++) {
        OrchestratorTrackedThread *thread = &orchestrator->threads[index];
        thread->desired_core_mask = plan.desired_core_masks[index];
        thread->peak_permille = plan.peaks_permille[index];
        RuntimeStatus status = apply_thread_plan(orchestrator, thread, &plan.result.affinities_changed);
        if (first_error == RUNTIME_STATUS_OK) {
            first_error = status;
        }
    }
    if (out_result != NULL) {
        *out_result = plan.result;
    }
    return first_error;
}
