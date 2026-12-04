#include "memory_internal.h"

static int initialize(RuntimeContext *runtime)
{
    return memory_start(runtime);
}

static int register_handlers(ServerBus *bus, HotPath *hot_path)
{
    static const MemoryHotPath callbacks = {
        .allocate = memory_allocate_native,
        .release = memory_release_native
    };
    RuntimeStatus status = memory_register_server(bus);
    if (status != RUNTIME_STATUS_OK)
        return status;
    return hot_path_register_memory(hot_path, &callbacks);
}

static void process_exited(RuntimeContext *runtime, GuestProcess *process)
{
    RuntimeStatus status = memory_context_destroy(runtime, process);
    if (status != RUNTIME_STATUS_NOT_FOUND)
        memory_report_cleanup(status);
}

static const char *const dependencies[] = {"logging", NULL};

const RuntimeModule carafe_module_memory = {
    .name = "memory",
    .dependencies = dependencies,
    .initialize = initialize,
    .register_handlers = register_handlers,
    .on_process_exited = process_exited,
    .shutdown = memory_stop
};

CARAFE_REGISTER_MODULE(carafe_module_memory);
