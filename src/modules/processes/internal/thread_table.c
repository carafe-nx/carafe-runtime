#define _POSIX_C_SOURCE 200809L
#include "processes_internal.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { GUEST_CONTEXT_STOP_TIMEOUT_SECONDS = 5 };

struct GuestUserApc {
    GuestUserApc *next;
    size_t size;
    unsigned char data[];
};

GuestThread *processes_find_thread_locked(const ProcessesDomain *domain, uint32_t thread_id)
{
    for (GuestProcess *process = domain->processes; process; process = process->next) {
        for (GuestThread *thread = process->threads; thread; thread = thread->next) {
            if (thread->record.client_id.thread_id == thread_id) {
                return thread;
            }
        }
    }
    return NULL;
}

static GuestThread *find_thread_record_locked(const ProcessesDomain *domain, uint32_t thread_id)
{
    GuestThread *thread = processes_find_thread_locked(domain, thread_id);
    if (thread) {
        return thread;
    }
    for (GuestProcess *owner = domain->processes; owner; owner = owner->next) {
        for (GuestHandleEntry *entry = owner->handles.entries; entry; entry = entry->next) {
            if (entry->kind == GUEST_HANDLE_THREAD) {
                thread = entry->record;
                if (thread->record.client_id.thread_id == thread_id) {
                    return thread;
                }
            }
        }
    }
    return NULL;
}

static void destroy_thread(void *state)
{
    GuestThread *thread = state;
    if (thread->synchronization && synchronization_thread_destroy(thread->synchronization) != RUNTIME_STATUS_OK) {
        abort();
    }
    while (thread->first_apc) {
        GuestUserApc *apc = thread->first_apc;
        thread->first_apc = apc->next;
        free(apc);
    }
    free(thread);
}

static const WaitableOps thread_wait_operations = {
    .is_ready = processes_exit_ready,
    .consume = processes_exit_consume,
    .destroy = destroy_thread
};

