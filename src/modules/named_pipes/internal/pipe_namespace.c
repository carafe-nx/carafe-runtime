#define _POSIX_C_SOURCE 200809L

#include "named_pipes_internal.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
    PIPE_MAX_NAME_LENGTH = 256,
    PIPE_ACCESS_MASK = NAMED_PIPE_READ_ACCESS | NAMED_PIPE_WRITE_ACCESS,
    NANOSECONDS_PER_SECOND = 1000000000
};

static const ServerHandle first_pipe_handle = UINT64_C(0x4e50000000000000);
static const ServerHandle last_pipe_handle = UINT64_C(0x4e50ffffffffffff);

static uint16_t fold_character(uint16_t character)
{
    return character >= 'A' && character <= 'Z' ? (uint16_t)(character + ('a' - 'A')) : character;
}

static bool consume_prefix(NamedPipeName *name, const char *prefix)
{
    size_t length = strlen(prefix);
    if (name->length < length) {
        return false;
    }
    for (size_t index = 0; index < length; ++index) {
        if (fold_character(name->characters[index]) != (unsigned char)prefix[index]) {
            return false;
        }
    }
    name->characters += length;
    name->length -= length;
    return true;
}

static bool normalize_name(NamedPipeName *name)
{
    if (!name->characters || !name->length) {
        return false;
    }
    if (name->characters[0] == '\\' && !consume_prefix(name, "\\device\\namedpipe\\") &&
        !consume_prefix(name, "\\??\\pipe\\") && !consume_prefix(name, "\\\\.\\pipe\\")) {
        return false;
    }
    if (!name->length || name->length > PIPE_MAX_NAME_LENGTH) {
        return false;
    }
    for (size_t index = 0; index < name->length; ++index) {
        if (!name->characters[index]) {
            return false;
        }
    }
    return true;
}

static bool name_matches(const PipeDirectory *directory, NamedPipeName name)
{
    if (name.length != directory->name_length) {
        return false;
    }
    for (size_t index = 0; index < name.length; ++index) {
        if (directory->name[index] != fold_character(name.characters[index])) {
            return false;
        }
    }
    return true;
}

static PipeDirectory *find_directory(PipeRuntime *runtime, NamedPipeName name)
{
    for (PipeDirectory *directory = runtime->directories; directory; directory = directory->next) {
        if (name_matches(directory, name)) {
            return directory;
        }
    }
    return NULL;
}

static PipeInstance *find_available_instance(const PipeDirectory *directory)
{
    for (PipeInstance *instance = directory->instances; instance; instance = instance->next) {
        if (instance->state == NAMED_PIPE_LISTENING) {
            return instance;
        }
    }
    return NULL;
}

PipeProcess *pipe_find_process(PipeRuntime *runtime, GuestProcess *process)
{
    for (PipeProcess *binding = runtime->processes; binding; binding = binding->next) {
        if (binding->guest == process) {
            return binding;
        }
    }
    return NULL;
}

static PipeEndpoint **find_endpoint_link(PipeProcess *process, ServerHandle handle)
{
    if (!process) {
        return NULL;
    }
    PipeEndpoint **link = &process->endpoints;
    while (*link && (*link)->handle != handle) {
        link = &(*link)->next;
    }
    return link;
}

PipeEndpoint *pipe_find_endpoint(PipeRuntime *runtime, GuestProcess *process, ServerHandle handle)
{
    PipeEndpoint **link = find_endpoint_link(pipe_find_process(runtime, process), handle);
    return link ? *link : NULL;
}

PipeEndpoint *pipe_peer(const PipeEndpoint *endpoint)
{
    return endpoint->server ? endpoint->instance->client : endpoint->instance->server;
}

static PipeEndpoint **endpoint_side(PipeEndpoint *endpoint)
{
    return endpoint->server ? &endpoint->instance->server : &endpoint->instance->client;
}

static void schedule_side_ready(PipeEndpoint *endpoint, uint32_t directions)
{
    for (; endpoint; endpoint = endpoint->side_next)
        pipe_schedule_ready(endpoint, directions);
}

PipeRing *pipe_input(const PipeEndpoint *endpoint)
{
    return endpoint->server ? &endpoint->instance->inbound : &endpoint->instance->outbound;
}

