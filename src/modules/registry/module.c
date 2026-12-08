#include "registry_internal.h"
#include "runtime.h"

typedef struct RegistryGuestBinding {
    GuestProcess *process;
    RegistryStore *store;
    struct RegistryGuestBinding *next;
} RegistryGuestBinding;

typedef struct RegistryRuntime {
    RuntimeContext *context;
    RegistryGuestBinding *guests;
    struct RegistryRuntime *next;
} RegistryRuntime;

static RegistryMutex runtimes_mutex = REGISTRY_MUTEX_INITIALIZER;
static RegistryRuntime *runtimes;

static RegistryRuntime **runtime_position(RuntimeContext *context)
{
    RegistryRuntime **position = &runtimes;
    while (*position && (*position)->context != context) {
        position = &(*position)->next;
    }
    return position;
}

static RegistryGuestBinding **guest_position(RegistryRuntime *runtime, GuestProcess *process)
{
    RegistryGuestBinding **position = &runtime->guests;
    while (*position && (*position)->process != process) {
        position = &(*position)->next;
    }
    return position;
}

static int initialize_registry(RuntimeContext *context)
{
    RegistryRuntime *runtime = calloc(1, sizeof(*runtime));
    if (!runtime) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    runtime->context = context;
    registry_mutex_lock(&runtimes_mutex);
    runtime->next = runtimes;
    runtimes = runtime;
    registry_mutex_unlock(&runtimes_mutex);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus registry_bind_guest(RuntimeContext *context, GuestProcess *process, RegistryStore *store)
{
    if (!context || !store) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RegistryGuestBinding *guest = malloc(sizeof(*guest));
    if (!guest) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    registry_mutex_lock(&runtimes_mutex);
    RegistryRuntime *runtime = *runtime_position(context);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (runtime) {
        if (*guest_position(runtime, process)) {
            status = RUNTIME_STATUS_ALREADY_EXISTS;
        } else {
            status = registry_store_retain(store);
            if (status == RUNTIME_STATUS_OK) {
                *guest = (RegistryGuestBinding){process, store, runtime->guests};
                runtime->guests = guest;
            }
        }
    }
    registry_mutex_unlock(&runtimes_mutex);
    if (status != RUNTIME_STATUS_OK) {
        free(guest);
    }
    return status;
}

RuntimeStatus registry_acquire_guest(RuntimeContext *context, GuestProcess *process, RegistryStore **out_store)
{
    registry_mutex_lock(&runtimes_mutex);
    RegistryRuntime *runtime = *runtime_position(context);
    RegistryGuestBinding *guest = runtime ? *guest_position(runtime, process) : NULL;
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (guest) {
        status = registry_store_retain(guest->store);
        if (status == RUNTIME_STATUS_OK) {
            *out_store = guest->store;
        }
    }
    registry_mutex_unlock(&runtimes_mutex);
    return status;
}

static void release_binding(RegistryGuestBinding *guest)
{
    registry_end_guest_notifications(guest->store, guest->process);
    registry_store_release(guest->store);
    free(guest);
}

RuntimeStatus registry_flush_all(RuntimeContext *context, GuestProcess *process)
{
    if (!context)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RegistryStore *store;
    RuntimeStatus status = registry_acquire_guest(context, process, &store);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = registry_store_flush_all(store);
    registry_store_release(store);
    return status;
}

static void registry_process_exited(RuntimeContext *context, GuestProcess *process)
{
    registry_mutex_lock(&runtimes_mutex);
    RegistryRuntime *runtime = *runtime_position(context);
    RegistryGuestBinding **position = runtime ? guest_position(runtime, process) : NULL;
    RegistryGuestBinding *guest = position ? *position : NULL;
    if (guest) {
        *position = guest->next;
    }
    registry_mutex_unlock(&runtimes_mutex);
    if (guest) {
        release_binding(guest);
    }
}

static void shutdown_registry(RuntimeContext *context)
{
    registry_mutex_lock(&runtimes_mutex);
    RegistryRuntime **position = runtime_position(context);
    RegistryRuntime *runtime = *position;
    if (runtime) {
        *position = runtime->next;
    }
    registry_mutex_unlock(&runtimes_mutex);
    if (!runtime) {
        return;
    }
    while (runtime->guests) {
        RegistryGuestBinding *guest = runtime->guests;
        runtime->guests = guest->next;
        release_binding(guest);
    }
    free(runtime);
}

static int register_registry_handlers(ServerBus *bus, HotPath *hot_path)
{
    (void)hot_path;
    return registry_register_handlers(bus);
}

static const char *const registry_dependencies[] = {"file_system", "synchronization", "processes", NULL};

const RuntimeModule registry_module = {
    .name = "registry",
    .dependencies = registry_dependencies,
    .initialize = initialize_registry,
    .register_handlers = register_registry_handlers,
    .on_process_exited = registry_process_exited,
    .shutdown = shutdown_registry
};

CARAFE_REGISTER_MODULE(registry_module);
