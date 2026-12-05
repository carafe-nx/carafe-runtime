#define _POSIX_C_SOURCE 200809L
#include "processes_internal.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "memory.h"

enum { GUEST_CLIENT_ID_BASE = 0x100, GUEST_CLIENT_ID_STEP = 4, GUEST_HANDLE_BASE = 0x100 };

static pthread_mutex_t domains_lock = PTHREAD_MUTEX_INITIALIZER;
static ProcessesDomain *domains;

static void require_thread_success(int error)
{
    if (error != 0) {
        abort();
    }
}

void processes_domain_lock(ProcessesDomain *domain)
{
    require_thread_success(pthread_mutex_lock(&domain->lock));
}

void processes_domain_unlock(ProcessesDomain *domain)
{
    require_thread_success(pthread_mutex_unlock(&domain->lock));
}

void processes_wake_gate_locked(ProcessesDomain *domain)
{
    require_thread_success(pthread_cond_broadcast(&domain->runnable));
}

RuntimeStatus processes_domain_acquire(RuntimeContext *runtime, ProcessesDomain **out_domain)
{
    if (!runtime) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    require_thread_success(pthread_mutex_lock(&domains_lock));
    ProcessesDomain *domain = domains;
    while (domain && domain->runtime != runtime) {
        domain = domain->next;
    }
    require_thread_success(pthread_mutex_unlock(&domains_lock));
    if (!domain) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    processes_domain_lock(domain);
    *out_domain = domain;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus initialize_domain_locks(ProcessesDomain *domain)
{
    if (pthread_mutex_init(&domain->lock, NULL) != 0) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    if (pthread_mutex_init(&domain->notifications, NULL) == 0) {
        if (pthread_cond_init(&domain->runnable, NULL) == 0) {
            return RUNTIME_STATUS_OK;
        }
        require_thread_success(pthread_mutex_destroy(&domain->notifications));
    }
    require_thread_success(pthread_mutex_destroy(&domain->lock));
    return RUNTIME_STATUS_INTERNAL_ERROR;
}

RuntimeStatus processes_domain_start(RuntimeContext *runtime)
{
    SynchronizationDomain *synchronization = synchronization_get_domain(runtime);
    if (!synchronization) {
        return RUNTIME_STATUS_MISSING_DEPENDENCY;
    }
    ProcessesDomain *domain = calloc(1, sizeof(*domain));
    if (!domain) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    RuntimeStatus status = initialize_domain_locks(domain);
    if (status != RUNTIME_STATUS_OK) {
        free(domain);
        return status;
    }
    domain->runtime = runtime;
    domain->synchronization = synchronization;
    domain->next_client_id = GUEST_CLIENT_ID_BASE;
    domain->next_handle = GUEST_HANDLE_BASE;
    require_thread_success(pthread_mutex_lock(&domains_lock));
    domain->next = domains;
    domains = domain;
    require_thread_success(pthread_mutex_unlock(&domains_lock));
    return RUNTIME_STATUS_OK;
}

static void run_exit_cleanup(GuestExitCleanup *cleanup)
{
    while (cleanup) {
        GuestExitCleanup *next = cleanup->next;
        cleanup->run(cleanup->data);
        free(cleanup);
        cleanup = next;
    }
}

static void stop_process(GuestProcess *process)
{
    GuestThread *thread = process->threads;
    while (thread) {
        GuestThread *next = thread->next;
        server_object_release(thread->waitable);
        thread = next;
    }
    run_exit_cleanup(process->exit_cleanup);
    processes_destroy_handles(process->handles);
    server_object_release(process->waitable);
}

void processes_domain_stop(RuntimeContext *runtime)
{
    require_thread_success(pthread_mutex_lock(&domains_lock));
    ProcessesDomain **link = &domains;
    while (*link && (*link)->runtime != runtime) {
        link = &(*link)->next;
    }
    ProcessesDomain *domain = *link;
    if (domain) {
        *link = domain->next;
    }
    require_thread_success(pthread_mutex_unlock(&domains_lock));
    if (!domain) {
        return;
    }
    while (domain->processes) {
        GuestProcess *process = domain->processes;
        domain->processes = process->next;
        stop_process(process);
    }
    require_thread_success(pthread_cond_destroy(&domain->runnable));
    require_thread_success(pthread_mutex_destroy(&domain->notifications));
    require_thread_success(pthread_mutex_destroy(&domain->lock));
    free(domain);
}

RuntimeStatus processes_allocate_client_id_locked(ProcessesDomain *domain, uint32_t *out_id)
{
    if (domain->next_client_id > UINT32_MAX - GUEST_CLIENT_ID_STEP) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    domain->next_client_id += GUEST_CLIENT_ID_STEP;
    *out_id = domain->next_client_id;
    return RUNTIME_STATUS_OK;
}

uint32_t processes_current_process_id(const GuestClientId *active_teb, uint32_t root_process_id)
{
    return active_teb && active_teb->process_id ? active_teb->process_id : root_process_id;
}

uint32_t processes_guest_process_id(const GuestProcess *process)
{
    return process ? process->record.process_id : 0;
}

uint32_t processes_guest_memory_pid(const GuestProcess *process)
{
    return process && process->record.parent_process_id ? process->record.process_id : 0;
}

GuestProcess *processes_find_process_locked(const ProcessesDomain *domain, uint32_t process_id)
{
    for (GuestProcess *process = domain->processes; process; process = process->next) {
        if (process->record.process_id == process_id && !process->publishing) {
            return process;
        }
    }
    return NULL;
}

GuestProcess *processes_find_caller_locked(const ProcessesDomain *domain, uint32_t caller_id)
{
    uint32_t process_id = caller_id ? caller_id : domain->root_process_id;
    return processes_find_process_locked(domain, process_id);
}

GuestProcess *processes_find_process_record_locked(const ProcessesDomain *domain, uint32_t process_id)
{
    GuestProcess *process = processes_find_process_locked(domain, process_id);
    if (process) {
        return process;
    }
    for (GuestProcess *owner = domain->processes; owner; owner = owner->next) {
        for (GuestHandleEntry *entry = owner->handles.entries; entry; entry = entry->next) {
            if (entry->kind == GUEST_HANDLE_PROCESS) {
                process = entry->record;
                if (process->record.process_id == process_id && !process->publishing) {
                    return process;
                }
            }
        }
    }
    return NULL;
}

bool processes_process_accepts_handles(const GuestProcess *process)
{
    return process && process->handles.objects && !process->finalizing;
}

bool processes_exit_ready(void *state, const SynchronizationThread *thread)
{
    (void)thread;
    return ((GuestExitState *)state)->signaled;
}

bool processes_exit_consume(void *state, SynchronizationThread *thread)
{
    (void)state;
    (void)thread;
    return false;
}

static void signal_exit(void *state, void *argument)
{
    (void)argument;
    ((GuestExitState *)state)->signaled = true;
}

void processes_signal_exit(ServerObject *object)
{
    if (synchronization_wait_queue_update(synchronization_wait_queue(object), signal_exit, NULL) != RUNTIME_STATUS_OK) {
        abort();
    }
}

static void destroy_process(void *state)
{
    free(state);
}

static const WaitableOps process_wait_operations = {
    .is_ready = processes_exit_ready,
    .consume = processes_exit_consume,
    .destroy = destroy_process
};

static RuntimeStatus select_execution_mode(GuestMachine machine, GuestExecutionMode *out_mode)
{
    switch (machine) {
    case GUEST_MACHINE_X86:
        *out_mode = GUEST_EXECUTION_WOW64_X86;
        return RUNTIME_STATUS_OK;
    case GUEST_MACHINE_X64:
    case GUEST_MACHINE_ARM64EC:
        *out_mode = GUEST_EXECUTION_ARM64EC_X64;
        return RUNTIME_STATUS_OK;
    case GUEST_MACHINE_ARM64:
        *out_mode = GUEST_EXECUTION_NATIVE_ARM64;
        return RUNTIME_STATUS_OK;
    default:
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
}

RuntimeStatus processes_guest_pe_execution_mode(GuestMachine machine, uint16_t optional_header_magic,
                                                GuestExecutionMode *out_mode)
{
    if (!out_mode)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GuestExecutionMode mode;
    RuntimeStatus status = select_execution_mode(machine, &mode);
    if (status != RUNTIME_STATUS_OK)
        return status;
    const uint16_t expected_magic = mode == GUEST_EXECUTION_WOW64_X86 ? GUEST_PE32_MAGIC : GUEST_PE32_PLUS_MAGIC;
    if (optional_header_magic != expected_magic)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    *out_mode = mode;
    return RUNTIME_STATUS_OK;
}

GuestExecutionMode processes_guest_execution_mode(const GuestProcess *process)
{
    return process->record.execution_mode;
}

RuntimeStatus processes_get_start_time(int64_t *out_time)
{
    const int64_t epoch_offset = INT64_C(116444736000000000);
    const int64_t ticks_per_second = INT64_C(10000000);
    const int nanoseconds_per_tick = 100;
    struct timespec time;
    if (clock_gettime(CLOCK_REALTIME, &time) != 0)
        return RUNTIME_STATUS_IO_ERROR;
    *out_time = epoch_offset + (int64_t)time.tv_sec * ticks_per_second + time.tv_nsec / nanoseconds_per_tick;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus allocate_process(ProcessesDomain *domain, uint32_t parent_id, const GuestProcessCreateInfo *info,
                                      GuestProcess **out_process)
{
    GuestExecutionMode execution_mode;
    RuntimeStatus status = select_execution_mode(info->image_machine, &execution_mode);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    int64_t start_time;
    status = processes_get_start_time(&start_time);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GuestProcess *process = calloc(1, sizeof(*process) + info->image_name_bytes);
    if (!process) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    process->record = (GuestProcessRecord){
        .parent_process_id = parent_id,
        .exit_code = GUEST_STILL_ACTIVE,
        .wow64_address_limit = execution_mode == GUEST_EXECUTION_WOW64_X86 ?
            (info->wow64_address_limit ? info->wow64_address_limit : MEMORY_WIDE_BASE) : 0,
        .image_machine = info->image_machine,
        .execution_mode = execution_mode,
        .phase = GUEST_PROCESS_CREATED,
        .environment = info->environment
    };
    process->runtime = domain->runtime;
    process->start_time = start_time;
    process->image_name_bytes = info->image_name_bytes;
    if (info->image_name_bytes)
        memcpy(process->image_name, info->image_name, info->image_name_bytes);
    process->publishing = true;
    status = processes_allocate_client_id_locked(domain, &process->record.process_id);
    if (status == RUNTIME_STATUS_OK) {
        status = handle_table_create(&process->handles.objects);
    }
    if (status == RUNTIME_STATUS_OK) {
        status = synchronization_waitable_create(domain->synchronization, &process_wait_operations,
                                                  &process->wait_state, &process->waitable);
    }
    if (status != RUNTIME_STATUS_OK) {
        handle_table_destroy(process->handles.objects);
        free(process);
        return status;
    }
    *out_process = process;
    return RUNTIME_STATUS_OK;
}

static void unlink_process_locked(ProcessesDomain *domain, GuestProcess *process)
{
    GuestProcess **link = &domain->processes;
    while (*link != process) {
        link = &(*link)->next;
    }
    *link = process->next;
    process->next = NULL;
    if (domain->root_process_id == process->record.process_id) {
        domain->root_process_id = 0;
    }
}

static RuntimeStatus notify_process(ProcessesDomain *domain, GuestProcess *process, bool created)
{
    require_thread_success(pthread_mutex_lock(&domain->notifications));
    RuntimeStatus status = created ? runtime_notify_process_created(domain->runtime, process) :
                                     runtime_notify_process_exited(domain->runtime, process);
    require_thread_success(pthread_mutex_unlock(&domain->notifications));
    return status;
}

static RuntimeStatus prepare_process_locked(ProcessesDomain *domain, uint32_t parent_id,
                                            const GuestProcessCreateInfo *info, GuestObjectHandle *out_process,
                                            GuestProcess **out_identity)
{
    GuestProcess *parent = NULL;
    if (parent_id) {
        parent = processes_find_process_locked(domain, parent_id);
        if (!parent || parent->record.phase >= GUEST_PROCESS_EXITING) {
            return RUNTIME_STATUS_NOT_FOUND;
        }
    }

    GuestProcess *process;
    RuntimeStatus status = allocate_process(domain, parent_id, info, &process);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    GuestMemoryContext *memory = NULL;
    if (parent) {
        status = memory_context_create_for_pid(domain->runtime, process, process->record.process_id,
                                               process->record.wow64_address_limit, &memory);
    }
    if (status == RUNTIME_STATUS_OK) {
        process->record.memory_context_id = memory ? memory_context_id(memory) : 0;
        status = processes_allocate_handle_locked(domain, parent ? parent : process, process->waitable,
                                                  GUEST_HANDLE_PROCESS, process, info->access, false,
                                                  &out_process->handle);
    }
    if (status != RUNTIME_STATUS_OK) {
        if (memory && memory_context_destroy(domain->runtime, process) != RUNTIME_STATUS_OK) {
            abort();
        }
        stop_process(process);
        return status;
    }
    process->next = domain->processes;
    domain->processes = process;
    if (!parent) {
        domain->root_process_id = process->record.process_id;
    }
    out_process->id = process->record.process_id;
    *out_identity = process;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus processes_guest_process_create(RuntimeContext *runtime, uint32_t parent_id,
                                             const GuestProcessCreateInfo *info, GuestObjectHandle *out_process)
{
    if (!info || !out_process || info->wow64_address_limit > MEMORY_WIDE_BASE ||
        (info->image_name_bytes && !info->image_name) || info->image_name_bytes % sizeof(*info->image_name)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    *out_process = (GuestObjectHandle){0};
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (!parent_id) {
        parent_id = domain->root_process_id;
    }
    GuestProcess *process;
    status = prepare_process_locked(domain, parent_id, info, out_process, &process);
    processes_domain_unlock(domain);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }

    status = notify_process(domain, process, true);
    processes_domain_lock(domain);
    if (status == RUNTIME_STATUS_OK) {
        process->publishing = false;
    } else {
        GuestProcess *parent = parent_id ? processes_find_process_locked(domain, parent_id) : NULL;
        if (parent && processes_process_accepts_handles(parent) &&
            processes_close_handle_locked(&parent->handles, out_process->handle) != RUNTIME_STATUS_OK) {
            abort();
        }
        if (parent_id && memory_context_destroy(runtime, process) != RUNTIME_STATUS_OK) {
            abort();
        }
        unlink_process_locked(domain, process);
        stop_process(process);
        *out_process = (GuestObjectHandle){0};
    }
    processes_domain_unlock(domain);
    return status;
}

static RuntimeStatus visit_process(const GuestProcess *process, const GuestProcessCensusVisitor *visitor,
                                   void *context)
{
    GuestProcessCensusEntry entry = {
        .process_id = process->record.process_id, .parent_process_id = process->record.parent_process_id,
        .start_time = process->start_time, .image_name = process->image_name,
        .image_name_bytes = process->image_name_bytes
    };
    for (const GuestHandleEntry *handle = process->handles.entries; handle; handle = handle->next)
        ++entry.handle_count;
    for (const GuestThread *thread = process->threads; thread; thread = thread->next)
        if (!thread->is_system && !thread->record.exited)
            ++entry.thread_count;

    RuntimeStatus status = visitor->process(context, &entry);
    if (status != RUNTIME_STATUS_OK)
        return status;
    for (const GuestThread *thread = process->threads; thread; thread = thread->next)
        if (!thread->is_system && !thread->record.exited)
            visitor->thread(context, &thread->record);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus processes_guest_visit_census(RuntimeContext *runtime, const GuestProcessCensusVisitor *visitor,
                                           void *context)
{
    if (!visitor || !visitor->process || !visitor->thread)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK)
        return status;
    for (const GuestProcess *process = domain->processes; process && status == RUNTIME_STATUS_OK;
         process = process->next)
        if (!process->publishing && process->record.live_threads)
            status = visit_process(process, visitor, context);
    processes_domain_unlock(domain);
    return status;
}

void processes_finalize_locked(ProcessesDomain *domain, GuestProcess *process)
{
    if (process->finalizing || process->record.phase == GUEST_PROCESS_EXITED || process->record.live_threads) {
        return;
    }
    if (process->record.phase < GUEST_PROCESS_EXITING) {
        process->record.exit_code = process->last_thread_exit_code;
        process->record.phase = GUEST_PROCESS_EXITING;
    }
    process->finalizing = true;
    GuestHandleTable handles = process->handles;
    GuestExitCleanup *cleanup = process->exit_cleanup;
    process->handles = (GuestHandleTable){0};
    process->exit_cleanup = NULL;
    processes_domain_unlock(domain);

    run_exit_cleanup(cleanup);
    if (notify_process(domain, process, false) != RUNTIME_STATUS_OK) {
        abort();
    }
    processes_destroy_handles(handles);

    processes_domain_lock(domain);
    process->record.memory_context_id = 0;
    process->record.phase = GUEST_PROCESS_EXITED;
    unlink_process_locked(domain, process);
    processes_signal_exit(process->waitable);
    server_object_release(process->waitable);
}

RuntimeStatus processes_guest_publish_bootstrap(RuntimeContext *runtime, GuestClientId client_id,
                                               const GuestProcessEnvironment *process_environment,
                                               const GuestThreadEnvironment *thread_environment,
                                               uint64_t entry_point)
{
    if (!process_environment || !process_environment->native_peb || !thread_environment ||
        !thread_environment->native_teb || !entry_point)
        return RUNTIME_STATUS_INVALID_ARGUMENT;

    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK)
        return status;

    GuestThread *thread = processes_find_thread_locked(domain, client_id.thread_id);
    GuestProcess *process = processes_find_process_locked(domain, client_id.process_id);
    if (!process || !thread || thread->process != process)
        status = RUNTIME_STATUS_NOT_FOUND;
    else if (process->record.phase != GUEST_PROCESS_CREATED || process->record.live_threads != 1 ||
             thread->record.exited || thread->record.termination_requested)
        status = RUNTIME_STATUS_PERMISSION_DENIED;
    else if (process->record.execution_mode == GUEST_EXECUTION_WOW64_X86 &&
             (!process_environment->wow64_peb || !thread_environment->wow64_teb ||
              !thread_environment->wow64_cpu_reserved || entry_point >= process->record.wow64_address_limit ||
              process_environment->wow64_peb >= process->record.wow64_address_limit ||
              thread_environment->wow64_teb >= process->record.wow64_address_limit))
        status = RUNTIME_STATUS_INVALID_ARGUMENT;
    else if (process->record.execution_mode != GUEST_EXECUTION_WOW64_X86 &&
             (process_environment->wow64_peb || thread_environment->wow64_teb || thread_environment->wow64_cpu_reserved))
        status = RUNTIME_STATUS_INVALID_ARGUMENT;
    else {
        process->record.environment = *process_environment;
        thread->record.environment = *thread_environment;
        thread->record.entry_point = entry_point;
    }

    processes_domain_unlock(domain);
    return status;
}

RuntimeStatus processes_guest_process_arm(RuntimeContext *runtime, uint32_t process_id)
{
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    GuestProcess *process = processes_find_process_locked(domain, process_id);
    if (!process) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        process->armed = true;
        if (process->record.phase == GUEST_PROCESS_CREATED) {
            process->record.phase = GUEST_PROCESS_ARMED;
        }
        processes_finalize_locked(domain, process);
    }
    processes_domain_unlock(domain);
    return status;
}

RuntimeStatus processes_guest_process_destroy_failed(RuntimeContext *runtime, uint32_t process_id,
                                                     uint32_t exit_code)
{
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    GuestProcess *process = processes_find_process_locked(domain, process_id);
    if (!process) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (process->armed || process->record.live_threads || process->finalizing) {
        status = RUNTIME_STATUS_BUSY;
    } else {
        process->record.phase = GUEST_PROCESS_EXITING;
        process->record.exit_code = exit_code;
        processes_finalize_locked(domain, process);
    }
    processes_domain_unlock(domain);
    return status;
}

RuntimeStatus processes_guest_process_queue_exited_thread(RuntimeContext *runtime, uint32_t process_id,
                                                          void (*cleanup)(void *), void *data)
{
    if (!cleanup || !data) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    GuestProcess *process = processes_find_process_locked(domain, process_id);
    if (!process || process->finalizing) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        GuestExitCleanup *entry = malloc(sizeof(*entry));
        if (!entry) {
            status = RUNTIME_STATUS_OUT_OF_MEMORY;
        } else {
            *entry = (GuestExitCleanup){.next = process->exit_cleanup, .run = cleanup, .data = data};
            process->exit_cleanup = entry;
        }
    }
    processes_domain_unlock(domain);
    return status;
}

RuntimeStatus processes_guest_process_is_exiting(RuntimeContext *runtime, uint32_t process_id,
                                                 bool *out_exiting, uint32_t *out_exit_code)
{
    if (!out_exiting) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    GuestProcess *process = processes_find_process_record_locked(domain, process_id);
    if (!process) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        *out_exiting = process->record.phase >= GUEST_PROCESS_EXITING;
        if (out_exit_code) {
            *out_exit_code = process->record.exit_code;
        }
    }
    processes_domain_unlock(domain);
    return status;
}