PipeRing *pipe_output(const PipeEndpoint *endpoint)
{
    return endpoint->server ? &endpoint->instance->outbound : &endpoint->instance->inbound;
}

AsyncNtStatus pipe_connection_status(const PipeEndpoint *endpoint)
{
    if (endpoint->detached || endpoint->instance->state == NAMED_PIPE_DISCONNECTED) {
        return NAMED_PIPE_STATUS_PIPE_DISCONNECTED;
    }
    if (endpoint->instance->state == NAMED_PIPE_LISTENING) {
        return NAMED_PIPE_STATUS_PIPE_LISTENING;
    }
    return ASYNC_STATUS_SUCCESS;
}

void pipe_instance_release(PipeInstance *instance)
{
    if (atomic_fetch_sub_explicit(&instance->references, 1, memory_order_acq_rel) == 1) {
        pipe_ring_destroy(&instance->inbound);
        pipe_ring_destroy(&instance->outbound);
        free(instance);
    }
}

static PipeDirectory *create_directory(const NamedPipeCreateRequest *request, NamedPipeName name)
{
    PipeDirectory *directory = calloc(1, sizeof(*directory) + name.length * sizeof(*name.characters));
    if (directory) {
        directory->maximum_instances = request->maximum_instances;
        directory->server_access = request->server_access;
        directory->message_type = request->message_type;
        directory->name_length = name.length;
        for (size_t index = 0; index < name.length; ++index) {
            directory->name[index] = fold_character(name.characters[index]);
        }
    }
    return directory;
}

static uint32_t pipe_capacity(const NamedPipeCreateRequest *request, uint32_t access)
{
    if (!(request->server_access & access)) {
        return 0;
    }
    uint32_t capacity = access == NAMED_PIPE_READ_ACCESS ? request->inbound_capacity : request->outbound_capacity;
    return capacity ? capacity : NAMED_PIPE_DEFAULT_CAPACITY;
}

static PipeInstance *create_instance(PipeDirectory *directory, const NamedPipeCreateRequest *request)
{
    PipeInstance *instance = calloc(1, sizeof(*instance));
    if (!instance) {
        return NULL;
    }
    atomic_init(&instance->references, 1);
    instance->directory = directory;
    instance->message_type = request->message_type;
    instance->state = NAMED_PIPE_LISTENING;
    if (!pipe_ring_initialize(&instance->inbound, pipe_capacity(request, NAMED_PIPE_READ_ACCESS),
                              request->message_type) ||
        !pipe_ring_initialize(&instance->outbound, pipe_capacity(request, NAMED_PIPE_WRITE_ACCESS),
                              request->message_type)) {
        pipe_instance_release(instance);
        return NULL;
    }
    return instance;
}

static AsyncNtStatus endpoint_status(RuntimeStatus status)
{
    switch (status) {
    case RUNTIME_STATUS_OK:
        return ASYNC_STATUS_SUCCESS;
    case RUNTIME_STATUS_OUT_OF_MEMORY:
        return NAMED_PIPE_STATUS_NO_MEMORY;
    case RUNTIME_STATUS_LIMIT_REACHED:
        return NAMED_PIPE_STATUS_INSTANCE_NOT_AVAILABLE;
    default:
        return NAMED_PIPE_STATUS_INVALID_PIPE_STATE;
    }
}

static RuntimeStatus create_endpoint(PipeRuntime *runtime, PipeProcess *process, PipeInstance *instance,
                                     uint32_t access, bool overlapped, bool server, PipeEndpoint **out_endpoint)
{
    if (!runtime->last_handle) {
        runtime->last_handle = first_pipe_handle;
    }
    if (runtime->last_handle == last_pipe_handle) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    PipeEndpoint *endpoint = calloc(1, sizeof(*endpoint));
    if (!endpoint) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    atomic_init(&endpoint->references, 1);
    atomic_fetch_add_explicit(&instance->references, 1, memory_order_relaxed);
    pipe_runtime_retain(runtime);
    endpoint->runtime = runtime;
    endpoint->instance = instance;
    endpoint->process_id = process->id;
    endpoint->handle = ++runtime->last_handle;
    endpoint->access = access;
    endpoint->overlapped = overlapped;
    endpoint->server = server;
    endpoint->closed = true;
    RuntimeStatus status = pipe_register_async_endpoint(endpoint);
    if (status != RUNTIME_STATUS_OK) {
        pipe_endpoint_release(endpoint);
        return status;
    }
    *out_endpoint = endpoint;
    return RUNTIME_STATUS_OK;
}

