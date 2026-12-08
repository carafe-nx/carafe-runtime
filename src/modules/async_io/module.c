#include "async_internal.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

enum { ASYNC_COMPLETION_OBJECT_TYPE = 0x41534350 };

typedef struct AsyncProcessBinding {
    struct AsyncProcessBinding *next;
    GuestProcess *process;
    uint32_t process_id;
    AsyncDeliveryOps delivery;
    void *delivery_context;
    HandleTable *ports;
} AsyncProcessBinding;

typedef struct AsyncRuntime {
    struct AsyncRuntime *next;
    RuntimeContext *context;
    AsyncQueue *queue;
    AsyncProcessBinding *processes;
} AsyncRuntime;

static pthread_mutex_t runtime_lock = PTHREAD_MUTEX_INITIALIZER;
static AsyncRuntime *async_runtimes;

typedef struct NamedCompletionPort {
    struct NamedCompletionPort *next;
    RuntimeContext *runtime;
    IoCompletionPort *port;
    size_t handles;
    char name[];
} NamedCompletionPort;

static pthread_mutex_t names_lock = PTHREAD_MUTEX_INITIALIZER;
static NamedCompletionPort *named_ports;

static AsyncRuntime **find_runtime(RuntimeContext *context)
{
    AsyncRuntime **link = &async_runtimes;
    while (*link && (*link)->context != context) {
        link = &(*link)->next;
    }
    return link;
}

static AsyncProcessBinding **find_process(AsyncRuntime *runtime, GuestProcess *process)
{
    AsyncProcessBinding **link = &runtime->processes;
    while (*link && (*link)->process != process) {
        link = &(*link)->next;
    }
    return link;
}

static bool process_exists(const AsyncRuntime *runtime, GuestProcess *process, uint32_t process_id)
{
    for (const AsyncProcessBinding *binding = runtime->processes; binding; binding = binding->next) {
        if (binding->process == process || binding->process_id == process_id) {
            return true;
        }
    }
    return false;
}