static void request_process_exit_locked(ProcessesDomain *domain, GuestProcess *process,
                                        uint32_t excluded_thread_id, uint32_t exit_code, bool replace_exit_code)
{
    if (process->finalizing || process->record.phase == GUEST_PROCESS_EXITED) {
        return;
    }
    if (replace_exit_code || process->record.phase < GUEST_PROCESS_EXITING) {
        process->record.phase = GUEST_PROCESS_EXITING;
        process->record.exit_code = exit_code;
    }
    for (GuestThread *thread = process->threads; thread; thread = thread->next) {
        if (thread->record.client_id.thread_id != excluded_thread_id) {
            processes_thread_request_exit_locked(thread, process->record.exit_code);
        }
    }
    processes_wake_gate_locked(domain);
}

static RuntimeStatus request_process_exit(RuntimeContext *runtime, uint32_t process_id,
                                          uint32_t excluded_thread_id, uint32_t exit_code, bool replace_exit_code)
{
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    GuestProcess *process = processes_find_process_locked(domain, process_id);
    if (!process) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        request_process_exit_locked(domain, process, excluded_thread_id, exit_code, replace_exit_code);
        if (process->armed) {
            processes_finalize_locked(domain, process);
        }
    }
    processes_domain_unlock(domain);
    return status;
}

