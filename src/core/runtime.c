#include "runtime.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#if defined(__ELF__) && (defined(__GNUC__) || defined(__clang__))
extern const RuntimeModule *const __start_carafe_modules[] __attribute__((weak));
extern const RuntimeModule *const __stop_carafe_modules[] __attribute__((weak));
#endif

enum { RUNTIME_INITIAL_MODULE_CAPACITY = 8 };

typedef enum RuntimeState {
    RUNTIME_INACTIVE,
    RUNTIME_STARTING,
    RUNTIME_ACTIVE,
    RUNTIME_NOTIFYING,
    RUNTIME_STOPPING
} RuntimeState;

typedef enum ModuleVisit {
    MODULE_UNVISITED,
    MODULE_VISITING,
    MODULE_VISITED
} ModuleVisit;

typedef struct ModuleRegistration {
    const RuntimeModule *descriptor;
    ModuleVisit visit;
    size_t parent;
    const char *const *next_dependency;
} ModuleRegistration;

struct RuntimeContext {
    ServerBus *bus;
    HotPath hot_path;
    ModuleRegistration *modules;
    size_t module_count;
    size_t module_capacity;
    const RuntimeModule **startup_order;
    size_t initialized_count;
    RuntimeState state;
    bool modules_discovered;
};

RuntimeStatus runtime_create(RuntimeContext **out_context)
{
    if (!out_context) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }

    RuntimeContext *context = malloc(sizeof(*context));
    if (!context) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }

    *context = (RuntimeContext){0};
    RuntimeStatus status = server_bus_create(&context->bus);
    if (status != RUNTIME_STATUS_OK) {
        free(context);
        return status;
    }

    *out_context = context;
    return RUNTIME_STATUS_OK;
}

ServerBus *runtime_server_bus(RuntimeContext *context)
{
    return context ? context->bus : NULL;
}

HotPath *runtime_hot_path(RuntimeContext *context)
{
    return context ? &context->hot_path : NULL;
}

static size_t find_module(const RuntimeContext *context, const char *name)
{
    for (size_t index = 0; index < context->module_count; ++index) {
        if (strcmp(context->modules[index].descriptor->name, name) == 0) {
            return index;
        }
    }
    return SIZE_MAX;
}

static RuntimeStatus grow_module_storage(RuntimeContext *context)
{
    const size_t capacity_limit = SIZE_MAX / sizeof(*context->modules);
    if (context->module_capacity == capacity_limit) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }

    size_t growth = context->module_capacity ? context->module_capacity : RUNTIME_INITIAL_MODULE_CAPACITY;
    if (growth > capacity_limit - context->module_capacity) {
        growth = capacity_limit - context->module_capacity;
    }

    size_t capacity = context->module_capacity + growth;
    ModuleRegistration *modules = realloc(context->modules, capacity * sizeof(*modules));
    if (!modules) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }

    context->modules = modules;
    context->module_capacity = capacity;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus runtime_register_module(RuntimeContext *context, const RuntimeModule *module)
{
    if (!context || !module || !module->name || !module->name[0]) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (context->state != RUNTIME_INACTIVE) {
        return RUNTIME_STATUS_BUSY;
    }
    if (find_module(context, module->name) != SIZE_MAX) {
        return RUNTIME_STATUS_ALREADY_EXISTS;
    }
    if (context->module_count == context->module_capacity) {
        RuntimeStatus status = grow_module_storage(context);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
    }

    context->modules[context->module_count++] = (ModuleRegistration){.descriptor = module};
    return RUNTIME_STATUS_OK;
}

RuntimeStatus runtime_discover_modules(RuntimeContext *context)
{
    if (!context) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (context->modules_discovered) {
        return RUNTIME_STATUS_OK;
    }
    if (context->state != RUNTIME_INACTIVE) {
        return RUNTIME_STATUS_BUSY;
    }

#if defined(__ELF__) && (defined(__GNUC__) || defined(__clang__))
    if (__start_carafe_modules && __stop_carafe_modules) {
        const size_t explicit_module_count = context->module_count;
        for (const RuntimeModule *const *entry = __start_carafe_modules; entry != __stop_carafe_modules;
             ++entry) {
            RuntimeStatus status = runtime_register_module(context, *entry);
            if (status != RUNTIME_STATUS_OK) {
                context->module_count = explicit_module_count;
                return status;
            }
        }
    }
#endif

    context->modules_discovered = true;
    return RUNTIME_STATUS_OK;
}

static void begin_module_visit(ModuleRegistration *registration, size_t parent)
{
    registration->visit = MODULE_VISITING;
    registration->parent = parent;
    registration->next_dependency = registration->descriptor->dependencies;
}

