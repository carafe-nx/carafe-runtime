#ifndef CARAFE_ORCHESTRATOR_STATE_H
#define CARAFE_ORCHESTRATOR_STATE_H

#include <stddef.h>
#include <pthread.h>
#ifdef __SWITCH__
#include <switch/kernel/uevent.h>
#endif

#include "orchestrator.h"

enum {
    ORCHESTRATOR_PROGRAM_PRIORITY = 59,
    ORCHESTRATOR_LOCK_WAIT_PRIORITY = 58,
    ORCHESTRATOR_SYSTEM_PRIORITY = 63
};

typedef struct OrchestratorTrackedThread {
    OrchestratorThreadRegistration registration;
    uint32_t current_core_mask;
    uint32_t desired_core_mask;
    uint32_t current_priority;
    uint32_t load_permille;
    uint32_t peak_permille;
    uint32_t lock_wait_depth;
    uint32_t pipeline_token, pipeline_home_mask, pipeline_home_core;
    bool stalled;
#ifdef __SWITCH__
    uint64_t last_cpu_ticks;
    bool cpu_ticks_valid;
#endif
} OrchestratorTrackedThread;

typedef struct OrchestratorPolicyState {
    OrchestratorMode mode;
    uint32_t busy_periods;
    uint32_t change_periods;
    uint32_t light_periods;
} OrchestratorPolicyState;

struct Orchestrator {
    pthread_mutex_t lock;
    OrchestratorPlatformOps platform;
    void *platform_data;
    uint32_t available_core_mask;
    uint32_t next_pipeline_token;
    size_t thread_count;
    OrchestratorPolicyState policy;
    OrchestratorTrackedThread threads[ORCHESTRATOR_MAX_THREADS];
#ifdef __SWITCH__
    UEvent balance_stop;
    pthread_t balance_worker;
    bool balance_running;
#endif
};

typedef struct OrchestratorPlan {
    OrchestratorPolicyState policy;
    OrchestratorRebalanceResult result;
    uint32_t desired_core_masks[ORCHESTRATOR_MAX_THREADS];
    uint32_t peaks_permille[ORCHESTRATOR_MAX_THREADS];
} OrchestratorPlan;

OrchestratorTrackedThread *orchestrator_find_thread(Orchestrator *orchestrator, OrchestratorThreadId thread_id);
bool orchestrator_prefers_system_core(OrchestratorThreadRole role);
uint32_t orchestrator_home_mask(const OrchestratorTrackedThread *thread);
uint32_t orchestrator_first_core(uint32_t mask);
void orchestrator_plan(const Orchestrator *orchestrator, const OrchestratorCoreSample *sample,
                       OrchestratorPlan *plan);
RuntimeStatus orchestrator_apply_priority(Orchestrator *orchestrator, OrchestratorTrackedThread *thread,
                                          uint32_t priority);
uint32_t orchestrator_target_priority(const OrchestratorTrackedThread *thread, uint32_t mask);
RuntimeStatus orchestrator_default_platform(OrchestratorPlatformOps *out_ops, uint32_t *out_core_mask);
#ifdef __SWITCH__
RuntimeStatus orchestrator_start_balance_worker(Orchestrator *orchestrator);
void orchestrator_stop_balance_worker(Orchestrator *orchestrator);
#endif
void orchestrator_lock(Orchestrator *);
void orchestrator_unlock(Orchestrator *);
uintptr_t orchestrator_current_native_thread(void);
RuntimeStatus orchestrator_restore_pipeline(Orchestrator *, OrchestratorTrackedThread *);

#endif