RuntimeStatus processes_guest_process_begin_exit(RuntimeContext *runtime, uint32_t process_id,
                                                 uint32_t excluded_thread_id, uint32_t exit_code)
{
    return request_process_exit(runtime, process_id, excluded_thread_id, exit_code, true);
}

RuntimeStatus processes_guest_process_terminate_others(RuntimeContext *runtime, uint32_t process_id,
                                                       uint32_t excluded_thread_id, uint32_t exit_code)
{
    return request_process_exit(runtime, process_id, excluded_thread_id, exit_code, false);
}

RuntimeStatus processes_guest_process_terminate_handle(RuntimeContext *runtime, uint32_t caller_id,
                                                       ServerHandle handle, uint32_t exit_code)
{
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    GuestProcess *process;
    status = processes_resolve_process_locked(processes_find_caller_locked(domain, caller_id), handle,
                                              GUEST_PROCESS_TERMINATE_ACCESS, &process);
    if (status == RUNTIME_STATUS_OK) {
        request_process_exit_locked(domain, process, 0, exit_code, true);
        processes_finalize_locked(domain, process);
    }
    processes_domain_unlock(domain);
    return status;
}

RuntimeStatus processes_guest_process_query(RuntimeContext *runtime, uint32_t caller_id,
                                            ServerHandle handle, GuestProcessRecord *out_record)
{
    if (!out_record) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    GuestProcess *process;
    status = processes_resolve_process_locked(processes_find_caller_locked(domain, caller_id), handle,
                                              GUEST_PROCESS_QUERY_LIMITED_ACCESS, &process);
    if (status == RUNTIME_STATUS_OK) {
        *out_record = process->record;
    }
    processes_domain_unlock(domain);
    return status;
}

