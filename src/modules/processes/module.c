#include "processes_internal.h"

static int initialize(RuntimeContext *runtime)
{
    return processes_domain_start(runtime);
}

static int register_handlers(ServerBus *bus, HotPath *hot_path)
{
    (void)hot_path;
    return processes_register_server(bus);
}

static const char *const dependencies[] = {"memory", "synchronization", "logging", NULL};

const RuntimeModule carafe_module_processes = {
    .name = "processes",
    .dependencies = dependencies,
    .initialize = initialize,
    .register_handlers = register_handlers,
    .shutdown = processes_domain_stop
};

CARAFE_REGISTER_MODULE(carafe_module_processes);