static RuntimeStatus allocate_thread(ProcessesDomain *domain, GuestProcess *process,
                                      const GuestThreadCreateInfo *info, GuestThread **out_thread)
{
    int64_t start_time;
    RuntimeStatus status = processes_get_start_time(&start_time);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GuestThread *thread = calloc(1, sizeof(*thread));
    if (!thread) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    thread->record = (GuestThreadRecord){
        .client_id.process_id = process->record.process_id,
        .environment = info->environment,
        .start_time = start_time,
        .entry_point = info->entry_point,
        .suspend_count = info->suspended ? 1u : 0u,
        .exit_code = GUEST_STILL_ACTIVE
    };
    thread->process = process;
    thread->is_system = info->is_system;
    thread->request_checkpoint = info->request_checkpoint;
    thread->checkpoint_context = info->checkpoint_context;

    status = processes_allocate_client_id_locked(domain, &thread->record.client_id.thread_id);
    if (status == RUNTIME_STATUS_OK) {
        status = synchronization_thread_create(domain->synchronization, &thread->synchronization);
    }
    if (status == RUNTIME_STATUS_OK && info->suspended) {
        status = synchronization_thread_set_stop(thread->synchronization, true, false);
    }
    if (status == RUNTIME_STATUS_OK) {
        status = synchronization_waitable_create(domain->synchronization, &thread_wait_operations,
                                                  &thread->wait_state, &thread->waitable);
    }
    if (status != RUNTIME_STATUS_OK) {
        destroy_thread(thread);
        return status;
    }
    *out_thread = thread;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus create_thread_locked(ProcessesDomain *domain, GuestProcess *caller, GuestProcess *process,
                                          const GuestThreadCreateInfo *info, GuestObjectHandle *out_thread)
{
    if (!processes_process_accepts_handles(caller) || !process) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    if (process->record.phase >= GUEST_PROCESS_EXITING) {
        return RUNTIME_STATUS_PERMISSION_DENIED;
    }
    if (process->record.live_threads == UINT32_MAX) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    GuestThread *thread;
    RuntimeStatus status = allocate_thread(domain, process, info, &thread);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    status = processes_allocate_handle_locked(domain, caller, thread->waitable, GUEST_HANDLE_THREAD,
                                              thread, info->access, info->inheritable, &out_thread->handle);
    if (status != RUNTIME_STATUS_OK) {
        server_object_release(thread->waitable);
        return status;
    }
    thread->next = process->threads;
    process->threads = thread;
    ++process->record.live_threads;
    out_thread->id = thread->record.client_id.thread_id;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus processes_guest_thread_create(RuntimeContext *runtime, uint32_t caller_id,
                                            uint32_t process_id, const GuestThreadCreateInfo *info,
                                            GuestObjectHandle *out_thread)
{
    if (!info || !out_thread) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    *out_thread = (GuestObjectHandle){0};
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status == RUNTIME_STATUS_OK) {
        status = create_thread_locked(domain, processes_find_caller_locked(domain, caller_id),
                                      processes_find_process_locked(domain, process_id), info, out_thread);
        processes_domain_unlock(domain);
    }
    return status;
}

RuntimeStatus processes_thread_create_for_handle(RuntimeContext *runtime, uint32_t caller_id,
                                                 const GuestThreadCreateRequest *request,
                                                 GuestObjectHandle *out_thread)
{
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    GuestProcess *caller = processes_find_caller_locked(domain, caller_id);
    GuestProcess *process;
    status = processes_resolve_process_locked(caller, request->process, GUEST_PROCESS_CREATE_THREAD_ACCESS, &process);
    if (status == RUNTIME_STATUS_OK) {
        status = create_thread_locked(domain, caller, process, &request->info, out_thread);
    }
    processes_domain_unlock(domain);
    return status;
}

RuntimeStatus processes_guest_thread_open(RuntimeContext *runtime, uint32_t caller_id, uint32_t thread_id,
                                          uint32_t access, ServerHandle *out_handle)
{
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status == RUNTIME_STATUS_OK) {
        GuestThread *thread = find_thread_record_locked(domain, thread_id);
        GuestProcess *caller = processes_find_caller_locked(domain, caller_id);
        status = thread ? processes_allocate_handle_locked(domain, caller, thread->waitable,
                                                            GUEST_HANDLE_THREAD, thread, access, false, out_handle) :
                          RUNTIME_STATUS_NOT_FOUND;
        processes_domain_unlock(domain);
    }
    return status;
}

RuntimeStatus processes_get_next_thread(RuntimeContext *runtime, uint32_t guest_pid, uint32_t previous_tid,
                                       uint32_t *out_next_tid)
{
    if (!guest_pid || !out_next_tid)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_next_tid = 0;
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK)
        return status;

    GuestProcess *process = processes_find_process_locked(domain, guest_pid);
    for (GuestThread *thread = process ? process->threads : NULL; thread; thread = thread->next) {
        uint32_t thread_id = thread->record.client_id.thread_id;
        if (!thread->record.exited && thread_id > previous_tid &&
            (!*out_next_tid || thread_id < *out_next_tid))
            *out_next_tid = thread_id;
    }
    processes_domain_unlock(domain);
    return *out_next_tid ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_FOUND;
}

RuntimeStatus processes_thread_query_for_handle(RuntimeContext *runtime, uint32_t caller_id,
                                                const GuestThreadHandleRequest *request, GuestThreadRecord *out_thread)
{
    if (!out_thread) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status == RUNTIME_STATUS_OK) {
        GuestThread *thread;
        status = processes_resolve_thread_locked(domain, processes_find_caller_locked(domain, caller_id),
                                                 request->handle, request->calling_thread_id,
                                                 request->access ? request->access :
                                                 GUEST_THREAD_QUERY_LIMITED_ACCESS, &thread);
        if (status == RUNTIME_STATUS_OK) {
            *out_thread = thread->record;
            GuestProcess *process = processes_find_process_locked(domain, out_thread->client_id.process_id);
            out_thread->last_thread = process && process->record.live_threads == 1;
        }
        processes_domain_unlock(domain);
    }
    return status;
}

