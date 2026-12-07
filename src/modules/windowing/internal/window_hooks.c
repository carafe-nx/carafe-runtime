#include "user_session_internal.h"

enum {
    HOOK_MINIMUM = -1,
    HOOK_JOURNAL_RECORD = 0,
    HOOK_JOURNAL_PLAYBACK = 1,
    HOOK_LAST_WINDOW = 12,
    HOOK_MODULE_LIMIT = 520
};

static bool valid_hook_type(int32_t type)
{
    return type >= HOOK_MINIMUM && type < HOOK_MINIMUM + WINDOWING_HOOK_KIND_COUNT;
}

static size_t hook_index(int32_t type)
{
    return (size_t)(type - HOOK_MINIMUM);
}

static void refresh_hook_counts(WindowingGuest *guest)
{
    for (WindowingThread *thread = guest->threads; thread; thread = thread->next)
        windowing_update_shared_hooks(thread);
}

static RuntimeStatus install_hook(WindowingGuest *guest, const WindowingHook *definition,
                                  const void *module, size_t module_size, uint32_t *out_handle)
{
    WindowingThread *installer;
    RuntimeStatus status = windowing_thread_get(guest, definition->thread_id, &installer);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingThread *target = NULL;
    if (definition->target_thread_id) {
        target = windowing_thread_find(guest, definition->target_thread_id);
        if (!target || target->desktop != installer->desktop)
            return RUNTIME_STATUS_NOT_FOUND;
    }
    WindowingHookEntry *entry = malloc(sizeof(*entry) + module_size);
    if (!entry)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    *entry = (WindowingHookEntry){.installer = installer, .target = target, .desktop = installer->desktop,
                                  .hook = *definition, .module_size = module_size, .next = guest->hooks};
    if (module_size)
        memcpy(entry->module, module, module_size);
    status = windowing_publish_user_hook_locked(guest, installer->thread_id, &entry->handle);
    if (status != RUNTIME_STATUS_OK) {
        free(entry);
        return status;
    }
    ++installer->hook_count;
    if (target && target != installer)
        ++target->hook_count;
    guest->hooks = entry;
    *out_handle = entry->handle;
    refresh_hook_counts(guest);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_install_hook(RuntimeContext *context, GuestProcess *process, const WindowingHook *definition,
                                     const void *module, size_t module_size, uint32_t *out_handle)
{
    if (!definition || !definition->callback || !out_handle || !valid_hook_type(definition->type) ||
        module_size > HOOK_MODULE_LIMIT || module_size % sizeof(uint16_t) || (module_size && !module))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (definition->type > HOOK_LAST_WINDOW ||
        (definition->type >= HOOK_JOURNAL_RECORD && definition->type <= HOOK_JOURNAL_PLAYBACK))
        return RUNTIME_STATUS_NOT_SUPPORTED;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        status = install_hook(guest, definition, module, module_size, out_handle);
        windowing_unlock_state(guest->state);
    }
    return status;
}

static void retire_hook(WindowingHookEntry *entry)
{
    --entry->installer->hook_count;
    if (entry->target && entry->target != entry->installer)
        --entry->target->hook_count;
    entry->installer = NULL;
    entry->target = NULL;
    entry->hook.callback = 0;
}

static void collect_retired_hooks(WindowingGuest *guest)
{
    WindowingHookEntry **link = &guest->hooks;
    while (*link) {
        WindowingHookEntry *entry = *link;
        if (entry->hook.callback || guest->hook_chains[hook_index(entry->hook.type)]) {
            link = &entry->next;
            continue;
        }
        *link = entry->next;
        windowing_release_user_hook_locked(guest, entry->handle);
        free(entry);
    }
}

void windowing_hooks_drop_thread(WindowingThread *thread)
{
    WindowingGuest *guest = thread->guest;
    for (size_t index = 0; index < WINDOWING_HOOK_KIND_COUNT; ++index)
        guest->hook_chains[index] -= thread->hook_chains[index];
    for (WindowingHookEntry *entry = guest->hooks; entry; entry = entry->next) {
        if (entry->installer == thread || entry->target == thread)
            retire_hook(entry);
    }
    collect_retired_hooks(guest);
    refresh_hook_counts(guest);
}

static WindowingHookEntry *find_hook_handle(WindowingGuest *guest, uint32_t handle)
{
    WindowingHookEntry *entry = guest->hooks;
    while (entry && entry->handle != handle)
        entry = entry->next;
    return entry;
}

