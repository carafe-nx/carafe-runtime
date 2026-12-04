#include "named_pipes_internal.h"

#include <stdlib.h>

static pthread_mutex_t registry_lock = PTHREAD_MUTEX_INITIALIZER;
static PipeRuntime *runtimes;

static PipeRuntime **find_runtime_link(RuntimeContext *context)
{
    PipeRuntime **link = &runtimes;
    while (*link && (*link)->context != context) {
        link = &(*link)->next;
    }
    return link;
}

PipeRuntime *pipe_runtime_find(RuntimeContext *context)
{
    if (pthread_mutex_lock(&registry_lock)) {
        return NULL;
    }
    PipeRuntime *runtime = *find_runtime_link(context);
    pthread_mutex_unlock(&registry_lock);
    return runtime;
}

void pipe_runtime_retain(PipeRuntime *runtime)
{
    atomic_fetch_add_explicit(&runtime->references, 1, memory_order_relaxed);
}

void pipe_runtime_release(PipeRuntime *runtime)
{
    if (atomic_fetch_sub_explicit(&runtime->references, 1, memory_order_acq_rel) == 1) {
        pthread_cond_destroy(&runtime->changed);
        pthread_cond_destroy(&runtime->available);
        pthread_mutex_destroy(&runtime->state_lock);
        pthread_mutex_destroy(&runtime->control_lock);
        free(runtime);
    }
}

static bool initialize_mutexes(PipeRuntime *runtime)
{
    if (pthread_mutex_init(&runtime->control_lock, NULL)) {
        return false;
    }
    if (pthread_mutex_init(&runtime->state_lock, NULL)) {
        pthread_mutex_destroy(&runtime->control_lock);
        return false;
    }
    return true;
}

static bool initialize_conditions(PipeRuntime *runtime)
{
    if (pthread_cond_init(&runtime->available, NULL)) {
        return false;
    }
    if (pthread_cond_init(&runtime->changed, NULL)) {
        pthread_cond_destroy(&runtime->available);
        return false;
    }
    return true;
}

static RuntimeStatus prepare_runtime(PipeRuntime *runtime, RuntimeContext *context)
{
    runtime->context = context;
    runtime->queue = async_io_runtime_queue(context);
    if (!runtime->queue) {
        return RUNTIME_STATUS_MISSING_DEPENDENCY;
    }
    runtime->poller = async_queue_poller(runtime->queue);
    if (!initialize_mutexes(runtime)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    if (!initialize_conditions(runtime)) {
        pthread_mutex_destroy(&runtime->state_lock);
        pthread_mutex_destroy(&runtime->control_lock);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    runtime->notification_tail = &runtime->notifications;
    atomic_init(&runtime->references, 1);
    return RUNTIME_STATUS_OK;
}

static int initialize_named_pipes(RuntimeContext *context)
{
    PipeRuntime *runtime = calloc(1, sizeof(*runtime));
    if (!runtime) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    RuntimeStatus status = prepare_runtime(runtime, context);
    if (status != RUNTIME_STATUS_OK) {
        free(runtime);
        return status;
    }
    if (pthread_mutex_lock(&registry_lock)) {
        pipe_runtime_release(runtime);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    if (pthread_create(&runtime->dispatcher, NULL, pipe_dispatch_readiness, runtime)) {
        pthread_mutex_unlock(&registry_lock);
        pipe_runtime_release(runtime);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    runtime->next = runtimes;
    runtimes = runtime;
    pthread_mutex_unlock(&registry_lock);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus add_process_binding(PipeRuntime *runtime, PipeProcess *binding)
{
    for (PipeProcess *existing = runtime->processes; existing; existing = existing->next) {
        if (existing->guest == binding->guest || existing->id == binding->id) {
            return RUNTIME_STATUS_ALREADY_EXISTS;
        }
    }
    binding->next = runtime->processes;
    runtime->processes = binding;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus named_pipes_bind_process(RuntimeContext *context, GuestProcess *process, uint32_t process_id)
{
    if (!process || !process_id) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    PipeRuntime *runtime = pipe_runtime_find(context);
    if (!runtime) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    PipeProcess *binding = calloc(1, sizeof(*binding));
    if (!binding) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    binding->guest = process;
    binding->id = process_id;
    if (pthread_mutex_lock(&runtime->control_lock)) {
        free(binding);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    pthread_mutex_lock(&runtime->state_lock);
    RuntimeStatus status = add_process_binding(runtime, binding);
    pthread_mutex_unlock(&runtime->state_lock);
    pthread_mutex_unlock(&runtime->control_lock);
    if (status != RUNTIME_STATUS_OK) {
        free(binding);
    }
    return status;
}

static PipeProcess *remove_process_binding(PipeRuntime *runtime, GuestProcess *process)
{
    PipeProcess **link = &runtime->processes;
    while (*link && (*link)->guest != process) {
        link = &(*link)->next;
    }
    PipeProcess *binding = *link;
    if (binding) {
        *link = binding->next;
    }
    return binding;
}

static void named_pipes_process_exited(RuntimeContext *context, GuestProcess *process)
{
    PipeRuntime *runtime = pipe_runtime_find(context);
    if (!runtime || pthread_mutex_lock(&runtime->control_lock)) {
        return;
    }
    pthread_mutex_lock(&runtime->state_lock);
    PipeProcess *binding = remove_process_binding(runtime, process);
    pthread_mutex_unlock(&runtime->state_lock);
    if (binding) {
        pipe_close_process(runtime, binding);
        free(binding);
    }
    pthread_mutex_unlock(&runtime->control_lock);
}

static void stop_dispatcher(PipeRuntime *runtime)
{
    pthread_mutex_lock(&runtime->state_lock);
    runtime->stopping = true;
    pthread_cond_broadcast(&runtime->available);
    pthread_cond_signal(&runtime->changed);
    pthread_mutex_unlock(&runtime->state_lock);
    pthread_join(runtime->dispatcher, NULL);
}

static void shutdown_named_pipes(RuntimeContext *context)
{
    if (pthread_mutex_lock(&registry_lock)) {
        return;
    }
    PipeRuntime **link = find_runtime_link(context);
    PipeRuntime *runtime = *link;
    if (runtime) {
        *link = runtime->next;
    }
    pthread_mutex_unlock(&registry_lock);
    if (!runtime) {
        return;
    }
    stop_dispatcher(runtime);
    while (runtime->processes) {
        PipeProcess *process = runtime->processes;
        runtime->processes = process->next;
        pipe_close_process(runtime, process);
        free(process);
    }
    pipe_runtime_release(runtime);
}

static const char *const named_pipe_dependencies[] = {"file_system", "async_io", "synchronization", NULL};

const RuntimeModule named_pipes_module = {
    .name = "named_pipes",
    .dependencies = named_pipe_dependencies,
    .initialize = initialize_named_pipes,
    .register_handlers = pipe_register_handlers,
    .on_process_exited = named_pipes_process_exited,
    .shutdown = shutdown_named_pipes
};

CARAFE_REGISTER_MODULE(named_pipes_module);