static void publish_endpoint(PipeProcess *process, PipeEndpoint *endpoint)
{
    endpoint->next = process->endpoints;
    process->endpoints = endpoint;
    endpoint->closed = false;
}

static bool valid_create_request(const NamedPipeCreateRequest *request)
{
    return request && request->server_access && !(request->server_access & ~PIPE_ACCESS_MASK) &&
           request->maximum_instances && request->maximum_instances <= NAMED_PIPE_MAX_INSTANCES &&
           request->inbound_capacity <= NAMED_PIPE_MAX_CAPACITY &&
           request->outbound_capacity <= NAMED_PIPE_MAX_CAPACITY &&
           (!request->message_read || request->message_type);
}

static AsyncNtStatus check_instance_limit(const PipeDirectory *directory, const NamedPipeCreateRequest *request)
{
    if (!directory) {
        return ASYNC_STATUS_SUCCESS;
    }
    if (directory->maximum_instances != request->maximum_instances ||
        directory->server_access != request->server_access || directory->message_type != request->message_type) {
        return NAMED_PIPE_STATUS_ACCESS_DENIED;
    }
    return directory->instance_count == directory->maximum_instances
        ? NAMED_PIPE_STATUS_INSTANCE_NOT_AVAILABLE : ASYNC_STATUS_SUCCESS;
}

static NamedPipeOpenReply add_instance(PipeRuntime *runtime, PipeProcess *process, PipeDirectory *directory,
                                       NamedPipeName name, const NamedPipeCreateRequest *request)
{
    bool new_directory = !directory;
    if (new_directory) {
        directory = create_directory(request, name);
        if (!directory) {
            return (NamedPipeOpenReply){.status = NAMED_PIPE_STATUS_NO_MEMORY};
        }
    }
    PipeInstance *instance = create_instance(directory, request);
    PipeEndpoint *endpoint = NULL;
    RuntimeStatus status = instance ? create_endpoint(runtime, process, instance, request->server_access,
                                                       request->overlapped, true, &endpoint)
                                    : RUNTIME_STATUS_OUT_OF_MEMORY;
    if (status == RUNTIME_STATUS_OK) {
        pthread_mutex_lock(&runtime->state_lock);
        if (new_directory) {
            directory->next = runtime->directories;
            runtime->directories = directory;
        }
        instance->next = directory->instances;
        directory->instances = instance;
        ++directory->instance_count;
        instance->server = endpoint;
        endpoint->message_read = request->message_read;
        publish_endpoint(process, endpoint);
        pthread_cond_broadcast(&runtime->available);
        pthread_mutex_unlock(&runtime->state_lock);
    } else if (new_directory) {
        free(directory);
    }
    if (instance) {
        pipe_instance_release(instance);
    }
    return (NamedPipeOpenReply){endpoint_status(status), endpoint ? endpoint->handle : SERVER_HANDLE_INVALID};
}

NamedPipeOpenReply named_pipes_create(RuntimeContext *context, GuestProcess *process,
                                      const NamedPipeCreateRequest *request)
{
    if (!valid_create_request(request)) {
        return (NamedPipeOpenReply){.status = NAMED_PIPE_STATUS_INVALID_PARAMETER};
    }
    NamedPipeName name = request->name;
    if (!normalize_name(&name)) {
        return (NamedPipeOpenReply){.status = NAMED_PIPE_STATUS_INVALID_PARAMETER};
    }
    PipeRuntime *runtime = pipe_runtime_find(context);
    if (!runtime || pthread_mutex_lock(&runtime->control_lock)) {
        return (NamedPipeOpenReply){.status = NAMED_PIPE_STATUS_INVALID_PIPE_STATE};
    }
    pthread_mutex_lock(&runtime->state_lock);
    PipeProcess *binding = pipe_find_process(runtime, process);
    PipeDirectory *directory = find_directory(runtime, name);
    AsyncNtStatus status = binding ? check_instance_limit(directory, request) : NAMED_PIPE_STATUS_INVALID_HANDLE;
    pthread_mutex_unlock(&runtime->state_lock);
    NamedPipeOpenReply reply = status == ASYNC_STATUS_SUCCESS
        ? add_instance(runtime, binding, directory, name, request) : (NamedPipeOpenReply){.status = status};
    pthread_mutex_unlock(&runtime->control_lock);
    return reply;
}

