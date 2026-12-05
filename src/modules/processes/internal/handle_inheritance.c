#include "processes_internal.h"

#include <stdlib.h>

enum {
    GUEST_HANDLE_STEP = 4,
    GUEST_STANDARD_READ_ACCESS = 0x00020000,
    GUEST_OBJECT_ALL_ACCESS = 0x001fffff,
    GUEST_MAXIMUM_ALLOWED_ACCESS = 0x02000000,
    GUEST_PROCESS_VM_OPERATION_ACCESS = 0x0008,
    GUEST_PROCESS_VM_READ_ACCESS = 0x0010,
    GUEST_PROCESS_VM_WRITE_ACCESS = 0x0020,
    GUEST_PROCESS_CREATE_PROCESS_ACCESS = 0x0080,
    GUEST_PROCESS_SET_QUOTA_ACCESS = 0x0100,
    GUEST_PROCESS_SET_INFORMATION_ACCESS = 0x0200,
    GUEST_PROCESS_SUSPEND_RESUME_ACCESS = 0x0800,
    GUEST_PROCESS_SET_LIMITED_INFORMATION_ACCESS = 0x2000,
    GUEST_THREAD_ALERT_ACCESS = 0x0004,
    GUEST_THREAD_GET_CONTEXT_ACCESS = 0x0008,
    GUEST_THREAD_SET_CONTEXT_ACCESS = 0x0010,
    GUEST_THREAD_SET_INFORMATION_ACCESS = 0x0020,
    GUEST_THREAD_SET_LIMITED_INFORMATION_ACCESS = 0x0400,
    GUEST_THREAD_RESUME_ACCESS = 0x1000
};

static const uint32_t guest_generic_read = UINT32_C(0x80000000);
static const uint32_t guest_generic_write = UINT32_C(0x40000000);
static const uint32_t guest_generic_execute = UINT32_C(0x20000000);
static const uint32_t guest_generic_all = UINT32_C(0x10000000);

static bool has_access(uint32_t access, uint32_t required)
{
    return (access & required) == required;
}

static uint32_t map_generic_access(uint32_t access, uint32_t read, uint32_t write, uint32_t execute)
{
    if (access & guest_generic_read) {
        access |= read | GUEST_STANDARD_READ_ACCESS;
    }
    if (access & guest_generic_write) {
        access |= write | GUEST_STANDARD_READ_ACCESS;
    }
    if (access & guest_generic_execute) {
        access |= execute | GUEST_STANDARD_READ_ACCESS | GUEST_SYNCHRONIZE_ACCESS;
    }
    if (access & (guest_generic_all | GUEST_MAXIMUM_ALLOWED_ACCESS)) {
        access |= GUEST_OBJECT_ALL_ACCESS;
    }
    return access & ~(guest_generic_read | guest_generic_write | guest_generic_execute |
                      guest_generic_all | GUEST_MAXIMUM_ALLOWED_ACCESS);
}

static uint32_t normalize_process_access(uint32_t access)
{
    access = map_generic_access(access, GUEST_PROCESS_QUERY_ACCESS | GUEST_PROCESS_VM_READ_ACCESS,
                               GUEST_PROCESS_SUSPEND_RESUME_ACCESS | GUEST_PROCESS_SET_INFORMATION_ACCESS |
                               GUEST_PROCESS_SET_QUOTA_ACCESS | GUEST_PROCESS_CREATE_PROCESS_ACCESS |
                               GUEST_PROCESS_DUPLICATE_ACCESS | GUEST_PROCESS_VM_WRITE_ACCESS |
                               GUEST_PROCESS_VM_OPERATION_ACCESS | GUEST_PROCESS_CREATE_THREAD_ACCESS,
                               GUEST_PROCESS_TERMINATE_ACCESS | GUEST_PROCESS_QUERY_LIMITED_ACCESS);
    if ((access & GUEST_PROCESS_QUERY_ACCESS) ||
        has_access(access, GUEST_PROCESS_VM_WRITE_ACCESS | GUEST_PROCESS_VM_OPERATION_ACCESS)) {
        access |= GUEST_PROCESS_QUERY_LIMITED_ACCESS;
    }
    if (access & GUEST_PROCESS_SET_INFORMATION_ACCESS) {
        access |= GUEST_PROCESS_SET_LIMITED_INFORMATION_ACCESS;
    }
    return access;
}

