#include "windowing_internal.h"

static pthread_mutex_t states_lock = PTHREAD_MUTEX_INITIALIZER;
static WindowingState *states;

static void lock_mutex(pthread_mutex_t *mutex)
{
    if (pthread_mutex_lock(mutex) != 0) {
        abort();
    }
}

static void unlock_mutex(pthread_mutex_t *mutex)
{
    if (pthread_mutex_unlock(mutex) != 0) {
        abort();
    }
}

static WindowingState **state_link(const RuntimeContext *context)
{
    WindowingState **link = &states;
    while (*link && (*link)->context != context) {
        link = &(*link)->next;
    }
    return link;
}

RuntimeStatus windowing_lock_state(RuntimeContext *context, WindowingState **out_state)
{
    if (!context) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    lock_mutex(&states_lock);
    WindowingState *state = *state_link(context);
    if (state) {
        lock_mutex(&state->lock);
    }
    unlock_mutex(&states_lock);
    if (!state) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    *out_state = state;
    return RUNTIME_STATUS_OK;
}

void windowing_unlock_state(WindowingState *state)
{
    unlock_mutex(&state->lock);
}

RuntimeStatus windowing_lock_guest(RuntimeContext *context, GuestProcess *process, WindowingGuest **out_guest)
{
    if (!process) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(context, &state);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingGuest *guest = *windowing_guest_link(state, process);
    if (!guest) {
        windowing_unlock_state(state);
        return RUNTIME_STATUS_NOT_FOUND;
    }
    *out_guest = guest;
    return RUNTIME_STATUS_OK;
}

static int initialize_windowing(RuntimeContext *context)
{
    SynchronizationDomain *synchronization = synchronization_get_domain(context);
    if (!synchronization) {
        return RUNTIME_STATUS_MISSING_DEPENDENCY;
    }
    WindowingState *state = calloc(1, sizeof(*state));
    if (!state) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    if (pthread_mutex_init(&state->lock, NULL) != 0) {
        free(state);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    RuntimeStatus status = handle_table_create(&state->handles);
    if (status != RUNTIME_STATUS_OK) {
        if (pthread_mutex_destroy(&state->lock) != 0) {
            abort();
        }
        free(state);
        return status;
    }
    state->context = context;
    state->pad_profile.gyro_detached = false;
    state->pad_profile.gyro_joycon = 2;
    state->pad_profile.gyro_sensitivity = 100;
    state->gyro_enabled = true;
    windowing_initialize_display(&state->display);
    state->synchronization = synchronization;

    lock_mutex(&states_lock);
    state->next = states;
    states = state;
    unlock_mutex(&states_lock);
    return RUNTIME_STATUS_OK;
}

static void process_exited(RuntimeContext *context, GuestProcess *process)
{
    WindowingState *state;
    if (windowing_lock_state(context, &state) == RUNTIME_STATUS_OK) {
        WindowingGuest **link = windowing_guest_link(state, process);
        if (*link) {
            WindowingGuest *guest = *link;
            *link = guest->next;
            windowing_destroy_guest(guest);
        }
        windowing_unlock_state(state);
    }
}

static void shutdown_windowing(RuntimeContext *context)
{
    lock_mutex(&states_lock);
    WindowingState **link = state_link(context);
    WindowingState *state = *link;
    if (!state) {
        unlock_mutex(&states_lock);
        return;
    }
    lock_mutex(&state->lock);
    *link = state->next;
    unlock_mutex(&states_lock);

    while (state->guests) {
        WindowingGuest *guest = state->guests;
        state->guests = guest->next;
        windowing_destroy_guest(guest);
    }
    windowing_drop_input_edges_locked(state);
    windowing_destroy_session(state);
    handle_table_destroy(state->handles);
    windowing_unlock_state(state);
    if (pthread_mutex_destroy(&state->lock) != 0) {
        abort();
    }
    free(state);
}

static const char *const dependencies[] = { "graphics", "synchronization", "processes", "memory", NULL };

const RuntimeModule windowing_module = {
    .name = "windowing",
    .dependencies = dependencies,
    .initialize = initialize_windowing,
    .register_handlers = windowing_register_handlers,
    .on_process_exited = process_exited,
    .shutdown = shutdown_windowing
};

CARAFE_REGISTER_MODULE(windowing_module);