static WindowingHookEntry *find_hook_callback(WindowingGuest *guest, uint32_t thread_id, int32_t type,
                                              uint64_t callback)
{
    for (WindowingHookEntry *entry = guest->hooks; entry; entry = entry->next) {
        if (entry->hook.callback == callback && entry->hook.type == type && entry->hook.target_thread_id == thread_id)
            return entry;
    }
    return NULL;
}

RuntimeStatus windowing_remove_hook(RuntimeContext *context, GuestProcess *process, uint32_t thread_id, uint32_t handle,
                                    int32_t type, uint64_t callback)
{
    if (!handle && (!callback || !thread_id || !valid_hook_type(type)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingHookEntry *entry = handle ? find_hook_handle(guest, handle) :
        find_hook_callback(guest, thread_id, type, callback);
    if (!entry || !entry->hook.callback) {
        status = handle ? RUNTIME_STATUS_NOT_FOUND : RUNTIME_STATUS_INVALID_ARGUMENT;
    } else {
        retire_hook(entry);
        collect_retired_hooks(guest);
        refresh_hook_counts(guest);
    }
    windowing_unlock_state(guest->state);
    return status;
}

static WindowingHookEntry *find_chain_entry(WindowingHookEntry *entry, const WindowingDesktop *desktop,
                                            int32_t type, uint32_t target)
{
    for (; entry; entry = entry->next) {
        if (entry->hook.callback && entry->hook.target_thread_id == target &&
            entry->hook.type == type && entry->desktop == desktop)
            return entry;
    }
    return NULL;
}

static WindowingHookEntry *find_chain_next(WindowingThread *thread, WindowingHookEntry *current, int32_t type)
{
    WindowingHookEntry *head = thread->guest->hooks;
    if (current && !current->hook.target_thread_id)
        return find_chain_entry(current->next, thread->desktop, type, 0);
    WindowingHookEntry *local = find_chain_entry(current ? current->next : head, thread->desktop, type,
                                                 thread->thread_id);
    return local ? local : find_chain_entry(head, thread->desktop, type, 0);
}

static RuntimeStatus query_hook(WindowingThread *thread, const WindowingHookQuery *query,
                                WindowingHookResult *out, void *module, size_t capacity)
{
    WindowingHookEntry *entry;
    if (query->begin) {
        entry = find_chain_next(thread, NULL, query->type);
    } else {
        entry = find_hook_handle(thread->guest, query->handle);
        if (!entry || entry->desktop != thread->desktop ||
            (entry->hook.target_thread_id && entry->hook.target_thread_id != thread->thread_id))
            return RUNTIME_STATUS_NOT_FOUND;
        if (query->next)
            entry = find_chain_next(thread, entry, entry->hook.type);
    }
    if (!entry)
        return RUNTIME_STATUS_OK;
    if (query->begin) {
        const size_t index = hook_index(query->type);
        if (thread->guest->hook_chains[index] == UINT32_MAX)
            return RUNTIME_STATUS_LIMIT_REACHED;
        ++thread->hook_chains[index];
        ++thread->guest->hook_chains[index];
    }
    *out = (WindowingHookResult){.hook = entry->hook, .handle = entry->handle,
                                 .module_size = entry->module_size < capacity ? entry->module_size : capacity};
    out->module_size -= out->module_size % sizeof(uint16_t);
    if (out->module_size)
        memcpy(module, entry->module, out->module_size);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_query_hook(RuntimeContext *context, GuestProcess *process, const WindowingHookQuery *query,
                                   WindowingHookResult *out, void *module, size_t capacity)
{
    if (!query || !out || (capacity && !module) ||
        (query->begin ? !valid_hook_type(query->type) : !query->handle))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out = (WindowingHookResult){0};
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingThread *thread;
    status = windowing_thread_get(guest, query->thread_id, &thread);
    if (status == RUNTIME_STATUS_OK)
        status = query_hook(thread, query, out, module, capacity);
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_finish_hook_chain(RuntimeContext *context, GuestProcess *process, uint32_t thread_id, int32_t type)
{
    if (!valid_hook_type(type))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingThread *thread = windowing_thread_find(guest, thread_id);
    const size_t index = hook_index(type);
    if (!thread || !thread->hook_chains[index]) {
        status = RUNTIME_STATUS_INVALID_ARGUMENT;
    } else {
        --thread->hook_chains[index];
        if (!--guest->hook_chains[index])
            collect_retired_hooks(guest);
    }
    windowing_unlock_state(guest->state);
    return status;
}