static uint32_t client_access(uint32_t server_access)
{
    return ((server_access & NAMED_PIPE_READ_ACCESS) ? NAMED_PIPE_WRITE_ACCESS : 0) |
           ((server_access & NAMED_PIPE_WRITE_ACCESS) ? NAMED_PIPE_READ_ACCESS : 0);
}

static AsyncNtStatus select_instance(PipeDirectory *directory, uint32_t access, PipeInstance **out_instance)
{
    if (!directory) {
        return NAMED_PIPE_STATUS_NAME_NOT_FOUND;
    }
    if (access & ~client_access(directory->server_access)) {
        return NAMED_PIPE_STATUS_ACCESS_DENIED;
    }
    *out_instance = find_available_instance(directory);
    return *out_instance ? ASYNC_STATUS_SUCCESS : NAMED_PIPE_STATUS_PIPE_NOT_AVAILABLE;
}

static NamedPipeOpenReply connect_instance(PipeRuntime *runtime, PipeProcess *process, PipeInstance *instance,
                                           const NamedPipeOpenRequest *request)
{
    PipeEndpoint *endpoint;
    RuntimeStatus status = create_endpoint(runtime, process, instance, request->access,
                                           request->overlapped, false, &endpoint);
    if (status != RUNTIME_STATUS_OK) {
        return (NamedPipeOpenReply){.status = endpoint_status(status)};
    }
    pthread_mutex_lock(&runtime->state_lock);
    instance->client = endpoint;
    instance->state = NAMED_PIPE_CONNECTED;
    publish_endpoint(process, endpoint);
    PipeEndpoint *server = instance->server;
    pthread_mutex_unlock(&runtime->state_lock);
    for (; server; server = server->side_next)
        if (server->readiness_id)
            async_poller_notify(runtime->poller, server->readiness_id, ASYNC_LISTEN);
    return (NamedPipeOpenReply){ASYNC_STATUS_SUCCESS, endpoint->handle};
}

NamedPipeOpenReply named_pipes_open(RuntimeContext *context, GuestProcess *process,
                                    const NamedPipeOpenRequest *request)
{
    if (!request || !request->access || (request->access & ~PIPE_ACCESS_MASK)) {
        return (NamedPipeOpenReply){.status = NAMED_PIPE_STATUS_INVALID_PARAMETER};
    }
    NamedPipeName name = request->name;
    if (!normalize_name(&name)) {
        return (NamedPipeOpenReply){.status = NAMED_PIPE_STATUS_INVALID_PARAMETER};
    }
    PipeRuntime *runtime = pipe_runtime_find(context);
    if (!runtime || pthread_mutex_lock(&runtime->control_lock)) {
        return (NamedPipeOpenReply){.status = NAMED_PIPE_STATUS_INVALID_PIPE_STATE};
    }
    pthread_mutex_lock(&runtime->state_lock);
    PipeProcess *binding = pipe_find_process(runtime, process);
    PipeInstance *instance = NULL;
    AsyncNtStatus status = binding
        ? select_instance(find_directory(runtime, name), request->access, &instance)
        : NAMED_PIPE_STATUS_INVALID_HANDLE;
    pthread_mutex_unlock(&runtime->state_lock);
    NamedPipeOpenReply reply = status == ASYNC_STATUS_SUCCESS
        ? connect_instance(runtime, binding, instance, request) : (NamedPipeOpenReply){.status = status};
    pthread_mutex_unlock(&runtime->control_lock);
    return reply;
}

