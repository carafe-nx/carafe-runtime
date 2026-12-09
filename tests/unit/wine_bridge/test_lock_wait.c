#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch/kernel/thread.h>

#include "lock_wait_abi.h"
#include "logging.h"
#include "wine_bridge.h"

#define CHECK(condition) do { if (!(condition)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); abort(); } } while (0)

static int runtime_token, process_token, orchestrator_token;
static s32 priority = 59;
static s32 expected_wait_priority;
static unsigned queries, changes, waits, role_updates;
static OrchestratorThreadRole last_role = ORCHESTRATOR_GUEST_WORKER;
static bool reject_boost;
static bool rebalance_during_wait;

void wine_nx_thread_set_name(unsigned int tid, const char *name);

Result __wrap_svcArbitrateLock(u32 wait_tag, u32 *location, u32 self_tag);

RuntimeContext *wine_bridge_active_runtime(void)
{
    return (RuntimeContext *)&runtime_token;
}

Orchestrator *orchestrator_runtime_instance(const RuntimeContext *runtime)
{
    CHECK(runtime == wine_bridge_active_runtime());
    return (Orchestrator *)&orchestrator_token;
}

uint32_t orchestrator_available_cores(const Orchestrator *orchestrator)
{
    CHECK(orchestrator == (Orchestrator *)&orchestrator_token);
    return 7;
}

RuntimeStatus orchestrator_set_thread_affinity(Orchestrator *orchestrator, OrchestratorThreadId id, uint32_t mask)
{
    (void)orchestrator;
    (void)id;
    (void)mask;
    abort();
}

OrchestratorThreadRole orchestrator_role_for_thread_name(const char *name)
{
    if (name && !strcmp(name, "dxvk-cs"))
        return ORCHESTRATOR_DXVK_QUEUE;
    return ORCHESTRATOR_GUEST_WORKER;
}

RuntimeStatus orchestrator_set_thread_role(Orchestrator *orchestrator, OrchestratorThreadId id,
                                           OrchestratorThreadRole role)
{
    CHECK(orchestrator == (Orchestrator *)&orchestrator_token && id == threadGetCurHandle());
    ++role_updates;
    last_role = role;
    return RUNTIME_STATUS_OK;
}

Handle threadGetCurHandle(void)
{
    return 1;
}

Result svcGetThreadPriority(s32 *out, Handle handle)
{
    CHECK(handle == CUR_THREAD_HANDLE || handle == threadGetCurHandle());
    ++queries;
    *out = priority;
    return 0;
}

Result svcSetThreadPriority(Handle handle, s32 next)
{
    CHECK(handle == CUR_THREAD_HANDLE);
    ++changes;
    if (reject_boost && next == 58)
        return 1;
    priority = next;
    return 0;
}

Result svcGetThreadCoreMask(s32 *core, u64 *mask, Handle handle)
{
    CHECK(handle == threadGetCurHandle());
    *core = 0;
    *mask = 7;
    return 0;
}

RuntimeStatus wine_bridge_thread_created(RuntimeContext *runtime, const OrchestratorThreadRegistration *registration)
{
    CHECK(runtime == wine_bridge_active_runtime() && registration->base_priority == (uint32_t)priority);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wine_bridge_thread_exited(RuntimeContext *runtime, OrchestratorThreadId id)
{
    CHECK(runtime == wine_bridge_active_runtime() && id == threadGetCurHandle());
    return RUNTIME_STATUS_OK;
}

RuntimeStatus logging_write(RuntimeContext *runtime, const char *line)
{
    CHECK(runtime == wine_bridge_active_runtime());
    if (strncmp(line, "[CORES] ", 8) == 0)
        return RUNTIME_STATUS_OK;
    abort();
}

Result __real_svcArbitrateLock(u32 wait_tag, u32 *location, u32 self_tag)
{
    CHECK(priority == expected_wait_priority && wait_tag == 1 && *location == 2 && self_tag == 3);
    ++waits;
    if (rebalance_during_wait)
        priority = 63;
    return 9;
}

static void arbitrate(s32 expected)
{
    expected_wait_priority = expected;
    u32 location = 2;
    CHECK(__wrap_svcArbitrateLock(1, &location, 3) == 9);
}

int main(void)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    GuestProcess *process = (GuestProcess *)&process_token;
    wine_bridge_track_lock_wait_thread(runtime, process, 101, false);
    wine_nx_thread_set_name(101, "dxvk-cs");
    CHECK(role_updates == 1 && last_role == ORCHESTRATOR_DXVK_QUEUE);
    arbitrate(58);
    CHECK(priority == 59 && changes == 2 && waits == 1);
    wine_bridge_suppress_lock_wait_tracking(true);
    arbitrate(59);
    CHECK(changes == 2 && queries == 3);
    wine_bridge_suppress_lock_wait_tracking(false);
    reject_boost = true;
    arbitrate(59);
    CHECK(priority == 59 && changes == 3);
    reject_boost = false;
    rebalance_during_wait = true;
    arbitrate(58);
    CHECK(priority == 63 && changes == 4);
    rebalance_during_wait = false;
    wine_bridge_untrack_lock_wait_thread();
    priority = 55;
    wine_bridge_track_lock_wait_thread(runtime, process, 102, true);
    unsigned registered_queries = queries;
    arbitrate(55);
    CHECK(queries == registered_queries && changes == 4 && waits == 5);
    wine_bridge_untrack_lock_wait_thread();
    return 0;
}