static uint32_t normalize_thread_access(uint32_t access)
{
    access = map_generic_access(access, GUEST_THREAD_GET_CONTEXT_ACCESS | GUEST_THREAD_QUERY_ACCESS,
                               GUEST_THREAD_SET_LIMITED_INFORMATION_ACCESS | GUEST_THREAD_SET_INFORMATION_ACCESS |
                               GUEST_THREAD_SET_CONTEXT_ACCESS | GUEST_THREAD_ALERT_ACCESS |
                               GUEST_THREAD_SUSPEND_RESUME_ACCESS | GUEST_THREAD_TERMINATE_ACCESS,
                               GUEST_THREAD_RESUME_ACCESS | GUEST_THREAD_QUERY_LIMITED_ACCESS);
    if (access & GUEST_THREAD_QUERY_ACCESS) {
        access |= GUEST_THREAD_QUERY_LIMITED_ACCESS;
    }
    if (access & GUEST_THREAD_SET_INFORMATION_ACCESS) {
        access |= GUEST_THREAD_SET_LIMITED_INFORMATION_ACCESS;
    }
    return access;
}

static uint32_t normalize_access(GuestHandleKind kind, uint32_t access)
{
    switch (kind) {
    case GUEST_HANDLE_PROCESS:
        return normalize_process_access(access);
    case GUEST_HANDLE_THREAD:
        return normalize_thread_access(access);
    default:
        return access;
    }
}

GuestHandleEntry *processes_find_handle_locked(const GuestHandleTable *table, ServerHandle handle)
{
    for (GuestHandleEntry *entry = table->entries; entry; entry = entry->next) {
        if (entry->guest_handle == handle) {
            return entry;
        }
    }
    return NULL;
}

