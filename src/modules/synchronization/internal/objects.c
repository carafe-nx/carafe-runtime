#include <stdlib.h>
#include <string.h>

#include "synchronization_internal.h"

RuntimeStatus sync_lock(SynchronizationDomain *domain, bool direct)
{
    if (direct && !sync_platform_try_lock(&domain->lock)) {
        return RUNTIME_STATUS_BUSY;
    }
    return direct || sync_platform_lock(&domain->lock) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_INTERNAL_ERROR;
}

void sync_unlock(SynchronizationDomain *domain)
{
    if (!sync_platform_unlock(&domain->lock)) {
        abort();
    }
}

void sync_domain_retain(SynchronizationDomain *domain)
{
    atomic_fetch_add_explicit(&domain->references, 1, memory_order_relaxed);
}

void sync_domain_release(SynchronizationDomain *domain)
{
    if (atomic_fetch_sub_explicit(&domain->references, 1, memory_order_acq_rel) == 1) {
        sync_platform_destroy_lock(&domain->lock);
        free(domain);
    }
}

static void remove_name_locked(WaitQueue *queue)
{
    WaitQueue **named = &queue->domain->named_objects;
    while (*named && *named != queue) {
        named = &(*named)->next_named;
    }
    if (*named) {
        *named = queue->next_named;
    }
}

static void free_queue(WaitQueue *queue)
{
    SynchronizationDomain *domain = queue->domain;
    if (queue->operations && queue->operations->destroy) {
        queue->operations->destroy(queue->state);
    }
    free(queue);
    sync_domain_release(domain);
}

static void destroy_waitable(ServerObject *object)
{
    WaitQueue *queue = server_object_data(object);
    SynchronizationDomain *domain = queue->domain;
    if (sync_lock(domain, false) != RUNTIME_STATUS_OK) {
        abort();
    }
    bool last_reference = --queue->references == 0;
    if (last_reference && queue->name[0]) {
        remove_name_locked(queue);
    }
    if (last_reference && queue->kind == SYNCHRONIZATION_MUTEX) {
        sync_unlink_mutex_locked(queue);
    }
    sync_unlock(domain);
    if (last_reference) {
        free_queue(queue);
    }
}

static const ServerObjectOps waitable_object_operations = { .destroy = destroy_waitable };

static RuntimeStatus wrap_waitable(WaitQueue *queue, ServerObject **out_object)
{
    if (queue->references == SIZE_MAX) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    RuntimeStatus status = server_object_create(SYNCHRONIZATION_WAITABLE_OBJECT, &waitable_object_operations,
                                                queue, out_object);
    if (status == RUNTIME_STATUS_OK) {
        ++queue->references;
    }
    return status;
}

static RuntimeStatus allocate_queue(SynchronizationDomain *domain, int kind, const char *name,
                                    WaitQueue **out_queue)
{
    size_t name_size = name ? strlen(name) : 0;
    if (name_size >= SIZE_MAX - sizeof(WaitQueue)) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    WaitQueue *queue = calloc(1, sizeof(*queue) + name_size + 1);
    if (!queue) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    queue->domain = domain;
    queue->kind = kind;
    if (name_size) {
        memcpy(queue->name, name, name_size);
    }
    sync_domain_retain(domain);
    *out_queue = queue;
    return RUNTIME_STATUS_OK;
}

WaitQueue *synchronization_wait_queue(const ServerObject *object)
{
    return object && server_object_type(object) == SYNCHRONIZATION_WAITABLE_OBJECT ?
           server_object_data(object) : NULL;
}

WaitQueue *sync_typed_queue(ServerObject *object, int kind)
{
    WaitQueue *queue = synchronization_wait_queue(object);
    return queue && queue->kind == kind ? queue : NULL;
}

RuntimeStatus synchronization_waitable_create(SynchronizationDomain *domain, const WaitableOps *operations,
                                              void *state, ServerObject **out_object)
{
    if (!domain || !operations || !operations->is_ready || !operations->consume || !out_object) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WaitQueue *queue;
    RuntimeStatus status = allocate_queue(domain, SYNCHRONIZATION_CUSTOM, NULL, &queue);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    status = wrap_waitable(queue, out_object);
    if (status != RUNTIME_STATUS_OK) {
        free_queue(queue);
        return status;
    }
    queue->operations = operations;
    queue->state = state;
    return status;
}