RuntimeStatus processes_guest_thread_query(RuntimeContext *runtime, uint32_t caller_id, ServerHandle handle,
                                           GuestThreadRecord *out_record)
{
    GuestThreadHandleRequest request = {.handle = handle};
    return processes_thread_query_for_handle(runtime, caller_id, &request, out_record);
}

RuntimeStatus processes_guest_thread_initialize(RuntimeContext *runtime, GuestClientId client_id,
                                                uint64_t native_teb, uint64_t entry_point)
{
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GuestThread *thread = processes_find_thread_locked(domain, client_id.thread_id);
    if (!thread || thread->record.client_id.process_id != client_id.process_id)
        status = RUNTIME_STATUS_NOT_FOUND;
    else if (thread->initialized)
        status = RUNTIME_STATUS_ALREADY_EXISTS;
    else if (!thread->is_system && !native_teb)
        status = RUNTIME_STATUS_INVALID_ARGUMENT;
    else {
        thread->record.environment.native_teb = native_teb;
        thread->record.entry_point = entry_point;
        thread->initialized = true;
    }
    processes_domain_unlock(domain);
    return status;
}

RuntimeStatus processes_guest_thread_update(RuntimeContext *runtime, uint32_t caller_id, ServerHandle handle,
                                            uint32_t calling_thread_id, const GuestThreadUpdate *update)
{
    if (!update || ((update->mask & GUEST_THREAD_UPDATE_AFFINITY) && !update->affinity))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GuestThread *thread;
    status = processes_resolve_thread_locked(domain, processes_find_caller_locked(domain, caller_id),
                                             handle, calling_thread_id, GUEST_THREAD_SET_ACCESS, &thread);
    if (status == RUNTIME_STATUS_OK) {
        if (update->mask & GUEST_THREAD_UPDATE_AFFINITY)
            thread->record.affinity = update->affinity;
        if (update->mask & GUEST_THREAD_UPDATE_PRIORITY)
            thread->record.priority = update->priority;
        if (update->mask & GUEST_THREAD_UPDATE_BASE_PRIORITY)
            thread->record.base_priority = update->base_priority;
        if (update->mask & GUEST_THREAD_UPDATE_ENTRY_POINT)
            thread->record.entry_point = update->entry_point;
    }
    processes_domain_unlock(domain);
    return status;
}

