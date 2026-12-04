#include <stdio.h>
#include <stdlib.h>

#include "hot_path.h"
#include "logging.h"
#include "translation_internal.h"

static TranslationState runtime_translation;

TranslationState *translation_active_state(const RuntimeContext *runtime)
{
    return runtime && runtime_translation.runtime == runtime ? &runtime_translation : NULL;
}

TranslationState *translation_unix_state(void)
{
    return runtime_translation.runtime ? &runtime_translation : NULL;
}

void translation_lock(pthread_mutex_t *mutex)
{
    if (pthread_mutex_lock(mutex))
        abort();
}

void translation_unlock(pthread_mutex_t *mutex)
{
    if (pthread_mutex_unlock(mutex))
        abort();
}

void translation_report_cleanup(RuntimeContext *runtime, RuntimeStatus status)
{
    if (status == RUNTIME_STATUS_OK)
        return;
    char line[128];
    snprintf(line, sizeof(line), "[FEX] cleanup failed (%s)", runtime_status_to_string(status));
    if (logging_write(runtime, line) != RUNTIME_STATUS_OK)
        fprintf(stderr, "%s\n", line);
}

RuntimeStatus translation_guest_owner(const TranslationGuest *guest, TranslationGuest *out_owner)
{
    if (!guest)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (guest->machine == TRANSLATION_MACHINE_WOW64) {
        *out_owner = (TranslationGuest){.machine = TRANSLATION_MACHINE_WOW64};
        return RUNTIME_STATUS_OK;
    }
    if (guest->machine != TRANSLATION_MACHINE_ARM64EC || !guest->process || !guest->pid)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_owner = *guest;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus translation_current_guest(TranslationState *state, TranslationGuest *out_guest)
{
    if (!state || !state->operations.current_guest)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    *out_guest = (TranslationGuest){0};
    return state->operations.current_guest(state->bridge, out_guest);
}

static bool is_root_guest(const TranslationState *state, const GuestProcess *process)
{
    return state->operations.is_root_guest && state->operations.is_root_guest(state->bridge, process);
}

RuntimeStatus translation_guest_memory(TranslationState *state, GuestProcess *process,
                                        GuestMemoryContext **out_context)
{
    return memory_context_get(state->runtime, is_root_guest(state, process) ? NULL : process, out_context);
}

RuntimeStatus translation_register_fex_bridge(RuntimeContext *runtime,
                                               const TranslationFexBridge *operations, void *bridge)
{
    if (!runtime || !operations || !operations->identify_guest || !operations->current_guest ||
        (!operations->switch_memory_context && !operations->is_root_guest) ||
        !operations->initialize_wow64_process || !operations->enter ||
        !operations->attach_thread || !operations->handle_exception ||
        !operations->set_code_range || !operations->protect_code)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    TranslationState *state = translation_active_state(runtime);
    if (!state)
        return RUNTIME_STATUS_NOT_FOUND;
    if (state->operations.enter)
        return RUNTIME_STATUS_ALREADY_EXISTS;
    state->operations = *operations;
    state->bridge = bridge;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus run_shared_wow64_initializer(TranslationState *state, GuestProcess *process)
{
    uint64_t (*switch_context)(void *, uint64_t) = state->operations.switch_memory_context;
    if (!switch_context) {
        if (!is_root_guest(state, process))
            return RUNTIME_STATUS_NOT_SUPPORTED;
        return state->operations.initialize_wow64_process(state->bridge);
    }

    uint64_t previous_context = switch_context(state->bridge, 0);
    RuntimeStatus status = state->operations.initialize_wow64_process(state->bridge);
    switch_context(state->bridge, previous_context);
    return status;
}

static RuntimeStatus initialize_shared_wow64(TranslationState *state, GuestProcess *process)
{
    translation_lock(&state->initialize_mutex);
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (!state->wow64_initialized) {
        status = run_shared_wow64_initializer(state, process);
        state->wow64_initialized = status == RUNTIME_STATUS_OK;
    }
    translation_unlock(&state->initialize_mutex);
    return status;
}

static RuntimeStatus execute(RuntimeContext *runtime, GuestProcess *process, uintptr_t entry_point)
{
    if (!runtime || !process || !entry_point)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    TranslationState *state = translation_active_state(runtime);
    if (!state || !state->operations.enter)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    TranslationGuest guest = {0};
    RuntimeStatus status = state->operations.identify_guest(state->bridge, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (guest.process != process || !guest.pid)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (guest.machine != TRANSLATION_MACHINE_WOW64 && guest.machine != TRANSLATION_MACHINE_ARM64EC)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    status = state->operations.attach_thread(state->bridge);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (guest.machine == TRANSLATION_MACHINE_WOW64) {
        status = initialize_shared_wow64(state, process);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    return state->operations.enter(state->bridge, &guest, entry_point);
}

static RuntimeStatus collect_fex_stats(void *user_data, LoggingDiagnosticEmit emit, void *emit_data)
{
    TranslationState *state = user_data;
    translation_lock(&state->registry_mutex);
    size_t visible_size = state->stats_visible_size;
    size_t capacity = state->stats_capacity;
    translation_unlock(&state->registry_mutex);
    if (!capacity)
        return RUNTIME_STATUS_OK;
    char line[128];
    snprintf(line, sizeof(line), "[FEX] thread counters %zu of %zu bytes", visible_size, capacity);
    return emit(emit_data, line);
}

static void destroy_mutex(RuntimeContext *runtime, pthread_mutex_t *mutex)
{
    if (pthread_mutex_destroy(mutex))
        translation_report_cleanup(runtime, RUNTIME_STATUS_INTERNAL_ERROR);
}

static int initialize(RuntimeContext *runtime)
{
    TranslationState *state = &runtime_translation;
    if (state->runtime)
        return RUNTIME_STATUS_BUSY;
    GuestMemoryContext *root;
    RuntimeStatus status = memory_context_get(runtime, NULL, &root);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (pthread_mutex_init(&state->registry_mutex, NULL))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    if (pthread_mutex_init(&state->initialize_mutex, NULL)) {
        destroy_mutex(runtime, &state->registry_mutex);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    status = logging_register_provider(runtime, LOGGING_DIAGNOSTIC_FEX, collect_fex_stats, state);
    if (status != RUNTIME_STATUS_OK) {
        destroy_mutex(runtime, &state->initialize_mutex);
        destroy_mutex(runtime, &state->registry_mutex);
        return status;
    }
    state->root_memory = root;
    state->runtime = runtime;
    return RUNTIME_STATUS_OK;
}

static int register_handlers(ServerBus *bus, HotPath *hot_path)
{
    (void)bus;
    const TranslationHotPath callbacks = {
        .execute = execute,
        .handle_exception = translation_handle_exception
    };
    return hot_path_register_translation(hot_path, &callbacks);
}

static void process_exited(RuntimeContext *runtime, GuestProcess *process)
{
    TranslationState *state = translation_active_state(runtime);
    if (state)
        translation_jit_release_guest(state, process);
}

static void shutdown(RuntimeContext *runtime)
{
    TranslationState *state = translation_active_state(runtime);
    if (!state)
        return;
    translation_report_cleanup(runtime, logging_unregister_provider(runtime, LOGGING_DIAGNOSTIC_FEX));
    translation_jit_release_all(state);
    free(state->stats_base);
    destroy_mutex(runtime, &state->initialize_mutex);
    destroy_mutex(runtime, &state->registry_mutex);
    *state = (TranslationState){0};
}

static const char *const dependencies[] = {"memory", "processes", "logging", NULL};

const RuntimeModule carafe_module_translation = {
    .name = "translation",
    .dependencies = dependencies,
    .initialize = initialize,
    .register_handlers = register_handlers,
    .on_process_exited = process_exited,
    .shutdown = shutdown
};

CARAFE_REGISTER_MODULE(carafe_module_translation);