static int initialize_async_io(RuntimeContext *context)
{
    AsyncRuntime *runtime = calloc(1, sizeof(*runtime));
    if (!runtime) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    RuntimeStatus status = async_queue_create(&runtime->queue);
    if (status != RUNTIME_STATUS_OK) {
        free(runtime);
        return status;
    }
    if (pthread_mutex_lock(&runtime_lock)) {
        async_queue_destroy(runtime->queue);
        free(runtime);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }

    runtime->context = context;
    runtime->next = async_runtimes;
    async_runtimes = runtime;
    pthread_mutex_unlock(&runtime_lock);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus bind_process(AsyncRuntime *runtime, GuestProcess *process, uint32_t process_id,
                                  const AsyncDeliveryOps *delivery, void *delivery_context)
{
    if (!runtime) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    if (process_exists(runtime, process, process_id)) {
        return RUNTIME_STATUS_ALREADY_EXISTS;
    }
    AsyncProcessBinding *binding = calloc(1, sizeof(*binding));
    if (!binding) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    RuntimeStatus status = handle_table_create(&binding->ports);
    if (status != RUNTIME_STATUS_OK) {
        free(binding);
        return status;
    }

    binding->process = process;
    binding->process_id = process_id;
    if (delivery) {
        binding->delivery = *delivery;
    }
    binding->delivery_context = delivery_context;
    binding->next = runtime->processes;
    runtime->processes = binding;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus async_io_bind_process(RuntimeContext *context, GuestProcess *process, uint32_t process_id,
                                    const AsyncDeliveryOps *delivery, void *delivery_context)
{
    if (!context || !process || !process_id) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&runtime_lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }

    RuntimeStatus status = bind_process(*find_runtime(context), process, process_id, delivery, delivery_context);
    pthread_mutex_unlock(&runtime_lock);
    return status;
}

AsyncQueue *async_io_runtime_queue(RuntimeContext *context)
{
    if (pthread_mutex_lock(&runtime_lock)) {
        return NULL;
    }
    AsyncRuntime *runtime = *find_runtime(context);
    AsyncQueue *queue = runtime ? runtime->queue : NULL;
    pthread_mutex_unlock(&runtime_lock);
    return queue;
}

static void release_process(AsyncQueue *queue, AsyncProcessBinding *binding)
{
    size_t count;
    async_queue_cancel_process(queue, binding->process_id, &count);
    handle_table_destroy(binding->ports);
    free(binding);
}

static void async_process_exited(RuntimeContext *context, GuestProcess *process)
{
    if (pthread_mutex_lock(&runtime_lock)) {
        return;
    }
    AsyncRuntime *runtime = *find_runtime(context);
    AsyncProcessBinding **link = runtime ? find_process(runtime, process) : NULL;
    AsyncProcessBinding *binding = link ? *link : NULL;
    if (binding) {
        *link = binding->next;
    }
    pthread_mutex_unlock(&runtime_lock);
    if (binding) {
        release_process(runtime->queue, binding);
    }
}

static void shutdown_async_io(RuntimeContext *context)
{
    if (pthread_mutex_lock(&runtime_lock)) {
        return;
    }
    AsyncRuntime **link = find_runtime(context);
    AsyncRuntime *runtime = *link;
    if (runtime) {
        *link = runtime->next;
    }
    pthread_mutex_unlock(&runtime_lock);
    if (!runtime) {
        return;
    }

    while (runtime->processes) {
        AsyncProcessBinding *binding = runtime->processes;
        runtime->processes = binding->next;
        release_process(runtime->queue, binding);
    }
    async_queue_destroy(runtime->queue);
    free(runtime);
}

static void close_completion_object(ServerObject *object)
{
    IoCompletionPort *port = server_object_data(object);
    if (pthread_mutex_lock(&names_lock))
        abort();
    NamedCompletionPort **link = &named_ports;
    while (*link && (*link)->port != port)
        link = &(*link)->next;
    bool last = !*link || !--(*link)->handles;
    if (*link && last) {
        NamedCompletionPort *name = *link;
        *link = name->next;
        free(name);
    }
    pthread_mutex_unlock(&names_lock);
    if (last)
        io_completion_port_close(port);
}

static void destroy_completion_object(ServerObject *object)
{
    io_completion_port_release(server_object_data(object));
}

static RuntimeStatus publish_completion_handle(HandleTable *handles, IoCompletionPort *port, ServerHandle *out_handle)
{
    static const ServerObjectOps operations = {close_completion_object, destroy_completion_object};
    ServerObject *object;
    RuntimeStatus status = server_object_create(ASYNC_COMPLETION_OBJECT_TYPE, &operations, port, &object);
    if (status != RUNTIME_STATUS_OK) {
        io_completion_port_release(port);
        return status;
    }
    status = handle_table_allocate(handles, object, out_handle);
    server_object_release(object);
    return status;
}

static RuntimeStatus create_completion_handle(HandleTable *handles, ServerHandle *out_handle)
{
    IoCompletionPort *port;
    RuntimeStatus status = io_completion_port_create(&port);
    return status == RUNTIME_STATUS_OK ? publish_completion_handle(handles, port, out_handle) : status;
}

static RuntimeStatus named_completion_handle(HandleTable *handles, RuntimeContext *runtime, const char *name,
    bool ignore_case, bool create, bool open_existing, ServerHandle *out_handle, bool *created)
{
    NamedCompletionPort *entry = named_ports;
    while (entry && (entry->runtime != runtime ||
           (ignore_case ? strcasecmp(entry->name, name) : strcmp(entry->name, name))))
        entry = entry->next;
    if (entry) {
        if (create && !open_existing)
            return RUNTIME_STATUS_ALREADY_EXISTS;
        RuntimeStatus status = io_completion_port_retain(entry->port);
        if (status == RUNTIME_STATUS_OK)
            status = publish_completion_handle(handles, entry->port, out_handle);
        if (status == RUNTIME_STATUS_OK)
            ++entry->handles;
        return status;
    }
    if (!create)
        return RUNTIME_STATUS_NOT_FOUND;
    size_t length = strlen(name) + 1;
    entry = malloc(sizeof(*entry) + length);
    if (!entry)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    RuntimeStatus status = io_completion_port_create(&entry->port);
    if (status == RUNTIME_STATUS_OK)
        status = publish_completion_handle(handles, entry->port, out_handle);
    if (status != RUNTIME_STATUS_OK) {
        free(entry);
        return status;
    }
    *created = true;
    entry->runtime = runtime;
    entry->handles = 1;
    memcpy(entry->name, name, length);
    entry->next = named_ports;
    named_ports = entry;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus async_io_named_completion(RuntimeContext *runtime, GuestProcess *process, const char *name,
    bool ignore_case, bool create, bool open_existing, ServerHandle *out_handle, bool *created)
{
    if (!name || !*name || !out_handle || !created)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *created = false;
    if (pthread_mutex_lock(&runtime_lock))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    AsyncRuntime *state = *find_runtime(runtime);
    AsyncProcessBinding *binding = state ? *find_process(state, process) : NULL;
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (binding) {
        if (pthread_mutex_lock(&names_lock)) {
            status = RUNTIME_STATUS_INTERNAL_ERROR;
        } else {
            status = named_completion_handle(binding->ports, runtime, name, ignore_case, create, open_existing,
                                            out_handle, created);
            pthread_mutex_unlock(&names_lock);
        }
    }
    pthread_mutex_unlock(&runtime_lock);
    return status;
}

RuntimeStatus async_io_close_port(RuntimeContext *context, GuestProcess *process, ServerHandle handle)
{
    if (!context || !process || !handle) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&runtime_lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }

    AsyncRuntime *runtime = *find_runtime(context);
    AsyncProcessBinding *binding = runtime ? *find_process(runtime, process) : NULL;
    RuntimeStatus status = binding ? handle_table_close(binding->ports, handle) : RUNTIME_STATUS_NOT_FOUND;
    pthread_mutex_unlock(&runtime_lock);
    return status;
}

RuntimeStatus async_lookup_completion_port(RuntimeContext *context, GuestProcess *process, ServerHandle handle,
                                           IoCompletionPort **out_port)
{
    if (!context || !process || !handle || !out_port) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&runtime_lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    AsyncRuntime *runtime = *find_runtime(context);
    AsyncProcessBinding *binding = runtime ? *find_process(runtime, process) : NULL;
    ServerObject *object;
    RuntimeStatus status = binding ? handle_table_lookup(binding->ports, handle, ASYNC_COMPLETION_OBJECT_TYPE, &object)
                                   : RUNTIME_STATUS_NOT_FOUND;
    pthread_mutex_unlock(&runtime_lock);
    if (status == RUNTIME_STATUS_OK) {
        IoCompletionPort *port = server_object_data(object);
        status = io_completion_port_retain(port);
        if (status == RUNTIME_STATUS_OK) {
            *out_port = port;
        }
        server_object_release(object);
    }
    return status;
}

RuntimeStatus async_io_same_completion(RuntimeContext *runtime, GuestProcess *process, ServerHandle first,
                                        ServerHandle second, bool *same)
{
    if (!same)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    IoCompletionPort *left, *right;
    RuntimeStatus status = async_lookup_completion_port(runtime, process, first, &left);
    if (status == RUNTIME_STATUS_OK) {
        status = async_lookup_completion_port(runtime, process, second, &right);
        if (status == RUNTIME_STATUS_OK) {
            *same = left == right;
            io_completion_port_release(right);
        }
        io_completion_port_release(left);
    }
    return status;
}

typedef union AsyncBusInput {
    AsyncRegistration registration;
    AsyncCancelRequest cancel;
    AsyncOperationId operation_id;
    AsyncSetResultRequest set_result;
    ServerHandle port_handle;
    IoCompletionPostRequest post;
    IoCompletionRemoveRequest remove;
    IoCompletionAssociateRequest associate;
    IoCompletionFilePostRequest file_post;
    IoCompletionModeRequest set_mode;
} AsyncBusInput;

typedef union AsyncBusOutput {
    AsyncSubmission submission;
    AsyncResult result;
    size_t count;
    ServerHandle port_handle;
    IoCompletionRemoveReply removal;
} AsyncBusOutput;

typedef struct AsyncBusCommand {
    uint32_t opcode;
    size_t input_size;
    size_t output_size;
} AsyncBusCommand;

static const AsyncBusCommand commands[] = {
    {ASYNC_OPCODE_REGISTER, sizeof(AsyncRegistration), sizeof(AsyncSubmission)},
    {ASYNC_OPCODE_CANCEL, sizeof(AsyncCancelRequest), sizeof(size_t)},
    {ASYNC_OPCODE_GET_ASYNC_RESULT, sizeof(AsyncOperationId), sizeof(AsyncResult)},
    {ASYNC_OPCODE_SET_ASYNC_DIRECT_RESULT, sizeof(AsyncSetResultRequest), 0},
    {ASYNC_OPCODE_CREATE_COMPLETION, 0, sizeof(ServerHandle)},
    {ASYNC_OPCODE_ADD_COMPLETION, sizeof(IoCompletionPostRequest), 0},
    {ASYNC_OPCODE_REMOVE_COMPLETION, sizeof(IoCompletionRemoveRequest), sizeof(IoCompletionRemoveReply)},
    {ASYNC_OPCODE_QUERY_COMPLETION, sizeof(ServerHandle), sizeof(size_t)},
    {ASYNC_OPCODE_SET_COMPLETION_INFO, sizeof(IoCompletionAssociateRequest), 0},
    {ASYNC_OPCODE_ADD_FD_COMPLETION, sizeof(IoCompletionFilePostRequest), 0},
    {ASYNC_OPCODE_SET_FD_COMPLETION_MODE, sizeof(IoCompletionModeRequest), 0}
};

static const AsyncBusCommand *find_command(uint32_t opcode)
{
    for (size_t index = 0; index < sizeof(commands) / sizeof(*commands); ++index) {
        if (commands[index].opcode == opcode) {
            return &commands[index];
        }
    }
    return NULL;
}

static RuntimeStatus dispatch_queue_command(AsyncRuntime *runtime, const AsyncProcessBinding *binding,
                                            uint32_t opcode, const AsyncBusInput *input, AsyncBusOutput *output)
{
    AsyncQueue *queue = runtime->queue;
    uint32_t process_id = binding->process_id;
    switch (opcode) {
    case ASYNC_OPCODE_REGISTER:
        return async_queue_register(queue, process_id, &input->registration, &binding->delivery,
                                     binding->delivery_context, &output->submission);
    case ASYNC_OPCODE_CANCEL:
        return async_queue_cancel(queue, process_id, input->cancel.handle, input->cancel.iosb,
                                   input->cancel.thread_id, &output->count);
    case ASYNC_OPCODE_GET_ASYNC_RESULT:
        return async_queue_get_result(queue, process_id, input->operation_id, &output->result);
    case ASYNC_OPCODE_SET_ASYNC_DIRECT_RESULT:
        return async_queue_set_result(queue, process_id, input->set_result.id, input->set_result.result,
                                       input->set_result.mark_pending);
    case ASYNC_OPCODE_ADD_FD_COMPLETION:
        return async_queue_post_completion(queue, process_id, input->file_post.handle, input->file_post.value,
                                            input->file_post.result, input->file_post.was_pending);
    case ASYNC_OPCODE_SET_FD_COMPLETION_MODE:
        return async_queue_set_completion_mode(queue, process_id, input->set_mode.handle, input->set_mode.flags);
    default:
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
}

static RuntimeStatus dispatch_port_command(AsyncRuntime *runtime, AsyncProcessBinding *binding, uint32_t opcode,
                                           const AsyncBusInput *input, AsyncBusOutput *output, bool *lock_held)
{
    ServerHandle handle;
    switch (opcode) {
    case ASYNC_OPCODE_ADD_COMPLETION:
        handle = input->post.port;
        break;
    case ASYNC_OPCODE_REMOVE_COMPLETION:
        handle = input->remove.port;
        break;
    case ASYNC_OPCODE_QUERY_COMPLETION:
        handle = input->port_handle;
        break;
    case ASYNC_OPCODE_SET_COMPLETION_INFO:
        handle = input->associate.port;
        break;
    default:
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }

    ServerObject *object;
    RuntimeStatus status = handle_table_lookup(binding->ports, handle, ASYNC_COMPLETION_OBJECT_TYPE, &object);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }

    IoCompletionPort *port = server_object_data(object);
    if (opcode == ASYNC_OPCODE_REMOVE_COMPLETION) {
        *lock_held = false;
        pthread_mutex_unlock(&runtime_lock);
        status = io_completion_port_dequeue(port, input->remove.timeout_nanoseconds,
                                             &output->removal.packet, &output->removal.wait);
    } else if (opcode == ASYNC_OPCODE_ADD_COMPLETION) {
        status = io_completion_port_post(port, &input->post.packet);
    } else if (opcode == ASYNC_OPCODE_QUERY_COMPLETION) {
        status = io_completion_port_depth(port, &output->count);
    } else {
        status = async_queue_associate_port(runtime->queue, binding->process_id, input->associate.handle,
                                             port, input->associate.key);
    }
    server_object_release(object);
    return status;
}

static RuntimeStatus dispatch_command(AsyncRuntime *runtime, GuestProcess *process, uint32_t opcode,
                                       const AsyncBusInput *input, AsyncBusOutput *output, bool *lock_held)
{
    AsyncProcessBinding *binding = runtime ? *find_process(runtime, process) : NULL;
    if (!binding) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    switch (opcode) {
    case ASYNC_OPCODE_CREATE_COMPLETION:
        return create_completion_handle(binding->ports, &output->port_handle);
    case ASYNC_OPCODE_ADD_COMPLETION:
    case ASYNC_OPCODE_REMOVE_COMPLETION:
    case ASYNC_OPCODE_QUERY_COMPLETION:
    case ASYNC_OPCODE_SET_COMPLETION_INFO:
        return dispatch_port_command(runtime, binding, opcode, input, output, lock_held);
    default:
        return dispatch_queue_command(runtime, binding, opcode, input, output);
    }
}

static RuntimeStatus handle_async_request(RuntimeContext *context, GuestProcess *process,
                                         const ServerRequest *request, ServerReply *reply)
{
    const AsyncBusCommand *command = find_command(request->opcode);
    if (!command || !process || request->size != command->input_size || reply->capacity < command->output_size) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    AsyncBusInput input = {0};
    if (command->input_size) {
        memcpy(&input, request->data, command->input_size);
    }
    if (pthread_mutex_lock(&runtime_lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }

    AsyncBusOutput output = {0};
    bool lock_held = true;
    RuntimeStatus status = dispatch_command(*find_runtime(context), process, request->opcode,
                                             &input, &output, &lock_held);
    if (lock_held) {
        pthread_mutex_unlock(&runtime_lock);
    }
    if (status == RUNTIME_STATUS_OK && command->output_size) {
        memcpy(reply->data, &output, command->output_size);
        reply->size = command->output_size;
    }
    return status;
}

static int register_async_handlers(ServerBus *bus, HotPath *hot_path)
{
    (void)hot_path;
    for (size_t index = 0; index < sizeof(commands) / sizeof(*commands); ++index) {
        RuntimeStatus status = server_bus_register_handler(bus, commands[index].opcode, handle_async_request);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
    }
    return RUNTIME_STATUS_OK;
}

static const char *const async_dependencies[] = {"synchronization", "processes", NULL};

const RuntimeModule async_io_module = {
    .name = "async_io",
    .dependencies = async_dependencies,
    .initialize = initialize_async_io,
    .register_handlers = register_async_handlers,
    .on_process_exited = async_process_exited,
    .shutdown = shutdown_async_io
};

CARAFE_REGISTER_MODULE(async_io_module);