RuntimeStatus processes_guest_process_open(RuntimeContext *runtime, uint32_t caller_id,
                                           uint32_t process_id, uint32_t access, ServerHandle *out_handle)
{
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    GuestProcess *caller = processes_find_caller_locked(domain, caller_id);
    GuestProcess *process = processes_find_process_record_locked(domain, process_id);
    status = process ? processes_allocate_handle_locked(domain, caller, process->waitable, GUEST_HANDLE_PROCESS,
                                                        process, access, false, out_handle) : RUNTIME_STATUS_NOT_FOUND;
    processes_domain_unlock(domain);
    return status;
}

RuntimeStatus processes_guest_process_reference(RuntimeContext *runtime, uint32_t caller_id, ServerHandle handle,
                                                GuestProcess **out_process, ServerObject **out_reference)
{
    if (!out_process || !out_reference) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    GuestProcess *process;
    status = processes_resolve_process_locked(processes_find_caller_locked(domain, caller_id), handle,
                                              GUEST_PROCESS_QUERY_LIMITED_ACCESS, &process);
    if (status == RUNTIME_STATUS_OK) {
        status = server_object_retain(process->waitable);
        if (status == RUNTIME_STATUS_OK) {
            *out_process = process;
            *out_reference = process->waitable;
        }
    }
    processes_domain_unlock(domain);
    return status;
}