static void remove_instance(PipeRuntime *runtime, PipeInstance *instance)
{
    PipeDirectory *directory = instance->directory;
    PipeInstance **link = &directory->instances;
    while (*link != instance) {
        link = &(*link)->next;
    }
    *link = instance->next;
    instance->directory = NULL;
    if (!--directory->instance_count) {
        PipeDirectory **directory_link = &runtime->directories;
        while (*directory_link != directory) {
            directory_link = &(*directory_link)->next;
        }
        *directory_link = directory->next;
        free(directory);
    }
    pthread_cond_broadcast(&runtime->available);
}

static void unlink_endpoint(PipeRuntime *runtime, PipeEndpoint **link)
{
    PipeEndpoint *endpoint = *link;
    *link = endpoint->next;
    endpoint->closed = true;
    if (endpoint->detached)
        return;
    PipeInstance *instance = endpoint->instance;
    PipeEndpoint **side = endpoint_side(endpoint);
    PipeEndpoint **member = side;
    while (*member != endpoint)
        member = &(*member)->side_next;
    *member = endpoint->side_next;
    endpoint->side_next = NULL;
    if (*side)
        return;
    if (endpoint->server)
        remove_instance(runtime, instance);
    if (instance->state == NAMED_PIPE_CONNECTED) {
        instance->state = NAMED_PIPE_CLOSING;
        schedule_side_ready(pipe_peer(endpoint), ASYNC_READ | ASYNC_WRITE);
    }
}

static RuntimeStatus release_closed_endpoint(PipeEndpoint *endpoint, bool process_exit)
{
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (endpoint->readiness_id) {
        PipeRuntime *runtime = endpoint->runtime;
        if (process_exit) {
            size_t count;
            status = async_queue_cancel(runtime->queue, endpoint->process_id, endpoint->handle, 0, 0, &count);
            if (status == RUNTIME_STATUS_NOT_FOUND) {
                status = RUNTIME_STATUS_OK;
            }
        }
        RuntimeStatus unregister = async_poller_unregister(runtime->poller, endpoint->readiness_id);
        if (status == RUNTIME_STATUS_OK) {
            status = unregister;
        }
    }
    pipe_endpoint_release(endpoint);
    return status;
}

