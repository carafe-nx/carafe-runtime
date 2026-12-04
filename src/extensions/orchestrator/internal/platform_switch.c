#include "orchestrator_state.h"

#ifdef __SWITCH__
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