static RuntimeStatus request_remote_thread_exit_locked(ProcessesDomain *domain, GuestThread *thread, uint32_t exit_code)
{
    if (thread->record.termination_requested)
        return RUNTIME_STATUS_OK;
    if (!thread->stopped && !thread->wake_on_termination) {
        bool delayed;
        RuntimeStatus status = synchronization_thread_delay_pending(thread->synchronization, &delayed);
        if (status != RUNTIME_STATUS_OK || !delayed)
            return status == RUNTIME_STATUS_OK ? RUNTIME_STATUS_NOT_SUPPORTED : status;
    }
    processes_thread_request_exit_locked(thread, exit_code);
    processes_wake_gate_locked(domain);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus processes_guest_thread_request_termination(RuntimeContext *runtime, uint32_t caller_id,
                                                          ServerHandle handle, uint32_t calling_thread_id,
                                                          uint32_t exit_code, bool *out_self)
{
    if (!out_self)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_self = false;
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GuestThread *thread;
    status = processes_resolve_thread_locked(domain, processes_find_caller_locked(domain, caller_id),
                                             handle, calling_thread_id, GUEST_THREAD_TERMINATE_ACCESS, &thread);
    if (status == RUNTIME_STATUS_OK && !thread->record.exited) {
        if (thread->record.client_id.thread_id == calling_thread_id) {
            if (!thread->record.termination_requested)
                thread->requested_exit_code = exit_code;
            thread->self_exit_requested = true;
            *out_self = true;
        } else {
            status = request_remote_thread_exit_locked(domain, thread, exit_code);
        }
    }
    processes_domain_unlock(domain);
    return status;
}

static void request_checkpoint(GuestThread *thread)
{
    if (thread->request_checkpoint) {
        thread->request_checkpoint(thread->checkpoint_context);
    }
}

static void publish_wait_stop(GuestThread *thread)
{
    if (synchronization_thread_set_stop(thread->synchronization, thread->record.suspend_count != 0,
                                        thread->record.termination_requested) != RUNTIME_STATUS_OK)
        abort();
}

void processes_thread_request_exit_locked(GuestThread *thread, uint32_t exit_code)
{
    if (!thread->record.exited) {
        bool first_request = !thread->record.termination_requested;
        thread->record.termination_requested = true;
        thread->requested_exit_code = exit_code;
        if (first_request) {
            publish_wait_stop(thread);
            if (thread->wake_on_termination)
                thread->wake_on_termination(thread->termination_wait);
            request_checkpoint(thread);
        }
    }
}

static RuntimeStatus suspend_thread_locked(GuestThread *thread, uint32_t *out_previous)
{
    *out_previous = thread->record.suspend_count;
    if (thread->record.exited || thread->record.termination_requested) {
        return RUNTIME_STATUS_PERMISSION_DENIED;
    }
    if (thread->record.suspend_count == GUEST_MAXIMUM_SUSPEND_COUNT) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    if (thread->record.suspend_count++ == 0) {
        publish_wait_stop(thread);
        request_checkpoint(thread);
    }
    return RUNTIME_STATUS_OK;
}

static void resume_thread_locked(ProcessesDomain *domain, GuestThread *thread, uint32_t *out_previous)
{
    *out_previous = thread->record.suspend_count;
    if (thread->record.suspend_count && --thread->record.suspend_count == 0) {
        publish_wait_stop(thread);
        processes_wake_gate_locked(domain);
    }
}

static RuntimeStatus operate_thread_locked(ProcessesDomain *domain, GuestThread *thread, uint32_t opcode,
                                          uint32_t exit_code, uint32_t *out_previous)
{
    switch (opcode) {
    case PROCESSES_SUSPEND_THREAD:
        return out_previous ? suspend_thread_locked(thread, out_previous) : RUNTIME_STATUS_INVALID_ARGUMENT;
    case PROCESSES_RESUME_THREAD:
        if (!out_previous) {
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
        resume_thread_locked(domain, thread, out_previous);
        return RUNTIME_STATUS_OK;
    case PROCESSES_TERMINATE_THREAD:
        processes_thread_request_exit_locked(thread, exit_code);
        processes_wake_gate_locked(domain);
        return RUNTIME_STATUS_OK;
    default:
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
}

static RuntimeStatus operate_thread(RuntimeContext *runtime, uint32_t thread_id, uint32_t opcode,
                                    uint32_t exit_code, uint32_t *out_previous)
{
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status == RUNTIME_STATUS_OK) {
        GuestThread *thread = processes_find_thread_locked(domain, thread_id);
        status = thread ? operate_thread_locked(domain, thread, opcode, exit_code, out_previous) :
                          RUNTIME_STATUS_NOT_FOUND;
        processes_domain_unlock(domain);
    }
    return status;
}

RuntimeStatus processes_thread_operation_for_handle(RuntimeContext *runtime, uint32_t caller_id,
                                                    uint32_t opcode, const GuestThreadHandleRequest *request,
                                                    uint32_t exit_code, uint32_t *out_previous)
{
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status == RUNTIME_STATUS_OK) {
        uint32_t access = opcode == PROCESSES_TERMINATE_THREAD ? GUEST_THREAD_TERMINATE_ACCESS :
                                                               GUEST_THREAD_SUSPEND_RESUME_ACCESS;
        GuestThread *thread;
        status = processes_resolve_thread_locked(domain, processes_find_caller_locked(domain, caller_id),
                                                 request->handle, request->calling_thread_id, access, &thread);
        if (status == RUNTIME_STATUS_OK) {
            status = operate_thread_locked(domain, thread, opcode, exit_code, out_previous);
        }
        processes_domain_unlock(domain);
    }
    return status;
}

RuntimeStatus processes_guest_thread_suspend(RuntimeContext *runtime, uint32_t thread_id, uint32_t *out_previous)
{
    return operate_thread(runtime, thread_id, PROCESSES_SUSPEND_THREAD, 0, out_previous);
}

RuntimeStatus processes_guest_thread_resume(RuntimeContext *runtime, uint32_t thread_id, uint32_t *out_previous)
{
    return operate_thread(runtime, thread_id, PROCESSES_RESUME_THREAD, 0, out_previous);
}

RuntimeStatus processes_guest_thread_terminate(RuntimeContext *runtime, uint32_t thread_id, uint32_t exit_code)
{
    return operate_thread(runtime, thread_id, PROCESSES_TERMINATE_THREAD, exit_code, NULL);
}

RuntimeStatus processes_guest_thread_set_termination_wait(RuntimeContext *runtime, uint32_t thread_id,
                                                          void (*wake)(void *), void *context)
{
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GuestThread *thread = processes_find_thread_locked(domain, thread_id);
    if (thread && !thread->record.exited) {
        thread->wake_on_termination = wake;
        thread->termination_wait = context;
        if (wake && thread->record.termination_requested)
            wake(context);
    } else {
        status = RUNTIME_STATUS_NOT_FOUND;
    }
    processes_domain_unlock(domain);
    return status;
}

static bool thread_is_ending(const GuestThread *thread)
{
    return thread->record.exited || thread->record.termination_requested;
}

static RuntimeStatus acknowledge_suspend_locked(ProcessesDomain *domain, GuestThread *thread, void *frame,
                                                 GuestStoppedContextPrepare prepare)
{
    if (thread->stopped)
        return RUNTIME_STATUS_BUSY;
    if (prepare)
        prepare(frame);
    thread->stopped_context = frame;
    thread->stopped = true;
    processes_wake_gate_locked(domain);
    int error = 0;
    while (thread->record.suspend_count && !thread_is_ending(thread) && !error) {
        error = pthread_cond_wait(&domain->runnable, &domain->lock);
    }
    thread->stopped = false;
    thread->stopped_context = NULL;
    return error ? RUNTIME_STATUS_INTERNAL_ERROR : RUNTIME_STATUS_OK;
}

static RuntimeStatus wait_for_gate_locked(ProcessesDomain *domain, GuestThread *thread, void *frame,
                                          GuestStoppedContextPrepare prepare, uint32_t *out_exit_code)
{
    if (thread->record.suspend_count && !thread_is_ending(thread)) {
        RuntimeStatus status = acknowledge_suspend_locked(domain, thread, frame, prepare);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    if (thread_is_ending(thread)) {
        *out_exit_code = thread->record.exited ? thread->record.exit_code : thread->requested_exit_code;
        return RUNTIME_STATUS_PERMISSION_DENIED;
    }
    *out_exit_code = GUEST_STILL_ACTIVE;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus processes_guest_thread_wait_with_context(RuntimeContext *runtime, uint32_t thread_id,
                                                       void *frame, GuestStoppedContextPrepare prepare,
                                                       uint32_t *out_exit_code)
{
    if (!out_exit_code) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    GuestThread *thread = processes_find_thread_locked(domain, thread_id);
    status = thread ? server_object_retain(thread->waitable) : RUNTIME_STATUS_NOT_FOUND;
    if (status == RUNTIME_STATUS_OK) {
        status = wait_for_gate_locked(domain, thread, frame, prepare, out_exit_code);
        server_object_release(thread->waitable);
    }
    processes_domain_unlock(domain);
    return status;
}

RuntimeStatus processes_guest_thread_wait_until_runnable(RuntimeContext *runtime, uint32_t thread_id,
                                                         uint32_t *out_exit_code)
{
    return processes_guest_thread_wait_with_context(runtime, thread_id, NULL, NULL, out_exit_code);
}

static RuntimeStatus await_stopped_context_locked(ProcessesDomain *domain, const GuestThread *thread)
{
    struct timespec deadline;
    if (clock_gettime(CLOCK_REALTIME, &deadline))
        return RUNTIME_STATUS_IO_ERROR;
    deadline.tv_sec += GUEST_CONTEXT_STOP_TIMEOUT_SECONDS;
    while (thread->record.suspend_count && !thread_is_ending(thread) && !thread->stopped) {
        int error = pthread_cond_timedwait(&domain->runnable, &domain->lock, &deadline);
        if (error == ETIMEDOUT)
            break;
        if (error)
            return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus access_stopped_context_locked(ProcessesDomain *domain, GuestThread *thread,
                                                   GuestStoppedContextOperation operation, void *context)
{
    if (thread->is_system)
        return RUNTIME_STATUS_PERMISSION_DENIED;
    if (thread->record.suspend_count && !thread_is_ending(thread) && !thread->stopped) {
        RuntimeStatus status = await_stopped_context_locked(domain, thread);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    if (thread_is_ending(thread))
        return RUNTIME_STATUS_NOT_FOUND;
    if (!thread->record.suspend_count || !thread->stopped)
        return RUNTIME_STATUS_BUSY;
    return operation(&thread->record.environment, thread->stopped_context, context);
}

RuntimeStatus processes_guest_thread_access_context(RuntimeContext *runtime, uint32_t caller_id,
                                                     ServerHandle handle, uint32_t calling_thread_id, bool set,
                                                     GuestStoppedContextOperation operation, void *operation_context,
                                                     bool *out_self)
{
    if (!operation || !out_self)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_self = false;
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GuestThread *thread;
    uint32_t access = set ? GUEST_THREAD_SET_CONTEXT_ACCESS : GUEST_THREAD_GET_CONTEXT_ACCESS;
    status = processes_resolve_thread_locked(domain, processes_find_caller_locked(domain, caller_id),
                                             handle, calling_thread_id, access, &thread);
    if (status == RUNTIME_STATUS_OK) {
        *out_self = thread->record.client_id.thread_id == calling_thread_id;
        if (!*out_self) {
            status = server_object_retain(thread->waitable);
            if (status == RUNTIME_STATUS_OK) {
                status = access_stopped_context_locked(domain, thread, operation, operation_context);
                server_object_release(thread->waitable);
            }
        }
    }
    processes_domain_unlock(domain);
    return status;
}

RuntimeStatus processes_guest_thread_synchronization(RuntimeContext *runtime, uint32_t thread_id,
                                                     SynchronizationThread **out_thread)
{
    if (!out_thread) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status == RUNTIME_STATUS_OK) {
        GuestThread *thread = processes_find_thread_locked(domain, thread_id);
        if (thread) {
            *out_thread = thread->synchronization;
        } else {
            status = RUNTIME_STATUS_NOT_FOUND;
        }
        processes_domain_unlock(domain);
    }
    return status;
}

static void unlink_thread_locked(GuestThread *thread)
{
    GuestThread **link = &thread->process->threads;
    while (*link != thread) {
        link = &(*link)->next;
    }
    *link = thread->next;
    thread->next = NULL;
    thread->process = NULL;
}

static RuntimeStatus exit_thread_locked(ProcessesDomain *domain, GuestThread *thread, uint32_t exit_code)
{
    int64_t exit_time;
    RuntimeStatus status = processes_get_start_time(&exit_time);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = synchronization_thread_destroy(thread->synchronization);
    if (status == RUNTIME_STATUS_BUSY) {
        RuntimeStatus interruption = synchronization_thread_exit(thread->synchronization);
        return interruption == RUNTIME_STATUS_OK ? RUNTIME_STATUS_BUSY : interruption;
    }
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    thread->synchronization = NULL;
    thread->record.exit_code = (thread->record.termination_requested || thread->self_exit_requested) ?
                               thread->requested_exit_code : exit_code;
    thread->record.exited = true;
    thread->record.exit_time = exit_time;
    thread->record.suspend_count = 0;
    thread->request_checkpoint = NULL;
    thread->wake_on_termination = NULL;
    thread->termination_wait = NULL;
    thread->checkpoint_context = NULL;

    GuestProcess *process = thread->process;
    unlink_thread_locked(thread);
    --process->record.live_threads;
    process->last_thread_exit_code = thread->record.exit_code;
    processes_wake_gate_locked(domain);
    processes_signal_exit(thread->waitable);
    server_object_release(thread->waitable);
    if (process->armed) {
        processes_finalize_locked(domain, process);
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus processes_guest_thread_queue_apc(RuntimeContext *runtime, uint32_t caller_id, ServerHandle target,
                                               uint32_t calling_thread, const void *data, size_t size, bool *self)
{
    enum { MAX_USER_APC_SIZE = 512 };
    if (!self || size > MAX_USER_APC_SIZE || (size && !data))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GuestThread *thread;
    status = processes_resolve_thread_locked(domain, processes_find_caller_locked(domain, caller_id),
        target, calling_thread, size ? GUEST_THREAD_SET_CONTEXT_ACCESS : 0, &thread);
    if (status == RUNTIME_STATUS_OK) {
        *self = thread->record.client_id.thread_id == calling_thread;
        if (size && !thread->synchronization)
            status = RUNTIME_STATUS_NOT_FOUND;
    }
    if (status == RUNTIME_STATUS_OK && size) {
        GuestUserApc *apc = malloc(sizeof(*apc) + size);
        status = apc ? synchronization_queue_apc(thread->synchronization, false, 0) : RUNTIME_STATUS_OUT_OF_MEMORY;
        if (status == RUNTIME_STATUS_OK) {
            apc->next = NULL;
            apc->size = size;
            memcpy(apc->data, data, size);
            if (thread->last_apc)
                thread->last_apc->next = apc;
            else
                thread->first_apc = apc;
            thread->last_apc = apc;
        } else {
            free(apc);
        }
    }
    processes_domain_unlock(domain);
    return status;
}

RuntimeStatus processes_guest_thread_take_apc(RuntimeContext *runtime, uint32_t thread_id, void *data,
                                              size_t capacity, size_t *written)
{
    if (!written || (capacity && !data))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GuestThread *thread = processes_find_thread_locked(domain, thread_id);
    GuestUserApc *apc = thread ? thread->first_apc : NULL;
    if (apc) {
        thread->first_apc = apc->next;
        if (!thread->first_apc)
            thread->last_apc = NULL;
        *written = apc->size < capacity ? apc->size : capacity;
        if (*written)
            memcpy(data, apc->data, *written);
        free(apc);
    } else {
        status = RUNTIME_STATUS_NOT_FOUND;
    }
    processes_domain_unlock(domain);
    return status;
}

RuntimeStatus processes_guest_thread_exit(RuntimeContext *runtime, uint32_t thread_id, uint32_t exit_code)
{
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status == RUNTIME_STATUS_OK) {
        GuestThread *thread = processes_find_thread_locked(domain, thread_id);
        status = thread ? exit_thread_locked(domain, thread, exit_code) : RUNTIME_STATUS_NOT_FOUND;
        processes_domain_unlock(domain);
    }
    return status;
}
