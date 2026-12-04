#include <string.h>

#include "runtime.h"
#include "synchronization_internal.h"

static SyncPlatformLock domains_lock = SYNC_PLATFORM_LOCK_INITIALIZER;
static SynchronizationDomain *domains;

static void lock_domains(void)
{
    if (!sync_platform_lock(&domains_lock)) {
        abort();
    }
}

static void unlock_domains(void)
{
    if (!sync_platform_unlock(&domains_lock)) {
        abort();
    }
}

SynchronizationDomain *synchronization_get_domain(const RuntimeContext *context)
{
    lock_domains();
    SynchronizationDomain *domain = domains;
    while (domain && domain->context != context) {
        domain = domain->next;
    }
    unlock_domains();
    return domain;
}

static int initialize_synchronization(RuntimeContext *context)
{
    SynchronizationDomain *domain = calloc(1, sizeof(*domain));
    if (!domain) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    if (!sync_platform_initialize_lock(&domain->lock)) {
        free(domain);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    atomic_init(&domain->references, 1);
    domain->context = context;
    lock_domains();
    domain->next = domains;
    domains = domain;
    unlock_domains();
    return RUNTIME_STATUS_OK;
}

static void shutdown_synchronization(RuntimeContext *context)
{
    lock_domains();
    SynchronizationDomain **entry = &domains;
    while (*entry && (*entry)->context != context) {
        entry = &(*entry)->next;
    }
    SynchronizationDomain *domain = *entry;
    if (domain) {
        *entry = domain->next;
    }
    unlock_domains();
    if (domain) {
        sync_domain_release(domain);
    }
}

static RuntimeStatus direct_select(const SynchronizationSelectRequest *request, SynchronizationWaitResult *result)
{
    return sync_select(request, result, true);
}

static RuntimeStatus direct_event_op(const SynchronizationEventRequest *request, bool *previous)
{
    return sync_event_op(request, previous, true);
}

static RuntimeStatus direct_query_event(ServerObject *object, SynchronizationEventState *state)
{
    return sync_query_event(object, state, true);
}

static RuntimeStatus direct_release_mutex(const SynchronizationMutexRequest *request, uint32_t *previous)
{
    return sync_release_mutex(request, previous, true);
}

static RuntimeStatus direct_query_mutex(const SynchronizationMutexRequest *request, SynchronizationMutexState *state)
{
    return sync_query_mutex(request, state, true);
}

static RuntimeStatus direct_release_semaphore(const SynchronizationSemaphoreRequest *request, uint32_t *previous)
{
    return sync_release_semaphore(request, previous, true);
}

static RuntimeStatus direct_query_semaphore(ServerObject *object, SynchronizationSemaphoreState *state)
{
    return sync_query_semaphore(object, state, true);
}

static const SynchronizationDirectOps direct_operations = {
    .select = direct_select,
    .event_op = direct_event_op,
    .query_event = direct_query_event,
    .release_mutex = direct_release_mutex,
    .query_mutex = direct_query_mutex,
    .release_semaphore = direct_release_semaphore,
    .query_semaphore = direct_query_semaphore,
    .address_wait = synchronization_address_wait,
    .address_wake = synchronization_address_wake
};

const SynchronizationDirectOps *synchronization_get_direct_ops(const RuntimeContext *context)
{
    return synchronization_get_domain(context) ? &direct_operations : NULL;
}

typedef union SynchronizationRequestPayload {
    SynchronizationSelectRequest select;
    SynchronizationCreateRequest create;
    SynchronizationOpenRequest open;
    SynchronizationObjectRequest object;
    SynchronizationEventRequest event;
    SynchronizationMutexRequest mutex;
    SynchronizationSemaphoreRequest semaphore;
    SynchronizationTimerRequest timer;
} SynchronizationRequestPayload;

typedef union SynchronizationReplyPayload {
    SynchronizationWaitResult wait;
    SynchronizationCreateReply create;
    ServerObject *object;
    SynchronizationEventState event;
    SynchronizationMutexState mutex;
    SynchronizationSemaphoreState semaphore;
    SynchronizationTimerState timer;
    bool previous_state;
    uint32_t previous_count;
} SynchronizationReplyPayload;

typedef struct SynchronizationBinding {
    size_t request_size;
    size_t reply_size;
    SynchronizationKind kind;
} SynchronizationBinding;

static const SynchronizationBinding bindings[] = {
    [SYNCHRONIZATION_SELECT] = { sizeof(SynchronizationSelectRequest), sizeof(SynchronizationWaitResult), 0 },
    [SYNCHRONIZATION_CREATE_EVENT] = { sizeof(SynchronizationCreateRequest), sizeof(SynchronizationCreateReply),
                                       SYNCHRONIZATION_EVENT },
    [SYNCHRONIZATION_EVENT_OP] = { sizeof(SynchronizationEventRequest), sizeof(bool), SYNCHRONIZATION_EVENT },
    [SYNCHRONIZATION_QUERY_EVENT] = { sizeof(SynchronizationObjectRequest), sizeof(SynchronizationEventState),
                                      SYNCHRONIZATION_EVENT },
    [SYNCHRONIZATION_OPEN_EVENT] = { sizeof(SynchronizationOpenRequest), sizeof(ServerObject *),
                                     SYNCHRONIZATION_EVENT },
    [SYNCHRONIZATION_CREATE_KEYED_EVENT] = { sizeof(SynchronizationCreateRequest), sizeof(SynchronizationCreateReply),
                                             SYNCHRONIZATION_KEYED_EVENT },
    [SYNCHRONIZATION_OPEN_KEYED_EVENT] = { sizeof(SynchronizationOpenRequest), sizeof(ServerObject *),
                                           SYNCHRONIZATION_KEYED_EVENT },
    [SYNCHRONIZATION_CREATE_MUTEX] = { sizeof(SynchronizationCreateRequest), sizeof(SynchronizationCreateReply),
                                       SYNCHRONIZATION_MUTEX },
    [SYNCHRONIZATION_RELEASE_MUTEX] = { sizeof(SynchronizationMutexRequest), sizeof(uint32_t), SYNCHRONIZATION_MUTEX },
    [SYNCHRONIZATION_OPEN_MUTEX] = { sizeof(SynchronizationOpenRequest), sizeof(ServerObject *),
                                     SYNCHRONIZATION_MUTEX },
    [SYNCHRONIZATION_QUERY_MUTEX] = { sizeof(SynchronizationMutexRequest), sizeof(SynchronizationMutexState),
                                      SYNCHRONIZATION_MUTEX },
    [SYNCHRONIZATION_CREATE_SEMAPHORE] = { sizeof(SynchronizationCreateRequest), sizeof(SynchronizationCreateReply),
                                           SYNCHRONIZATION_SEMAPHORE },
    [SYNCHRONIZATION_RELEASE_SEMAPHORE] = { sizeof(SynchronizationSemaphoreRequest), sizeof(uint32_t),
                                            SYNCHRONIZATION_SEMAPHORE },
    [SYNCHRONIZATION_QUERY_SEMAPHORE] = { sizeof(SynchronizationObjectRequest), sizeof(SynchronizationSemaphoreState),
                                          SYNCHRONIZATION_SEMAPHORE },
    [SYNCHRONIZATION_OPEN_SEMAPHORE] = { sizeof(SynchronizationOpenRequest), sizeof(ServerObject *),
                                         SYNCHRONIZATION_SEMAPHORE },
    [SYNCHRONIZATION_CREATE_TIMER] = { sizeof(SynchronizationCreateRequest), sizeof(SynchronizationCreateReply),
                                       SYNCHRONIZATION_TIMER },
    [SYNCHRONIZATION_OPEN_TIMER] = { sizeof(SynchronizationOpenRequest), sizeof(ServerObject *),
                                     SYNCHRONIZATION_TIMER },
    [SYNCHRONIZATION_SET_TIMER] = { sizeof(SynchronizationTimerRequest), sizeof(bool), SYNCHRONIZATION_TIMER },
    [SYNCHRONIZATION_CANCEL_TIMER] = { sizeof(SynchronizationObjectRequest), sizeof(bool), SYNCHRONIZATION_TIMER },
    [SYNCHRONIZATION_QUERY_TIMER] = { sizeof(SynchronizationObjectRequest), sizeof(SynchronizationTimerState),
                                      SYNCHRONIZATION_TIMER }
};

static RuntimeStatus invoke_object_operation(uint32_t opcode, SynchronizationDomain *domain,
                                             const SynchronizationRequestPayload *request,
                                             SynchronizationReplyPayload *reply)
{
    WaitQueue *queue = synchronization_wait_queue(request->object.object);
    if (!queue || queue->domain != domain) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    switch (opcode) {
    case SYNCHRONIZATION_EVENT_OP:
        return sync_event_op(&request->event, &reply->previous_state, false);
    case SYNCHRONIZATION_QUERY_EVENT:
        return sync_query_event(request->object.object, &reply->event, false);
    case SYNCHRONIZATION_RELEASE_MUTEX:
        return sync_release_mutex(&request->mutex, &reply->previous_count, false);
    case SYNCHRONIZATION_QUERY_MUTEX:
        return sync_query_mutex(&request->mutex, &reply->mutex, false);
    case SYNCHRONIZATION_RELEASE_SEMAPHORE:
        return sync_release_semaphore(&request->semaphore, &reply->previous_count, false);
    case SYNCHRONIZATION_QUERY_SEMAPHORE:
        return sync_query_semaphore(request->object.object, &reply->semaphore, false);
    case SYNCHRONIZATION_SET_TIMER:
        return synchronization_set_timer(&request->timer, &reply->previous_state);
    case SYNCHRONIZATION_CANCEL_TIMER:
        return synchronization_cancel_timer(request->object.object, &reply->previous_state);
    case SYNCHRONIZATION_QUERY_TIMER:
        return synchronization_query_timer(request->object.object, &reply->timer);
    default:
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
}

static RuntimeStatus invoke_synchronization(uint32_t opcode, SynchronizationDomain *domain,
                                           const SynchronizationRequestPayload *request,
                                           SynchronizationReplyPayload *reply)
{
    switch (opcode) {
    case SYNCHRONIZATION_SELECT:
        if (!request->select.thread || request->select.thread->domain != domain) {
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
        return synchronization_select(&request->select, &reply->wait);
    case SYNCHRONIZATION_CREATE_EVENT:
    case SYNCHRONIZATION_CREATE_KEYED_EVENT:
    case SYNCHRONIZATION_CREATE_MUTEX:
    case SYNCHRONIZATION_CREATE_SEMAPHORE:
    case SYNCHRONIZATION_CREATE_TIMER:
        return synchronization_create(domain, bindings[opcode].kind, &request->create, &reply->create);
    case SYNCHRONIZATION_OPEN_EVENT:
    case SYNCHRONIZATION_OPEN_KEYED_EVENT:
    case SYNCHRONIZATION_OPEN_MUTEX:
    case SYNCHRONIZATION_OPEN_SEMAPHORE:
    case SYNCHRONIZATION_OPEN_TIMER:
        return synchronization_open(domain, bindings[opcode].kind, request->open.name, &reply->object);
    default:
        return invoke_object_operation(opcode, domain, request, reply);
    }
}

static RuntimeStatus handle_synchronization(RuntimeContext *context, GuestProcess *process,
                                           const ServerRequest *request, ServerReply *reply)
{
    (void)process;
    if (request->opcode >= sizeof(bindings) / sizeof(bindings[0])) {
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
    const SynchronizationBinding *binding = &bindings[request->opcode];
    if (!binding->request_size || request->size != binding->request_size || reply->capacity < binding->reply_size) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    SynchronizationDomain *domain = synchronization_get_domain(context);
    if (!domain) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    SynchronizationRequestPayload input;
    SynchronizationReplyPayload output = {0};
    memcpy(&input, request->data, binding->request_size);
    RuntimeStatus status = invoke_synchronization(request->opcode, domain, &input, &output);
    if (status == RUNTIME_STATUS_OK) {
        memcpy(reply->data, &output, binding->reply_size);
        reply->size = binding->reply_size;
    }
    return status;
}

static int register_synchronization(ServerBus *bus, HotPath *hot_path)
{
    for (size_t opcode = 0; opcode < sizeof(bindings) / sizeof(bindings[0]); ++opcode) {
        if (bindings[opcode].request_size) {
            RuntimeStatus status = server_bus_register_handler(bus, (uint32_t)opcode, handle_synchronization);
            if (status != RUNTIME_STATUS_OK) {
                return status;
            }
        }
    }
    const SynchronizationHotPath operations = { .wait = sync_futex_wait, .wake = sync_futex_wake };
    return hot_path_register_synchronization(hot_path, &operations);
}

static const char *const synchronization_dependencies[] = { "logging", NULL };

const RuntimeModule synchronization_module = {
    .name = "synchronization",
    .dependencies = synchronization_dependencies,
    .initialize = initialize_synchronization,
    .register_handlers = register_synchronization,
    .shutdown = shutdown_synchronization
};
CARAFE_REGISTER_MODULE(synchronization_module);