RuntimeStatus named_pipes_close(RuntimeContext *context, GuestProcess *process, ServerHandle handle)
{
    PipeRuntime *runtime = pipe_runtime_find(context);
    if (!runtime || pthread_mutex_lock(&runtime->control_lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    pthread_mutex_lock(&runtime->state_lock);
    PipeEndpoint **link = find_endpoint_link(pipe_find_process(runtime, process), handle);
    PipeEndpoint *endpoint = link ? *link : NULL;
    if (endpoint) {
        unlink_endpoint(runtime, link);
    }
    pthread_mutex_unlock(&runtime->state_lock);
    RuntimeStatus status = endpoint ? release_closed_endpoint(endpoint, false) : RUNTIME_STATUS_NOT_FOUND;
    pthread_mutex_unlock(&runtime->control_lock);
    return status;
}

RuntimeStatus named_pipes_inherit(RuntimeContext *context, GuestProcess *source, ServerHandle source_handle,
                                  GuestProcess *destination, ServerHandle *out_handle)
{
    if (!source || !destination || source == destination || !out_handle)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_handle = SERVER_HANDLE_INVALID;
    PipeRuntime *runtime = pipe_runtime_find(context);
    if (!runtime || pthread_mutex_lock(&runtime->control_lock))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    pthread_mutex_lock(&runtime->state_lock);
    PipeEndpoint *original = pipe_find_endpoint(runtime, source, source_handle);
    PipeProcess *recipient = pipe_find_process(runtime, destination);
    pthread_mutex_unlock(&runtime->state_lock);

    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    PipeEndpoint *copy;
    if (original && recipient)
        status = create_endpoint(runtime, recipient, original->instance, original->access,
                                 original->overlapped, original->server, &copy);
    if (status == RUNTIME_STATUS_OK) {
        pthread_mutex_lock(&runtime->state_lock);
        copy->message_read = original->message_read;
        copy->detached = original->detached;
        if (!copy->detached) {
            PipeEndpoint **side = endpoint_side(copy);
            copy->side_next = *side;
            *side = copy;
        }
        publish_endpoint(recipient, copy);
        *out_handle = copy->handle;
        pthread_mutex_unlock(&runtime->state_lock);
    }
    pthread_mutex_unlock(&runtime->control_lock);
    return status;
}

void pipe_close_process(PipeRuntime *runtime, PipeProcess *process)
{
    while (process->endpoints) {
        pthread_mutex_lock(&runtime->state_lock);
        PipeEndpoint *endpoint = process->endpoints;
        unlink_endpoint(runtime, &process->endpoints);
        pthread_mutex_unlock(&runtime->state_lock);
        release_closed_endpoint(endpoint, true);
    }
}

static AsyncNtStatus disconnect_instance(PipeEndpoint *endpoint)
{
    if (!endpoint) {
        return NAMED_PIPE_STATUS_INVALID_HANDLE;
    }
    if (!endpoint->server) {
        return NAMED_PIPE_STATUS_INVALID_PARAMETER;
    }
    PipeInstance *instance = endpoint->instance;
    if (instance->state == NAMED_PIPE_DISCONNECTED || instance->state == NAMED_PIPE_LISTENING) {
        return NAMED_PIPE_STATUS_PIPE_DISCONNECTED;
    }
    while (instance->client) {
        PipeEndpoint *client = instance->client;
        instance->client = client->side_next;
        client->side_next = NULL;
        client->detached = true;
        pipe_schedule_ready(client, ASYNC_READ | ASYNC_WRITE);
    }
    instance->state = NAMED_PIPE_DISCONNECTED;
    pipe_ring_reset(&instance->inbound);
    pipe_ring_reset(&instance->outbound);
    schedule_side_ready(instance->server, ASYNC_READ | ASYNC_WRITE);
    return ASYNC_STATUS_SUCCESS;
}

AsyncNtStatus pipe_disconnect(PipeRuntime *runtime, GuestProcess *process, ServerHandle handle)
{
    if (pthread_mutex_lock(&runtime->control_lock)) {
        return NAMED_PIPE_STATUS_INVALID_PIPE_STATE;
    }
    pthread_mutex_lock(&runtime->state_lock);
    AsyncNtStatus status = disconnect_instance(pipe_find_endpoint(runtime, process, handle));
    pthread_mutex_unlock(&runtime->state_lock);
    pthread_mutex_unlock(&runtime->control_lock);
    return status;
}

AsyncNtStatus named_pipes_set_info(RuntimeContext *context, GuestProcess *process,
                                  const NamedPipeSetInfoRequest *request)
{
    if (!request) {
        return NAMED_PIPE_STATUS_INVALID_PARAMETER;
    }
    PipeRuntime *runtime = pipe_runtime_find(context);
    if (!runtime || pthread_mutex_lock(&runtime->state_lock)) {
        return NAMED_PIPE_STATUS_INVALID_PIPE_STATE;
    }
    PipeEndpoint *endpoint = pipe_find_endpoint(runtime, process, request->handle);
    AsyncNtStatus status = NAMED_PIPE_STATUS_INVALID_HANDLE;
    if (endpoint) {
        status = NAMED_PIPE_STATUS_INVALID_PARAMETER;
        if (!request->message_read || endpoint->instance->message_type) {
            PipeEndpoint *side = endpoint->detached ? endpoint : *endpoint_side(endpoint);
            for (; side; side = side->side_next)
                side->message_read = request->message_read;
            status = ASYNC_STATUS_SUCCESS;
        }
    }
    pthread_mutex_unlock(&runtime->state_lock);
    return status;
}

static AsyncResult read_from_endpoint(PipeEndpoint *endpoint, void *buffer, size_t size)
{
    if (!size) {
        return (AsyncResult){.status = ASYNC_STATUS_SUCCESS};
    }
    PipeRing *ring = pipe_input(endpoint);
    if (!ring->used) {
        return (AsyncResult){.status = pipe_peer(endpoint) ? ASYNC_STATUS_PENDING : NAMED_PIPE_STATUS_PIPE_BROKEN};
    }
    AsyncNtStatus status = ASYNC_STATUS_SUCCESS;
    if (endpoint->message_read) {
        uint32_t first = pipe_ring_message_length(ring, size < ring->used ? (uint32_t)size : ring->used);
        if (first) {
            size = first;
        } else {
            status = NAMED_PIPE_STATUS_BUFFER_OVERFLOW;
        }
    }
    uint32_t count = pipe_ring_read(ring, buffer, size);
    schedule_side_ready(pipe_peer(endpoint), ASYNC_WRITE);
    return (AsyncResult){status, count};
}

static AsyncResult write_to_endpoint(PipeEndpoint *endpoint, const void *buffer, size_t size)
{
    PipeEndpoint *peer = pipe_peer(endpoint);
    if (!peer) {
        return (AsyncResult){.status = NAMED_PIPE_STATUS_PIPE_BROKEN};
    }
    if (!size) {
        return (AsyncResult){.status = ASYNC_STATUS_SUCCESS};
    }
    PipeRing *ring = pipe_output(endpoint);
    uint32_t space = pipe_ring_space(ring);
    if (endpoint->instance->message_type && size > ring->capacity) {
        return (AsyncResult){.status = NAMED_PIPE_STATUS_INVALID_PARAMETER};
    }
    if (!space || (endpoint->instance->message_type && size > space)) {
        return (AsyncResult){.status = ASYNC_STATUS_PENDING};
    }
    uint32_t count = pipe_ring_write(ring, buffer, size);
    schedule_side_ready(peer, ASYNC_READ);
    return (AsyncResult){ASYNC_STATUS_SUCCESS, count};
}

static AsyncNtStatus check_transfer(const PipeEndpoint *endpoint, uint32_t access)
{
    if (!endpoint) {
        return NAMED_PIPE_STATUS_INVALID_HANDLE;
    }
    if (!(endpoint->access & access)) {
        return NAMED_PIPE_STATUS_ACCESS_DENIED;
    }
    return pipe_connection_status(endpoint);
}

AsyncResult named_pipes_read(RuntimeContext *context, GuestProcess *process, ServerHandle handle,
                              void *buffer, size_t size)
{
    PipeRuntime *runtime = pipe_runtime_find(context);
    if (!buffer && size) {
        return (AsyncResult){.status = NAMED_PIPE_STATUS_INVALID_PARAMETER};
    }
    if (!runtime || pthread_mutex_lock(&runtime->state_lock)) {
        return (AsyncResult){.status = NAMED_PIPE_STATUS_INVALID_PIPE_STATE};
    }
    PipeEndpoint *endpoint = pipe_find_endpoint(runtime, process, handle);
    AsyncNtStatus status = check_transfer(endpoint, NAMED_PIPE_READ_ACCESS);
    AsyncResult result = status == ASYNC_STATUS_SUCCESS ? read_from_endpoint(endpoint, buffer, size)
                                                        : (AsyncResult){.status = status};
    pthread_mutex_unlock(&runtime->state_lock);
    return result;
}

AsyncResult named_pipes_write(RuntimeContext *context, GuestProcess *process, ServerHandle handle,
                               const void *buffer, size_t size)
{
    PipeRuntime *runtime = pipe_runtime_find(context);
    if (!buffer && size) {
        return (AsyncResult){.status = NAMED_PIPE_STATUS_INVALID_PARAMETER};
    }
    if (!runtime || pthread_mutex_lock(&runtime->state_lock)) {
        return (AsyncResult){.status = NAMED_PIPE_STATUS_INVALID_PIPE_STATE};
    }
    PipeEndpoint *endpoint = pipe_find_endpoint(runtime, process, handle);
    AsyncNtStatus status = check_transfer(endpoint, NAMED_PIPE_WRITE_ACCESS);
    AsyncResult result = status == ASYNC_STATUS_SUCCESS ? write_to_endpoint(endpoint, buffer, size)
                                                        : (AsyncResult){.status = status};
    pthread_mutex_unlock(&runtime->state_lock);
    return result;
}

AsyncResult pipe_peek(PipeRuntime *runtime, GuestProcess *process, const NamedPipeIoctlRequest *request,
                     NamedPipePeek *out_peek)
{
    if (!request->buffer && request->capacity) {
        return (AsyncResult){.status = NAMED_PIPE_STATUS_INVALID_PARAMETER};
    }
    if (pthread_mutex_lock(&runtime->state_lock)) {
        return (AsyncResult){.status = NAMED_PIPE_STATUS_INVALID_PIPE_STATE};
    }
    PipeEndpoint *endpoint = pipe_find_endpoint(runtime, process, request->registration.handle);
    AsyncResult result = {.status = check_transfer(endpoint, NAMED_PIPE_READ_ACCESS)};
    if (endpoint) {
        out_peek->state = endpoint->detached ? NAMED_PIPE_DISCONNECTED : endpoint->instance->state;
    }
    if (result.status == ASYNC_STATUS_SUCCESS) {
        PipeRing *ring = pipe_input(endpoint);
        out_peek->bytes_available = ring->used;
        out_peek->message_count = ring->messages;
        out_peek->message_length = pipe_ring_message_length(ring, ring->used);
        size_t limit = endpoint->instance->message_type ? out_peek->message_length : ring->used;
        size_t count = request->capacity < limit ? request->capacity : limit;
        result.information = pipe_ring_peek(ring, request->buffer, count);
        if (out_peek->state == NAMED_PIPE_CLOSING && !ring->used) {
            result.status = NAMED_PIPE_STATUS_PIPE_BROKEN;
        } else if (endpoint->instance->message_type && request->capacity && request->capacity < limit) {
            result.status = NAMED_PIPE_STATUS_BUFFER_OVERFLOW;
        }
    } else if (result.status == NAMED_PIPE_STATUS_PIPE_LISTENING) {
        result.status = NAMED_PIPE_STATUS_INVALID_PIPE_STATE;
    }
    pthread_mutex_unlock(&runtime->state_lock);
    return result;
}

static bool get_deadline(uint64_t timeout, struct timespec *deadline)
{
    if (clock_gettime(CLOCK_REALTIME, deadline)) {
        return false;
    }
    deadline->tv_sec += (time_t)(timeout / NANOSECONDS_PER_SECOND);
    deadline->tv_nsec += (long)(timeout % NANOSECONDS_PER_SECOND);
    if (deadline->tv_nsec >= NANOSECONDS_PER_SECOND) {
        ++deadline->tv_sec;
        deadline->tv_nsec -= NANOSECONDS_PER_SECOND;
    }
    return true;
}

static AsyncNtStatus wait_for_instance(PipeRuntime *runtime, NamedPipeName name, uint64_t timeout_nanoseconds,
                                       const struct timespec *deadline)
{
    int wait_status = 0;
    for (;;) {
        PipeDirectory *directory = find_directory(runtime, name);
        if (!directory || runtime->stopping) {
            return NAMED_PIPE_STATUS_NAME_NOT_FOUND;
        }
        if (find_available_instance(directory)) {
            return ASYNC_STATUS_SUCCESS;
        }
        if (!timeout_nanoseconds || wait_status == ETIMEDOUT) {
            return NAMED_PIPE_STATUS_IO_TIMEOUT;
        }
        if (wait_status) {
            return NAMED_PIPE_STATUS_INVALID_PIPE_STATE;
        }
        wait_status = timeout_nanoseconds == UINT64_MAX
            ? pthread_cond_wait(&runtime->available, &runtime->state_lock)
            : pthread_cond_timedwait(&runtime->available, &runtime->state_lock, deadline);
    }
}

AsyncNtStatus pipe_wait_available(PipeRuntime *runtime, NamedPipeName name, uint64_t timeout_nanoseconds)
{
    if (!normalize_name(&name)) {
        return NAMED_PIPE_STATUS_INVALID_PARAMETER;
    }
    struct timespec deadline = {0};
    if (timeout_nanoseconds && timeout_nanoseconds != UINT64_MAX &&
        !get_deadline(timeout_nanoseconds, &deadline)) {
        return NAMED_PIPE_STATUS_INVALID_PIPE_STATE;
    }
    if (pthread_mutex_lock(&runtime->state_lock)) {
        return NAMED_PIPE_STATUS_INVALID_PIPE_STATE;
    }
    AsyncNtStatus status = wait_for_instance(runtime, name, timeout_nanoseconds, &deadline);
    pthread_mutex_unlock(&runtime->state_lock);
    return status;
}
