#include "orchestrator_state.h"

static RuntimeContext *active_context;
static Orchestrator *active_orchestrator;
static bool policy_enabled = true;

static int initialize_orchestrator(RuntimeContext *context)
{
    if (active_orchestrator != NULL) {
        return RUNTIME_STATUS_BUSY;
    }
    OrchestratorPlatformOps platform;
    uint32_t available_core_mask;
    RuntimeStatus status = orchestrator_default_platform(&platform, &available_core_mask);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    status = orchestrator_create(&platform, NULL, available_core_mask, &active_orchestrator);
    if (status == RUNTIME_STATUS_OK) {
        active_context = context;
    }
    return status;
}

Orchestrator *orchestrator_runtime_instance(const RuntimeContext *context)
{
    return policy_enabled && context == active_context ? active_orchestrator : NULL;
}

RuntimeStatus orchestrator_start_launch(const RuntimeContext *context, bool enabled)
{
    if (!active_orchestrator || context != active_context)
        return RUNTIME_STATUS_NOT_FOUND;
    policy_enabled = enabled;
#ifdef __SWITCH__
    if (enabled)
        return orchestrator_start_balance_worker(active_orchestrator);
#endif
    return RUNTIME_STATUS_OK;
}

static void on_process_exited(RuntimeContext *context, GuestProcess *process)
{
    orchestrator_process_exited(orchestrator_runtime_instance(context), process);
}

static void shut_down_orchestrator(RuntimeContext *context)
{
    if (context == active_context) {
#ifdef __SWITCH__
        orchestrator_stop_balance_worker(active_orchestrator);
#endif
        orchestrator_destroy(active_orchestrator);
        active_orchestrator = NULL;
        active_context = NULL;
        policy_enabled = true;
    }
}

static const char *const orchestrator_dependencies[] = {"processes", "synchronization", NULL};

const RuntimeModule carafe_extension_orchestrator_module = {
    .name = "orchestrator",
    .dependencies = orchestrator_dependencies,
    .initialize = initialize_orchestrator,
    .on_process_exited = on_process_exited,
    .shutdown = shut_down_orchestrator
};

CARAFE_REGISTER_MODULE(carafe_extension_orchestrator_module);
