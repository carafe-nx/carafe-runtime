#include "orchestrator_state.h"

#ifdef __SWITCH__
#include <stdlib.h>
#include <switch.h>
#endif

static RuntimeStatus set_thread_affinity(void *platform_data, uintptr_t native_thread,
                                         uint32_t preferred_core, uint32_t core_mask)
{
    (void)platform_data;
#ifdef __SWITCH__
    return R_SUCCEEDED(svcSetThreadCoreMask((Handle)native_thread, (s32)preferred_core, core_mask))
               ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
#else
    (void)native_thread;
    (void)preferred_core;
    (void)core_mask;
    return RUNTIME_STATUS_NOT_SUPPORTED;
#endif
}

static RuntimeStatus set_thread_priority(void *platform_data, uintptr_t native_thread, uint32_t priority)
{
    (void)platform_data;
#ifdef __SWITCH__
    return R_SUCCEEDED(svcSetThreadPriority((Handle)native_thread, (s32)priority))
               ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
#else
    (void)native_thread;
    (void)priority;
    return RUNTIME_STATUS_NOT_SUPPORTED;
#endif
}

#ifdef __SWITCH__
static RuntimeStatus get_thread_affinity(void *platform_data, uintptr_t native_thread,
                                         uint32_t *out_core, uint32_t *out_mask)
{
    (void)platform_data;
    s32 core;
    u64 mask;
    if (R_FAILED(svcGetThreadCoreMask(&core, &mask, (Handle)native_thread)))
        return RUNTIME_STATUS_IO_ERROR;
    *out_core = (uint32_t)core;
    *out_mask = (uint32_t)mask;
    return RUNTIME_STATUS_OK;
}

enum { BALANCE_INTERVAL_NS = 500000000, MAX_CORE_MIGRATION_YIELDS = 8 };

typedef struct OrchestratorBalanceSample {
    uint64_t previous_tick;
    uint64_t idle_ticks[ORCHESTRATOR_CORE_COUNT];
    bool idle_valid[ORCHESTRATOR_CORE_COUNT];
} OrchestratorBalanceSample;

static uint32_t load_permille(uint64_t ticks, uint64_t elapsed)
{
    return ticks >= elapsed ? ORCHESTRATOR_FULL_CORE_PERMILLE :
           (uint32_t)(ticks * ORCHESTRATOR_FULL_CORE_PERMILLE / elapsed);
}

static bool core_idle_ticks(uint32_t core, uint64_t *ticks)
{
    if (R_FAILED(svcSetThreadCoreMask(CUR_THREAD_HANDLE, (s32)core, UINT64_C(1) << core)))
        return false;
    for (unsigned attempt = 0; attempt < MAX_CORE_MIGRATION_YIELDS; ++attempt) {
        if (svcGetCurrentProcessorNumber() == core)
            return R_SUCCEEDED(svcGetInfo(ticks, InfoType_IdleTickCount, INVALID_HANDLE, TickCountInfo_Total));
        svcSleepThread(0);
    }
    return false;
}

static bool sample_cores(uint32_t allowed, OrchestratorBalanceSample *previous, uint64_t elapsed,
                         OrchestratorCoreSample *out)
{
    s32 home_core;
    u64 home_mask;
    if (R_FAILED(svcGetThreadCoreMask(&home_core, &home_mask, CUR_THREAD_HANDLE)))
        return false;
    bool measured = elapsed != 0;
    for (uint32_t core = 0; core < ORCHESTRATOR_CORE_COUNT; ++core) {
        if (!(allowed & (UINT32_C(1) << core)))
            continue;
        uint64_t idle = 0;
        bool valid = core_idle_ticks(core, &idle);
        if (!elapsed || !valid || !previous->idle_valid[core] || idle < previous->idle_ticks[core])
            measured = false;
        else
            out->busy_permille[core] = ORCHESTRATOR_FULL_CORE_PERMILLE -
                load_permille(idle - previous->idle_ticks[core], elapsed);
        previous->idle_ticks[core] = idle;
        previous->idle_valid[core] = valid;
    }
    return R_SUCCEEDED(svcSetThreadCoreMask(CUR_THREAD_HANDLE, home_core, home_mask)) && measured;
}

