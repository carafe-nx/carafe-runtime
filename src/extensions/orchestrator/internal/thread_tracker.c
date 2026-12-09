#include "orchestrator_state.h"

#include <stdlib.h>
#include <string.h>

void orchestrator_lock(Orchestrator *orchestrator)
{
    if (pthread_mutex_lock(&orchestrator->lock) != 0)
        abort();
}

void orchestrator_unlock(Orchestrator *orchestrator)
{
    if (pthread_mutex_unlock(&orchestrator->lock) != 0)
        abort();
}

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
    if (pthread_mutex_init(&orchestrator->lock, NULL) != 0) {
        free(orchestrator);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    orchestrator->platform = *ops;
    orchestrator->platform_data = platform_data;
    orchestrator->available_core_mask = available_core_mask;
    orchestrator->next_pipeline_token = 1;
    *out_orchestrator = orchestrator;
    return RUNTIME_STATUS_OK;
}

void orchestrator_destroy(Orchestrator *orchestrator)
{
    if (orchestrator && pthread_mutex_destroy(&orchestrator->lock) != 0)
        abort();
    free(orchestrator);
}

uint32_t orchestrator_available_cores(const Orchestrator *orchestrator)
{
    return orchestrator ? orchestrator->available_core_mask : 0;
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

static RuntimeStatus track_thread(Orchestrator *orchestrator, const OrchestratorThreadRegistration *registration)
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

RuntimeStatus orchestrator_thread_created(Orchestrator *orchestrator,
                                          const OrchestratorThreadRegistration *registration)
{
    if (!orchestrator)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    orchestrator_lock(orchestrator);
    RuntimeStatus status = track_thread(orchestrator, registration);
    orchestrator_unlock(orchestrator);
    return status;
}

static void remove_thread(Orchestrator *orchestrator, size_t index)
{
    orchestrator->threads[index] = orchestrator->threads[--orchestrator->thread_count];
    if (orchestrator->thread_count == 0) {
        orchestrator->policy = (OrchestratorPolicyState){0};
    }
}

static RuntimeStatus untrack_thread(Orchestrator *orchestrator, OrchestratorThreadId thread_id)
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

RuntimeStatus orchestrator_thread_exited(Orchestrator *orchestrator, OrchestratorThreadId thread_id)
{
    if (!orchestrator)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    orchestrator_lock(orchestrator);
    RuntimeStatus status = untrack_thread(orchestrator, thread_id);
    orchestrator_unlock(orchestrator);
    return status;
}

void orchestrator_process_exited(Orchestrator *orchestrator, GuestProcess *process)
{
    if (orchestrator == NULL || process == NULL) {
        return;
    }
    orchestrator_lock(orchestrator);
    size_t index = 0;
    while (index < orchestrator->thread_count) {
        if (orchestrator->threads[index].registration.process == process) {
            remove_thread(orchestrator, index);
        } else {
            index++;
        }
    }
    orchestrator_unlock(orchestrator);
}

RuntimeStatus orchestrator_thread_sample(Orchestrator *orchestrator, OrchestratorThreadId thread_id,
                                         uint32_t load_permille)
{
    if (orchestrator == NULL || thread_id == 0 || load_permille > ORCHESTRATOR_FULL_CORE_PERMILLE) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    orchestrator_lock(orchestrator);
    OrchestratorTrackedThread *thread = orchestrator_find_thread(orchestrator, thread_id);
    if (thread)
        thread->load_permille = load_permille;
    orchestrator_unlock(orchestrator);
    return thread ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_FOUND;
}

RuntimeStatus orchestrator_thread_stalled(Orchestrator *orchestrator, OrchestratorThreadId thread_id,
                                          bool stalled)
{
    if (orchestrator == NULL || thread_id == 0) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    orchestrator_lock(orchestrator);
    OrchestratorTrackedThread *thread = orchestrator_find_thread(orchestrator, thread_id);
    if (thread)
        thread->stalled = stalled;
    orchestrator_unlock(orchestrator);
    return thread ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_FOUND;
}

RuntimeStatus orchestrator_set_thread_affinity(Orchestrator *orchestrator, OrchestratorThreadId thread_id,
                                               uint32_t core_mask)
{
    if (!orchestrator || !core_mask || (core_mask & ~(uint32_t)ORCHESTRATOR_APPLICATION_CORES))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    orchestrator_lock(orchestrator);
    OrchestratorTrackedThread *thread = orchestrator_find_thread(orchestrator, thread_id);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (thread) {
        status = (core_mask & ~orchestrator->available_core_mask) ? RUNTIME_STATUS_INVALID_ARGUMENT :
            orchestrator->platform.set_affinity(orchestrator->platform_data, thread->registration.native_thread,
                                                orchestrator_first_core(core_mask), core_mask);
        if (status == RUNTIME_STATUS_OK) {
            thread->registration.affinity_fixed = true;
            thread->registration.allowed_core_mask = core_mask;
            thread->registration.current_core_mask = core_mask;
            thread->current_core_mask = thread->desired_core_mask = core_mask;
            thread->pipeline_token = thread->pipeline_home_mask = 0;
        }
    }
    orchestrator_unlock(orchestrator);
    return status;
}

static RuntimeStatus register_mesa_queue(Orchestrator *orchestrator, OrchestratorThreadId thread_id,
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

RuntimeStatus orchestrator_mesa_queue_registered(Orchestrator *orchestrator, OrchestratorThreadId thread_id,
                                                 OrchestratorThreadRole role)
{
    if (!orchestrator)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    orchestrator_lock(orchestrator);
    RuntimeStatus status = register_mesa_queue(orchestrator, thread_id, role);
    orchestrator_unlock(orchestrator);
    return status;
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

OrchestratorThreadRole orchestrator_role_for_thread_name(const char *name)
{
    if (!name || !name[0])
        return ORCHESTRATOR_GUEST_WORKER;
    if (!strcmp(name, "dxvk-cs") || !strcmp(name, "wined3d_cs") || !strcmp(name, "vkd3d_queue"))
        return ORCHESTRATOR_DXVK_QUEUE;
    if (!strcmp(name, "dxvk-shader") || !strcmp(name, "dxvk-shader-h") ||
        !strcmp(name, "dxvk-shader-n") || !strcmp(name, "dxvk-shader-l"))
        return ORCHESTRATOR_DXVK_COMPILER;
    return ORCHESTRATOR_GUEST_WORKER;
}

RuntimeStatus orchestrator_set_thread_role(Orchestrator *orchestrator, OrchestratorThreadId thread_id,
                                           OrchestratorThreadRole role)
{
    if (orchestrator == NULL || thread_id == 0 ||
        role < ORCHESTRATOR_GUEST_WORKER || role > ORCHESTRATOR_SERVER_CONNECTION) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    orchestrator_lock(orchestrator);
    OrchestratorTrackedThread *thread = orchestrator_find_thread(orchestrator, thread_id);
    if (thread == NULL) {
        orchestrator_unlock(orchestrator);
        return RUNTIME_STATUS_NOT_FOUND;
    }
    if (thread->registration.role == ORCHESTRATOR_GAME_MAIN ||
        thread->registration.role == ORCHESTRATOR_SERVER_CONNECTION ||
        role == ORCHESTRATOR_GAME_MAIN || role == ORCHESTRATOR_SERVER_CONNECTION) {
        orchestrator_unlock(orchestrator);
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (thread->registration.role == role) {
        orchestrator_unlock(orchestrator);
        return RUNTIME_STATUS_OK;
    }
    thread->registration.role = role;
    set_role_affinity(thread);
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (!thread->registration.affinity_fixed && !thread->pipeline_home_mask) {
        uint32_t changed = 0;
        status = apply_thread_plan(orchestrator, thread, &changed);
    }
    orchestrator_unlock(orchestrator);
    return status;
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
    orchestrator_lock(orchestrator);
    RuntimeStatus first_error = RUNTIME_STATUS_OK;
    for (size_t index = 0; index < orchestrator->thread_count; ++index) {
        OrchestratorTrackedThread *thread = &orchestrator->threads[index];
        if (!thread->pipeline_token && thread->pipeline_home_mask) {
            RuntimeStatus status = orchestrator_restore_pipeline(orchestrator, thread);
            if (first_error == RUNTIME_STATUS_OK)
                first_error = status;
        }
    }
    OrchestratorPlan plan;
    orchestrator_plan(orchestrator, sample, &plan);
    orchestrator->policy = plan.policy;
    for (size_t index = 0; index < orchestrator->thread_count; index++) {
        OrchestratorTrackedThread *thread = &orchestrator->threads[index];
        if (thread->pipeline_home_mask)
            continue;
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
    orchestrator_unlock(orchestrator);
    return first_error;
}