static RuntimeStatus order_module_dependencies(RuntimeContext *context, size_t index, size_t *ordered_count)
{
    begin_module_visit(&context->modules[index], SIZE_MAX);
    while (index != SIZE_MAX) {
        ModuleRegistration *registration = &context->modules[index];
        if (!registration->next_dependency || !*registration->next_dependency) {
            registration->visit = MODULE_VISITED;
            context->startup_order[(*ordered_count)++] = registration->descriptor;
            index = registration->parent;
            continue;
        }

        size_t dependency = find_module(context, *registration->next_dependency++);
        if (dependency == SIZE_MAX) {
            return RUNTIME_STATUS_MISSING_DEPENDENCY;
        }
        if (context->modules[dependency].visit == MODULE_VISITING) {
            return RUNTIME_STATUS_CYCLE_DETECTED;
        }
        if (context->modules[dependency].visit == MODULE_UNVISITED) {
            begin_module_visit(&context->modules[dependency], index);
            index = dependency;
        }
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus sort_modules(RuntimeContext *context)
{
    if (!context->module_count) {
        return RUNTIME_STATUS_OK;
    }

    context->startup_order = malloc(context->module_count * sizeof(*context->startup_order));
    if (!context->startup_order) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }

    size_t ordered_count = 0;
    for (size_t index = 0; index < context->module_count; ++index) {
        context->modules[index].visit = MODULE_UNVISITED;
    }
    for (size_t index = 0; index < context->module_count; ++index) {
        if (context->modules[index].visit == MODULE_UNVISITED) {
            RuntimeStatus status = order_module_dependencies(context, index, &ordered_count);
            if (status != RUNTIME_STATUS_OK) {
                free(context->startup_order);
                context->startup_order = NULL;
                return status;
            }
        }
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus module_result(int result)
{
    if (result < RUNTIME_STATUS_OK || result > RUNTIME_STATUS_INTERNAL_ERROR) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    return (RuntimeStatus)result;
}

static RuntimeStatus initialize_modules(RuntimeContext *context)
{
    while (context->initialized_count < context->module_count) {
        const RuntimeModule *module = context->startup_order[context->initialized_count];
        if (module->initialize) {
            RuntimeStatus status = module_result(module->initialize(context));
            if (status != RUNTIME_STATUS_OK) {
                return status;
            }
        }
        ++context->initialized_count;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus register_module_handlers(RuntimeContext *context)
{
    for (size_t index = 0; index < context->module_count; ++index) {
        const RuntimeModule *module = context->startup_order[index];
        if (module->register_handlers) {
            RuntimeStatus status = module_result(module->register_handlers(context->bus, &context->hot_path));
            if (status != RUNTIME_STATUS_OK) {
                return status;
            }
        }
    }
    return RUNTIME_STATUS_OK;
}

static void stop_modules(RuntimeContext *context)
{
    context->state = RUNTIME_STOPPING;
    handle_table_close_all(server_bus_global_handles(context->bus));

    while (context->initialized_count) {
        const RuntimeModule *module = context->startup_order[--context->initialized_count];
        if (module->shutdown) {
            module->shutdown(context);
        }
    }

    server_bus_clear_handlers(context->bus);
    hot_path_initialize(&context->hot_path);
    free(context->startup_order);
    context->startup_order = NULL;
    context->state = RUNTIME_INACTIVE;
}

RuntimeStatus runtime_initialize(RuntimeContext *context)
{
    if (!context) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (context->state != RUNTIME_INACTIVE) {
        return RUNTIME_STATUS_BUSY;
    }

    RuntimeStatus status = sort_modules(context);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }

    context->state = RUNTIME_STARTING;
    status = initialize_modules(context);
    if (status == RUNTIME_STATUS_OK) {
        status = register_module_handlers(context);
    }
    if (status != RUNTIME_STATUS_OK) {
        stop_modules(context);
        return status;
    }

    context->state = RUNTIME_ACTIVE;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus begin_process_notification(RuntimeContext *context, GuestProcess *process)
{
    if (!context || !process) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (context->state != RUNTIME_ACTIVE) {
        return RUNTIME_STATUS_BUSY;
    }

    context->state = RUNTIME_NOTIFYING;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus runtime_notify_process_created(RuntimeContext *context, GuestProcess *process)
{
    RuntimeStatus status = begin_process_notification(context, process);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }

    for (size_t index = 0; index < context->module_count; ++index) {
        const RuntimeModule *module = context->startup_order[index];
        if (module->on_process_created) {
            module->on_process_created(context, process);
        }
    }

    context->state = RUNTIME_ACTIVE;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus runtime_notify_process_exited(RuntimeContext *context, GuestProcess *process)
{
    RuntimeStatus status = begin_process_notification(context, process);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }

    for (size_t remaining = context->module_count; remaining > 0; --remaining) {
        const RuntimeModule *module = context->startup_order[remaining - 1];
        if (module->on_process_exited) {
            module->on_process_exited(context, process);
        }
    }

    context->state = RUNTIME_ACTIVE;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus runtime_shutdown(RuntimeContext *context)
{
    if (!context) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (context->state == RUNTIME_INACTIVE) {
        return RUNTIME_STATUS_OK;
    }
    if (context->state != RUNTIME_ACTIVE) {
        return RUNTIME_STATUS_BUSY;
    }

    stop_modules(context);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus runtime_destroy(RuntimeContext *context)
{
    if (!context) {
        return RUNTIME_STATUS_OK;
    }

    RuntimeStatus status = runtime_shutdown(context);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }

    server_bus_destroy(context->bus);
    free(context->modules);
    free(context);
    return RUNTIME_STATUS_OK;
}