static void sample_threads(Orchestrator *orchestrator, uint32_t tick_info, uint64_t elapsed)
{
    orchestrator_lock(orchestrator);
    for (size_t index = 0; index < orchestrator->thread_count; ++index) {
        OrchestratorTrackedThread *thread = &orchestrator->threads[index];
        uint64_t ticks = 0;
        bool valid = R_SUCCEEDED(svcGetInfo(&ticks, tick_info, (Handle)thread->registration.native_thread,
                                            TickCountInfo_Total));
        thread->load_permille = valid && thread->cpu_ticks_valid && elapsed && ticks >= thread->last_cpu_ticks ?
            load_permille(ticks - thread->last_cpu_ticks, elapsed) : 0;
        thread->last_cpu_ticks = ticks;
        thread->cpu_ticks_valid = valid;
    }
    orchestrator_unlock(orchestrator);
}

static void *balance_threads(void *context)
{
    Orchestrator *orchestrator = context;
    OrchestratorBalanceSample previous = {0};
    const uint32_t tick_info = hosversionAtLeast(13, 0, 0) ? InfoType_ThreadTickCount :
        InfoType_ThreadTickCountDeprecated;
    do {
        uint64_t tick = armGetSystemTick();
        uint64_t elapsed = previous.previous_tick ? tick - previous.previous_tick : 0;
        OrchestratorCoreSample cores = {0};
        bool measured = sample_cores(orchestrator->available_core_mask, &previous, elapsed, &cores);
        sample_threads(orchestrator, tick_info, elapsed);
        if (elapsed)
            (void)orchestrator_rebalance(orchestrator, measured ? &cores : NULL, NULL);
        previous.previous_tick = tick;
    } while (R_VALUE(waitSingle(waiterForUEvent(&orchestrator->balance_stop), BALANCE_INTERVAL_NS)) ==
             KERNELRESULT(TimedOut));
    return NULL;
}

RuntimeStatus orchestrator_start_balance_worker(Orchestrator *orchestrator)
{
    if (orchestrator->balance_running)
        return RUNTIME_STATUS_OK;
    ueventCreate(&orchestrator->balance_stop, false);
    if (pthread_create(&orchestrator->balance_worker, NULL, balance_threads, orchestrator))
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    orchestrator->balance_running = true;
    return RUNTIME_STATUS_OK;
}

void orchestrator_stop_balance_worker(Orchestrator *orchestrator)
{
    if (!orchestrator->balance_running)
        return;
    ueventSignal(&orchestrator->balance_stop);
    if (pthread_join(orchestrator->balance_worker, NULL))
        abort();
    orchestrator->balance_running = false;
}
#endif

uintptr_t orchestrator_current_native_thread(void)
{
#ifdef __SWITCH__
    return threadGetCurHandle();
#else
    return 0;
#endif
}

RuntimeStatus orchestrator_default_platform(OrchestratorPlatformOps *out_ops, uint32_t *out_core_mask)
{
#ifdef __SWITCH__
    u64 core_mask;
    u64 priority_mask;
    if (R_FAILED(svcGetInfo(&core_mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0))) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    if ((core_mask & ORCHESTRATOR_SYSTEM_CORE) != 0 &&
        (R_FAILED(svcGetInfo(&priority_mask, InfoType_PriorityMask, CUR_PROCESS_HANDLE, 0)) ||
         (priority_mask & (UINT64_C(1) << ORCHESTRATOR_SYSTEM_PRIORITY)) == 0)) {
        core_mask &= ORCHESTRATOR_APPLICATION_CORES;
    }
    *out_core_mask = (uint32_t)(core_mask & ORCHESTRATOR_ALL_CORES);
#else
    *out_core_mask = ORCHESTRATOR_APPLICATION_CORES;
#endif
    *out_ops = (OrchestratorPlatformOps){
        .set_affinity = set_thread_affinity,
        .set_priority = set_thread_priority,
#ifdef __SWITCH__
        .get_affinity = get_thread_affinity
#endif
    };
    return RUNTIME_STATUS_OK;
}