RuntimeStatus synchronization_wait_queue_update(WaitQueue *queue, void (*update)(void *, void *),
                                                void *argument)
{
    if (!queue || queue->kind != SYNCHRONIZATION_CUSTOM || !update) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = sync_lock(queue->domain, false);
    if (status == RUNTIME_STATUS_OK) {
        update(queue->state, argument);
        if (queue->first) {
            sync_notify_locked(queue, sync_now());
        }
        sync_unlock(queue->domain);
    }
    return status;
}

static RuntimeStatus find_named_locked(SynchronizationDomain *domain, SynchronizationKind kind,
                                        const char *name, ServerObject **out_object)
{
    for (WaitQueue *queue = domain->named_objects; queue; queue = queue->next_named) {
        if (strcmp(queue->name, name) != 0) {
            continue;
        }
        if (queue->kind != (int)kind) {
            return RUNTIME_STATUS_ALREADY_EXISTS;
        }
        return wrap_waitable(queue, out_object);
    }
    return RUNTIME_STATUS_NOT_FOUND;
}

static void initialize_queue(WaitQueue *queue, const SynchronizationCreateRequest *request)
{
    queue->state = queue;
    switch (queue->kind) {
    case SYNCHRONIZATION_EVENT:
        queue->operations = &sync_event_operations;
        queue->value.event = (SynchronizationEventState){ request->initial.event.manual_reset,
                                                          request->initial.event.signaled };
        break;
    case SYNCHRONIZATION_MUTEX:
        queue->operations = &sync_mutex_operations;
        break;
    case SYNCHRONIZATION_SEMAPHORE:
        queue->operations = &sync_semaphore_operations;
        queue->value.semaphore = (SynchronizationSemaphoreState){ request->initial.semaphore.count,
                                                                  request->initial.semaphore.maximum };
        break;
    case SYNCHRONIZATION_TIMER:
        queue->operations = &sync_timer_operations;
        queue->value.timer.deadline = SYNCHRONIZATION_INFINITE;
        queue->value.timer.manual_reset = request->initial.timer.manual_reset;
        break;
    }
}

static RuntimeStatus publish_object_locked(WaitQueue *queue, SynchronizationThread *initial_owner,
                                           SynchronizationCreateReply *out_reply)
{
    if (queue->name[0]) {
        ServerObject *existing = NULL;
        RuntimeStatus status = find_named_locked(queue->domain, queue->kind, queue->name, &existing);
        if (status != RUNTIME_STATUS_NOT_FOUND) {
            *out_reply = (SynchronizationCreateReply){ .object = existing };
            return status;
        }
    }
    if (initial_owner && initial_owner->exited) {
        return RUNTIME_STATUS_PERMISSION_DENIED;
    }
    RuntimeStatus status = wrap_waitable(queue, &out_reply->object);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (initial_owner) {
        sync_acquire_mutex_locked(queue, initial_owner);
    }
    if (queue->name[0]) {
        queue->next_named = queue->domain->named_objects;
        queue->domain->named_objects = queue;
    }
    out_reply->created = true;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus synchronization_create(SynchronizationDomain *domain, SynchronizationKind kind,
                                     const SynchronizationCreateRequest *request,
                                     SynchronizationCreateReply *out_reply)
{
    if (!domain || !request || !out_reply || kind < SYNCHRONIZATION_EVENT || kind > SYNCHRONIZATION_TIMER) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (kind == SYNCHRONIZATION_SEMAPHORE &&
        (!request->initial.semaphore.maximum || request->initial.semaphore.count > request->initial.semaphore.maximum)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    SynchronizationThread *owner = kind == SYNCHRONIZATION_MUTEX ? request->initial.mutex.initial_owner : NULL;
    if (owner && owner->domain != domain) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WaitQueue *queue;
    RuntimeStatus status = allocate_queue(domain, kind, request->name, &queue);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    initialize_queue(queue, request);
    SynchronizationCreateReply result = {0};
    status = sync_lock(domain, false);
    if (status == RUNTIME_STATUS_OK) {
        status = publish_object_locked(queue, owner, &result);
        sync_unlock(domain);
    }
    if (!result.created) {
        free_queue(queue);
    }
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    *out_reply = result;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus synchronization_open(SynchronizationDomain *domain, SynchronizationKind kind,
                                   const char *name, ServerObject **out_object)
{
    if (!domain || !name || !name[0] || !out_object ||
        kind < SYNCHRONIZATION_EVENT || kind > SYNCHRONIZATION_TIMER) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = sync_lock(domain, false);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    ServerObject *object = NULL;
    status = find_named_locked(domain, kind, name, &object);
    sync_unlock(domain);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    *out_object = object;
    return RUNTIME_STATUS_OK;
}
