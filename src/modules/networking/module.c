#include "networking_internal.h"
#include "runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct NetworkProcessBinding {
    struct NetworkProcessBinding *next;
    GuestProcess *process;
    uint32_t process_id;
} NetworkProcessBinding;

typedef struct NetworkRuntime {
    struct NetworkRuntime *next;
    RuntimeContext *context;
    Networking *networking;
    NetworkProcessBinding *processes;
} NetworkRuntime;

static pthread_mutex_t runtime_lock = PTHREAD_MUTEX_INITIALIZER;
static NetworkRuntime *runtimes;

static NetworkRuntime **runtime_link(RuntimeContext *context)
{
    NetworkRuntime **link = &runtimes;
    while (*link && (*link)->context != context) {
        link = &(*link)->next;
    }
    return link;
}

static NetworkProcessBinding **process_link(NetworkRuntime *runtime, GuestProcess *process)
{
    NetworkProcessBinding **link = &runtime->processes;
    while (*link && (*link)->process != process) {
        link = &(*link)->next;
    }
    return link;
}

static void report_cleanup_status(RuntimeStatus status)
{
    if (status != RUNTIME_STATUS_OK) {
        fprintf(stderr, "networking cleanup failed (%s)\n", runtime_status_to_string(status));
    }
}

static int initialize_networking(RuntimeContext *context)
{
    AsyncQueue *queue = async_io_runtime_queue(context);
    if (!queue) {
        return RUNTIME_STATUS_MISSING_DEPENDENCY;
    }
    NetworkRuntime *runtime = calloc(1, sizeof(*runtime));
    if (!runtime) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    RuntimeStatus status = network_backend_initialize();
    if (status != RUNTIME_STATUS_OK) {
        free(runtime);
        return status;
    }
    status = networking_create(queue, &network_backend_operations, NULL, synchronization_get_direct_ops(context),
                               &runtime->networking);
    if (status == RUNTIME_STATUS_OK)
        status = network_start_readiness(runtime->networking);
    if (status != RUNTIME_STATUS_OK) {
        report_cleanup_status(networking_destroy(runtime->networking));
        network_backend_shutdown();
        free(runtime);
        return status;
    }
    if (pthread_mutex_lock(&runtime_lock)) {
        report_cleanup_status(networking_destroy(runtime->networking));
        network_backend_shutdown();
        free(runtime);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    runtime->context = context;
    runtime->next = runtimes;
    runtimes = runtime;
    pthread_mutex_unlock(&runtime_lock);
    return RUNTIME_STATUS_OK;
}

Networking *networking_runtime(RuntimeContext *context)
{
    if (pthread_mutex_lock(&runtime_lock)) {
        return NULL;
    }
    NetworkRuntime *runtime = *runtime_link(context);
    Networking *networking = runtime ? runtime->networking : NULL;
    pthread_mutex_unlock(&runtime_lock);
    return networking;
}

static RuntimeStatus add_binding(NetworkRuntime *runtime, NetworkProcessBinding *binding)
{
    if (!runtime) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    for (NetworkProcessBinding *current = runtime->processes; current; current = current->next) {
        if (current->process == binding->process || current->process_id == binding->process_id) {
            return RUNTIME_STATUS_ALREADY_EXISTS;
        }
    }
    binding->next = runtime->processes;
    runtime->processes = binding;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus networking_bind_process(RuntimeContext *context, GuestProcess *process, uint32_t process_id)
{
    if (!context || !process || !process_id) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    NetworkProcessBinding *binding = malloc(sizeof(*binding));
    if (!binding) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    *binding = (NetworkProcessBinding){.process = process, .process_id = process_id};
    if (pthread_mutex_lock(&runtime_lock)) {
        free(binding);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    RuntimeStatus status = add_binding(*runtime_link(context), binding);
    pthread_mutex_unlock(&runtime_lock);
    if (status != RUNTIME_STATUS_OK) {
        free(binding);
    }
    return status;
}

static void networking_process_exited(RuntimeContext *context, GuestProcess *process)
{
    if (pthread_mutex_lock(&runtime_lock)) {
        report_cleanup_status(RUNTIME_STATUS_INTERNAL_ERROR);
        return;
    }
    NetworkRuntime *runtime = *runtime_link(context);
    NetworkProcessBinding **link = runtime ? process_link(runtime, process) : NULL;
    NetworkProcessBinding *binding = link ? *link : NULL;
    if (binding) {
        *link = binding->next;
    }
    pthread_mutex_unlock(&runtime_lock);
    if (binding) {
        report_cleanup_status(networking_remove_process(runtime->networking, binding->process_id));
        free(binding);
    }
}

static void shutdown_networking(RuntimeContext *context)
{
    if (pthread_mutex_lock(&runtime_lock)) {
        report_cleanup_status(RUNTIME_STATUS_INTERNAL_ERROR);
        return;
    }
    NetworkRuntime **link = runtime_link(context);
    NetworkRuntime *runtime = *link;
    if (runtime) {
        *link = runtime->next;
    }
    pthread_mutex_unlock(&runtime_lock);
    if (!runtime) {
        return;
    }
    report_cleanup_status(networking_destroy(runtime->networking));
    while (runtime->processes) {
        NetworkProcessBinding *binding = runtime->processes;
        runtime->processes = binding->next;
        free(binding);
    }
    network_backend_shutdown();
    free(runtime);
}

static RuntimeStatus resolve_socket(RuntimeContext *context, GuestProcess *process, ServerHandle handle,
                                    Networking **out_networking, NetworkSocketKey *out_key)
{
    if (!process) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&runtime_lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    NetworkRuntime *runtime = *runtime_link(context);
    NetworkProcessBinding *binding = runtime ? *process_link(runtime, process) : NULL;
    Networking *networking = binding ? runtime->networking : NULL;
    uint32_t process_id = binding ? binding->process_id : 0;
    pthread_mutex_unlock(&runtime_lock);
    if (!networking) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    *out_networking = networking;
    return network_socket_lookup(networking, process_id, handle, out_key);
}

static RuntimeStatus handle_socket_io(RuntimeContext *context, GuestProcess *process,
                                      const ServerRequest *request, ServerReply *reply)
{
    if (request->size != sizeof(AsyncRegistration) || reply->capacity < sizeof(NetworkSocketIoReply)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    AsyncRegistration input;
    memcpy(&input, request->data, sizeof(input));
    Networking *networking;
    NetworkSocketKey key;
    RuntimeStatus status = resolve_socket(context, process, input.handle, &networking, &key);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    NetworkSocket *socket;
    status = network_pin_socket(networking, key, &socket);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    input.direction = request->opcode == NETWORK_OPCODE_SEND ? ASYNC_WRITE : ASYNC_READ;
    AsyncSubmission submission;
    ServerRequest registration = {.opcode = ASYNC_OPCODE_REGISTER, .data = &input, .size = sizeof(input)};
    ServerReply registered = {.data = &submission, .capacity = sizeof(submission)};
    status = server_bus_dispatch(runtime_server_bus(context), context, process, &registration, &registered);
    if (status == RUNTIME_STATUS_OK && submission.id)
        network_arm_socket_operation(socket, input.direction, submission.id);
    RuntimeStatus release_status = network_unpin_socket(networking, socket);
    if (status != RUNTIME_STATUS_OK || release_status != RUNTIME_STATUS_OK) {
        return status == RUNTIME_STATUS_OK ? release_status : status;
    }
    NetworkSocketIoReply output = {
        .key = key, .operation_id = submission.id, .information = submission.result.information,
        .status = submission.result.status
    };
    memcpy(reply->data, &output, sizeof(output));
    reply->size = sizeof(output);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus handle_socket_events(RuntimeContext *context, GuestProcess *process,
                                          const ServerRequest *request, ServerReply *reply)
{
    if (request->size != sizeof(ServerHandle) || reply->capacity < sizeof(NetworkAfdEvents)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    ServerHandle handle;
    memcpy(&handle, request->data, sizeof(handle));
    Networking *networking;
    NetworkSocketKey key;
    RuntimeStatus status = resolve_socket(context, process, handle, &networking, &key);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    NetworkAfdEvents output;
    status = network_socket_take_events(networking, key, &output);
    if (status == RUNTIME_STATUS_OK) {
        memcpy(reply->data, &output, sizeof(output));
        reply->size = sizeof(output);
    }
    return status;
}

static int register_networking_handlers(ServerBus *bus, HotPath *hot_path)
{
    (void)hot_path;
    RuntimeStatus status = server_bus_register_handler(bus, NETWORK_OPCODE_RECEIVE, handle_socket_io);
    if (status == RUNTIME_STATUS_OK) {
        status = server_bus_register_handler(bus, NETWORK_OPCODE_SEND, handle_socket_io);
    }
    return status == RUNTIME_STATUS_OK ?
           server_bus_register_handler(bus, NETWORK_OPCODE_GET_EVENTS, handle_socket_events) : status;
}

static const char *const networking_dependencies[] = {"file_system", "async_io", "synchronization", NULL};

const RuntimeModule networking_module = {
    .name = "networking",
    .dependencies = networking_dependencies,
    .initialize = initialize_networking,
    .register_handlers = register_networking_handlers,
    .on_process_exited = networking_process_exited,
    .shutdown = shutdown_networking
};

CARAFE_REGISTER_MODULE(networking_module);
