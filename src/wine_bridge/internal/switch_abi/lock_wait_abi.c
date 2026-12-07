#include "lock_wait_abi.h"

#if CARAFE_ENABLE_ORCHESTRATOR
#include <switch/kernel/svc.h>
#include <switch/kernel/thread.h>
#include <switch/result.h>

#include "logging.h"
#include "orchestrator.h"
#include "../wine_bridge_internal.h"

enum { PROGRAM_PRIORITY = 59, LOCK_WAIT_PRIORITY = 58 };

typedef struct WineLockWaitThread {
    RuntimeContext *runtime;
    Orchestrator *orchestrator;
    OrchestratorThreadId id;
    bool suppressed;
    bool program_priority;
} WineLockWaitThread;

static _Thread_local WineLockWaitThread current_lock_thread;

static void report_lock_wait_error(RuntimeContext *runtime, RuntimeStatus status, const char *message)
{
    if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND)
        (void)logging_write(runtime, message);
}

void wine_bridge_track_lock_wait_thread(RuntimeContext *runtime, GuestProcess *process, bool main_thread)
{
    if (current_lock_thread.id || !process)
        return;
    Orchestrator *orchestrator = orchestrator_runtime_instance(runtime);
    if (!orchestrator)
        return;
    Handle native = threadGetCurHandle();
    s32 priority, preferred_core;
    u64 core_mask;
    if (R_FAILED(svcGetThreadPriority(&priority, native)) || R_FAILED(svcGetThreadCoreMask(&preferred_core, &core_mask, native)))
        return;
    const OrchestratorThreadRegistration registration = {.process = process, .thread_id = native,
        .native_thread = native, .role = main_thread ? ORCHESTRATOR_GAME_MAIN : ORCHESTRATOR_GUEST_WORKER,
        .allowed_core_mask = orchestrator_available_cores(orchestrator), .current_core_mask = (uint32_t)core_mask,
        .base_priority = (uint32_t)priority, .current_priority = (uint32_t)priority};
    RuntimeStatus status = wine_bridge_thread_created(runtime, &registration);
    if (status == RUNTIME_STATUS_OK)
        current_lock_thread = (WineLockWaitThread){.runtime = runtime, .orchestrator = orchestrator, .id = native,
                                                   .program_priority = priority == PROGRAM_PRIORITY};
    report_lock_wait_error(runtime, status, "wine_bridge: lock wait thread registration failed");
}

void wine_bridge_untrack_lock_wait_thread(void)
{
    WineLockWaitThread thread = current_lock_thread;
    current_lock_thread = (WineLockWaitThread){0};
    if (thread.id)
        report_lock_wait_error(thread.runtime, wine_bridge_thread_exited(thread.runtime, thread.id),
                               "wine_bridge: lock wait thread removal failed");
}

RuntimeStatus wine_bridge_set_fixed_thread_affinity(uint32_t core_mask)
{
    const WineLockWaitThread *thread = &current_lock_thread;
    if (!thread->id)
        return RUNTIME_STATUS_NOT_FOUND;
    bool suppressed = wine_bridge_suppress_lock_wait_tracking(true);
    RuntimeStatus status = orchestrator_set_thread_affinity(thread->orchestrator, thread->id, core_mask);
    wine_bridge_suppress_lock_wait_tracking(suppressed);
    return status;
}

bool wine_bridge_suppress_lock_wait_tracking(bool suppress)
{
    bool previous = current_lock_thread.suppressed;
    current_lock_thread.suppressed = suppress;
    return previous;
}

Result __real_svcArbitrateLock(u32 wait_tag, u32 *tag_location, u32 self_tag);

Result __wrap_svcArbitrateLock(u32 wait_tag, u32 *tag_location, u32 self_tag)
{
    WineLockWaitThread *thread = &current_lock_thread;
    if (!thread->program_priority || thread->suppressed || wine_bridge_active_runtime() != thread->runtime)
        return __real_svcArbitrateLock(wait_tag, tag_location, self_tag);
    s32 priority;
    if (R_FAILED(svcGetThreadPriority(&priority, CUR_THREAD_HANDLE)) || priority != PROGRAM_PRIORITY ||
        R_FAILED(svcSetThreadPriority(CUR_THREAD_HANDLE, LOCK_WAIT_PRIORITY)))
        return __real_svcArbitrateLock(wait_tag, tag_location, self_tag);
    Result result = __real_svcArbitrateLock(wait_tag, tag_location, self_tag);
    if (R_FAILED(svcGetThreadPriority(&priority, CUR_THREAD_HANDLE)) ||
        (priority == LOCK_WAIT_PRIORITY && R_FAILED(svcSetThreadPriority(CUR_THREAD_HANDLE, PROGRAM_PRIORITY)))) {
        thread->suppressed = true;
        report_lock_wait_error(thread->runtime, RUNTIME_STATUS_IO_ERROR, "wine_bridge: lock wait priority restore failed");
        thread->suppressed = false;
    }
    return result;
}
#endif