static RuntimeStatus insert_handle(GuestHandleTable *table, ServerObject *object, const GuestHandleEntry *value)
{
    GuestHandleEntry *entry = malloc(sizeof(*entry));
    if (!entry) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    *entry = *value;
    RuntimeStatus status = handle_table_allocate(table->objects, object, &entry->core_handle);
    if (status != RUNTIME_STATUS_OK) {
        free(entry);
        return status;
    }
    entry->next = table->entries;
    table->entries = entry;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus processes_allocate_handle_locked(ProcessesDomain *domain, GuestProcess *owner,
                                               ServerObject *object, GuestHandleKind kind, void *record,
                                               uint32_t access, bool inheritable, ServerHandle *out_handle)
{
    if (!object || !out_handle) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (!processes_process_accepts_handles(owner)) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    if (domain->next_handle > UINT32_MAX - GUEST_HANDLE_STEP) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    GuestHandleEntry value = {
        .guest_handle = domain->next_handle + GUEST_HANDLE_STEP,
        .access = normalize_access(kind, access),
        .inheritable = inheritable,
        .kind = kind,
        .record = record
    };
    RuntimeStatus status = insert_handle(&owner->handles, object, &value);
    if (status == RUNTIME_STATUS_OK) {
        domain->next_handle = value.guest_handle;
        *out_handle = value.guest_handle;
    }
    return status;
}

static RuntimeStatus close_entry(GuestHandleTable *table, GuestHandleEntry **link)
{
    GuestHandleEntry *entry = *link;
    *link = entry->next;
    RuntimeStatus status = handle_table_close(table->objects, entry->core_handle);
    free(entry);
    return status;
}

RuntimeStatus processes_close_handle_locked(GuestHandleTable *table, ServerHandle handle)
{
    GuestHandleEntry **link = &table->entries;
    while (*link && (*link)->guest_handle != handle) {
        link = &(*link)->next;
    }
    return *link ? close_entry(table, link) : RUNTIME_STATUS_NOT_FOUND;
}

void processes_destroy_handles(GuestHandleTable table)
{
    while (table.entries) {
        GuestHandleEntry *entry = table.entries;
        table.entries = entry->next;
        free(entry);
    }
    handle_table_destroy(table.objects);
}

static RuntimeStatus resolve_entry(GuestProcess *caller, ServerHandle handle, uint32_t access,
                                   GuestHandleEntry **out_entry)
{
    if (!processes_process_accepts_handles(caller)) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    GuestHandleEntry *entry = processes_find_handle_locked(&caller->handles, handle);
    if (!entry) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    if (!has_access(entry->access, access)) {
        return RUNTIME_STATUS_PERMISSION_DENIED;
    }
    *out_entry = entry;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus processes_resolve_process_locked(GuestProcess *caller, ServerHandle handle, uint32_t access,
                                               GuestProcess **out_process)
{
    if (handle == GUEST_CURRENT_PROCESS_HANDLE && processes_process_accepts_handles(caller)) {
        *out_process = caller;
        return RUNTIME_STATUS_OK;
    }
    GuestHandleEntry *entry;
    RuntimeStatus status = resolve_entry(caller, handle, access, &entry);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (entry->kind != GUEST_HANDLE_PROCESS) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    GuestProcess *process = entry->record;
    if (process->publishing) {
        return RUNTIME_STATUS_BUSY;
    }
    *out_process = process;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus processes_resolve_thread_locked(ProcessesDomain *domain, GuestProcess *caller, ServerHandle handle,
                                              uint32_t calling_thread_id, uint32_t access, GuestThread **out_thread)
{
    if (handle == GUEST_CURRENT_THREAD_HANDLE) {
        GuestThread *thread = processes_find_thread_locked(domain, calling_thread_id);
        if (!thread || thread->process != caller) {
            return RUNTIME_STATUS_NOT_FOUND;
        }
        *out_thread = thread;
        return RUNTIME_STATUS_OK;
    }
    GuestHandleEntry *entry;
    RuntimeStatus status = resolve_entry(caller, handle, access, &entry);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (entry->kind != GUEST_HANDLE_THREAD) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    *out_thread = entry->record;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus inherit_entry(const GuestProcess *parent, GuestProcess *child, const GuestHandleEntry *entry)
{
    if (processes_find_handle_locked(&child->handles, entry->guest_handle)) {
        return RUNTIME_STATUS_OK;
    }
    ServerObject *object;
    RuntimeStatus status = handle_table_lookup(parent->handles.objects, entry->core_handle,
                                               SERVER_OBJECT_TYPE_ANY, &object);
    if (status == RUNTIME_STATUS_OK) {
        status = insert_handle(&child->handles, object, entry);
        server_object_release(object);
    }
    return status;
}

static bool is_pseudo_handle(ServerHandle handle)
{
    return handle == GUEST_CURRENT_PROCESS_HANDLE || handle == GUEST_CURRENT_THREAD_HANDLE;
}

static RuntimeStatus inherit_list(const GuestProcess *parent, GuestProcess *child, const ServerHandle *handles,
                                  size_t handle_count, bool required)
{
    for (size_t index = 0; index < handle_count; ++index) {
        ServerHandle handle = handles[index];
        if (handle == SERVER_HANDLE_INVALID || is_pseudo_handle(handle)) {
            continue;
        }
        const GuestHandleEntry *entry = processes_find_handle_locked(&parent->handles, handle);
        if (!entry) {
            if (required && !processes_find_handle_locked(&child->handles, handle)) {
                return RUNTIME_STATUS_NOT_FOUND;
            }
            continue;
        }
        RuntimeStatus status = inherit_entry(parent, child, entry);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus inherit_marked(const GuestProcess *parent, GuestProcess *child)
{
    for (const GuestHandleEntry *entry = parent->handles.entries; entry; entry = entry->next) {
        if (entry->inheritable) {
            RuntimeStatus status = inherit_entry(parent, child, entry);
            if (status != RUNTIME_STATUS_OK) {
                return status;
            }
        }
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus inherit_handles_locked(const GuestProcess *parent, GuestProcess *child,
                                            const GuestInheritedHandles *info)
{
    GuestHandleEntry *first_existing = child->handles.entries;
    RuntimeStatus status = info->handle_count ?
        inherit_list(parent, child, info->handles, info->handle_count, true) : inherit_marked(parent, child);
    if (status == RUNTIME_STATUS_OK) {
        status = inherit_list(parent, child, info->standard_handles, info->standard_handle_count, false);
    }
    if (status != RUNTIME_STATUS_OK) {
        while (child->handles.entries != first_existing) {
            if (close_entry(&child->handles, &child->handles.entries) != RUNTIME_STATUS_OK) {
                abort();
            }
        }
    }
    return status;
}

RuntimeStatus processes_guest_process_inherit_handles(RuntimeContext *runtime, uint32_t parent_id,
                                                      uint32_t child_id, const GuestInheritedHandles *info)
{
    if (!info || (info->handle_count && !info->handles) ||
        (info->standard_handle_count && !info->standard_handles)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    GuestProcess *parent = processes_find_caller_locked(domain, parent_id);
    GuestProcess *child = processes_find_process_locked(domain, child_id);
    if (!processes_process_accepts_handles(parent) || !child) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (child->record.parent_process_id != parent->record.process_id) {
        status = RUNTIME_STATUS_PERMISSION_DENIED;
    } else if (child->record.phase != GUEST_PROCESS_CREATED) {
        status = RUNTIME_STATUS_BUSY;
    } else if (info->process_flags & GUEST_PROCESS_INHERIT_HANDLES) {
        status = inherit_handles_locked(parent, child, info);
    }
    processes_domain_unlock(domain);
    return status;
}

RuntimeStatus processes_handle_allocate(RuntimeContext *runtime, uint32_t process_id, ServerObject *object,
                                        uint32_t access, bool inheritable, ServerHandle *out_handle)
{
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status == RUNTIME_STATUS_OK) {
        GuestProcess *owner = processes_find_caller_locked(domain, process_id);
        status = processes_allocate_handle_locked(domain, owner, object, GUEST_HANDLE_OBJECT,
                                                  NULL, access, inheritable, out_handle);
        processes_domain_unlock(domain);
    }
    return status;
}

RuntimeStatus processes_guest_thread_handle_info(RuntimeContext *runtime, uint32_t process_id, ServerHandle handle,
                                                 uint32_t calling_thread_id, GuestThreadHandleInfo *out_info)
{
    if (!out_info)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GuestProcess *caller = processes_find_caller_locked(domain, process_id);
    GuestThread *thread;
    status = processes_resolve_thread_locked(domain, caller, handle, calling_thread_id, 0, &thread);
    if (status == RUNTIME_STATUS_OK) {
        *out_info = (GuestThreadHandleInfo){
            .access = handle == GUEST_CURRENT_THREAD_HANDLE ? GUEST_THREAD_ALL_ACCESS :
                      processes_find_handle_locked(&caller->handles, handle)->access,
            .reference_count = server_object_reference_count(thread->waitable)
        };
        for (const GuestProcess *process = domain->processes; process; process = process->next)
            for (const GuestHandleEntry *entry = process->handles.entries; entry; entry = entry->next)
                out_info->handle_count += entry->kind == GUEST_HANDLE_THREAD && entry->record == thread;
    }
    processes_domain_unlock(domain);
    return status;
}

RuntimeStatus processes_handle_lookup(RuntimeContext *runtime, uint32_t process_id, ServerHandle handle,
                                      uint32_t required_access, ServerObject **out_object)
{
    if (!out_object) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    GuestProcess *owner = processes_find_caller_locked(domain, process_id);
    GuestHandleEntry *entry;
    status = resolve_entry(owner, handle, required_access, &entry);
    if (status == RUNTIME_STATUS_OK) {
        status = handle_table_lookup(owner->handles.objects, entry->core_handle, SERVER_OBJECT_TYPE_ANY, out_object);
    }
    processes_domain_unlock(domain);
    return status;
}

RuntimeStatus processes_handle_close(RuntimeContext *runtime, uint32_t process_id, ServerHandle handle)
{
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status == RUNTIME_STATUS_OK) {
        GuestProcess *caller = processes_find_caller_locked(domain, process_id);
        status = processes_process_accepts_handles(caller) ? processes_close_handle_locked(&caller->handles, handle) :
                                                           RUNTIME_STATUS_NOT_FOUND;
        processes_domain_unlock(domain);
    }
    return status;
}

RuntimeStatus processes_handle_set_inheritable(RuntimeContext *runtime, uint32_t process_id,
                                               ServerHandle handle, bool inheritable)
{
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status == RUNTIME_STATUS_OK) {
        GuestHandleEntry *entry;
        status = resolve_entry(processes_find_caller_locked(domain, process_id), handle, 0, &entry);
        if (status == RUNTIME_STATUS_OK) {
            entry->inheritable = inheritable;
        }
        processes_domain_unlock(domain);
    }
    return status;
}

static RuntimeStatus duplicate_source_locked(ProcessesDomain *domain, GuestProcess *caller, GuestProcess *source,
                                             const GuestHandleDuplicate *info, GuestHandleEntry *out_entry,
                                             ServerObject **out_object)
{
    if (info->source_handle == GUEST_CURRENT_PROCESS_HANDLE) {
        *out_entry = (GuestHandleEntry){.access = GUEST_OBJECT_ALL_ACCESS, .kind = GUEST_HANDLE_PROCESS, .record = source};
        *out_object = source->waitable;
        return server_object_retain(*out_object);
    }
    if (info->source_handle == GUEST_CURRENT_THREAD_HANDLE) {
        if (source != caller) {
            return RUNTIME_STATUS_NOT_FOUND;
        }
        GuestThread *thread;
        RuntimeStatus status = processes_resolve_thread_locked(domain, caller, info->source_handle,
                                                               info->calling_thread_id, 0, &thread);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
        *out_entry = (GuestHandleEntry){.access = GUEST_OBJECT_ALL_ACCESS, .kind = GUEST_HANDLE_THREAD, .record = thread};
        *out_object = thread->waitable;
        return server_object_retain(*out_object);
    }
    GuestHandleEntry *entry;
    RuntimeStatus status = resolve_entry(source, info->source_handle, 0, &entry);
    if (status == RUNTIME_STATUS_OK) {
        *out_entry = *entry;
        status = handle_table_lookup(source->handles.objects, entry->core_handle, SERVER_OBJECT_TYPE_ANY, out_object);
    }
    return status;
}

static RuntimeStatus duplicate_handle_locked(ProcessesDomain *domain, GuestProcess *caller,
                                             const GuestHandleDuplicate *info, ServerHandle *out_handle)
{
    GuestProcess *source;
    GuestProcess *destination;
    RuntimeStatus status = processes_resolve_process_locked(caller, info->source_process,
                                                           GUEST_PROCESS_DUPLICATE_ACCESS, &source);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    status = processes_resolve_process_locked(caller, info->destination_process,
                                              GUEST_PROCESS_DUPLICATE_ACCESS, &destination);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    GuestHandleEntry entry;
    ServerObject *object;
    status = duplicate_source_locked(domain, caller, source, info, &entry, &object);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    uint32_t access = info->options & GUEST_DUPLICATE_SAME_ACCESS ? entry.access :
                      normalize_access(entry.kind, info->access);
    if (has_access(entry.access, access)) {
        status = processes_allocate_handle_locked(domain, destination, object, entry.kind, entry.record,
                                                  access, info->inheritable, out_handle);
    } else {
        status = RUNTIME_STATUS_PERMISSION_DENIED;
    }
    if (status == RUNTIME_STATUS_OK && (info->options & GUEST_DUPLICATE_CLOSE_SOURCE) &&
        !is_pseudo_handle(info->source_handle)) {
        status = processes_close_handle_locked(&source->handles, info->source_handle);
    }
    server_object_release(object);
    return status;
}

RuntimeStatus processes_handle_duplicate(RuntimeContext *runtime, uint32_t caller_id,
                                         const GuestHandleDuplicate *info, ServerHandle *out_handle)
{
    if (!info || !out_handle ||
        (info->options & ~(GUEST_DUPLICATE_CLOSE_SOURCE | GUEST_DUPLICATE_SAME_ACCESS))) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    ProcessesDomain *domain;
    RuntimeStatus status = processes_domain_acquire(runtime, &domain);
    if (status == RUNTIME_STATUS_OK) {
        *out_handle = SERVER_HANDLE_INVALID;
        status = duplicate_handle_locked(domain, processes_find_caller_locked(domain, caller_id), info, out_handle);
        processes_domain_unlock(domain);
    }
    return status;
}
