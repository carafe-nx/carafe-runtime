#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

#include "memory_internal.h"

static pthread_mutex_t memory_mutex = PTHREAD_MUTEX_INITIALIZER;
static RuntimeMemoryState *memory_states;

void memory_lock(void)
{
    if (pthread_mutex_lock(&memory_mutex))
        abort();
}

void memory_unlock(void)
{
    if (pthread_mutex_unlock(&memory_mutex))
        abort();
}

void memory_report_cleanup(RuntimeStatus status)
{
    if (status != RUNTIME_STATUS_OK)
        fprintf(stderr, "memory cleanup failed: %s\n", runtime_status_to_string(status));
}

RuntimeMemoryState *memory_find_state_locked(RuntimeContext *runtime)
{
    for (RuntimeMemoryState *state = memory_states; state; state = state->next) {
        if (state->runtime == runtime)
            return state;
    }
    return NULL;
}

RuntimeStatus memory_start(RuntimeContext *runtime)
{
    RuntimeMemoryState *state = calloc(1, sizeof(*state));
    if (!state)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    state->runtime = runtime;
    state->root.state = state;
    state->root.handles = server_bus_global_handles(runtime_server_bus(runtime));
    state->next_context_id = 1;
    state->regions.next = &state->regions;
    state->regions.previous = &state->regions;

    memory_lock();
    RuntimeStatus status = memory_low_window_open(state);
    if (status == RUNTIME_STATUS_OK) {
        state->next = memory_states;
        memory_states = state;
    }
    memory_unlock();
    if (status != RUNTIME_STATUS_OK)
        free(state);
    return status;
}

static GuestMemoryContext **find_child(RuntimeMemoryState *state, const GuestProcess *process)
{
    GuestMemoryContext **child = &state->children;
    while (*child && (*child)->process != process)
        child = &(*child)->next;
    return child;
}

static RuntimeStatus clear_regions(GuestMemoryContext *context)
{
    MemoryAllocationRegion *sentinel = &context->state->regions;
    RuntimeStatus result = RUNTIME_STATUS_OK;
    for (MemoryAllocationRegion *region = sentinel->next; region != sentinel;) {
        MemoryAllocationRegion *next = region->next;
        if (region->owner == context) {
            RuntimeStatus status = memory_drop_region(region);
            if (status != RUNTIME_STATUS_OK)
                result = status;
        }
        region = next;
    }
    return result;
}

RuntimeStatus memory_context_get(RuntimeContext *runtime, GuestProcess *process,
                                 GuestMemoryContext **out_context)
{
    if (!runtime || !out_context)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_context = NULL;
    memory_lock();
    RuntimeMemoryState *state = memory_find_state_locked(runtime);
    GuestMemoryContext *context = state ? (process ? *find_child(state, process) : &state->root) : NULL;
    if (context && !context->exiting)
        *out_context = context;
    memory_unlock();
    return *out_context ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_FOUND;
}

static RuntimeStatus create_child(RuntimeMemoryState *state, GuestProcess *process, uint64_t wow64_address_limit,
                                   GuestMemoryContext **out_context)
{
    if (*find_child(state, process))
        return RUNTIME_STATUS_ALREADY_EXISTS;
    if (!state->next_context_id)
        return RUNTIME_STATUS_LIMIT_REACHED;
    GuestMemoryContext *child = calloc(1, sizeof(*child));
    if (!child)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    RuntimeStatus status = handle_table_create(&child->handles);
    if (status != RUNTIME_STATUS_OK) {
        free(child);
        return status;
    }
    child->state = state;
    child->process = process;
    child->wow64_address_limit = wow64_address_limit;
    child->id = state->next_context_id++;
    child->next = state->children;
    state->children = child;
    *out_context = child;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus memory_context_create(RuntimeContext *runtime, GuestProcess *process,
                                    uint64_t wow64_address_limit, GuestMemoryContext **out_context)
{
    if (!runtime || !process || !out_context || wow64_address_limit > MEMORY_WIDE_BASE)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_context = NULL;
    memory_lock();
    RuntimeMemoryState *state = memory_find_state_locked(runtime);
    RuntimeStatus status = state ? create_child(state, process, wow64_address_limit, out_context)
                                 : RUNTIME_STATUS_NOT_FOUND;
    memory_unlock();
    return status;
}

static void destroy_child(GuestMemoryContext *child)
{
    handle_table_destroy(child->handles);
    free(child);
}

RuntimeStatus memory_context_destroy(RuntimeContext *runtime, GuestProcess *process)
{
    if (!runtime || !process)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    memory_lock();
    RuntimeMemoryState *state = memory_find_state_locked(runtime);
    GuestMemoryContext **position = state ? find_child(state, process) : NULL;
    GuestMemoryContext *child = position ? *position : NULL;
    if (!child) {
        memory_unlock();
        return RUNTIME_STATUS_NOT_FOUND;
    }
    child->exiting = true;
    RuntimeStatus status = clear_regions(child);
    if (status == RUNTIME_STATUS_OK)
        *position = child->next;
    memory_unlock();
    if (status == RUNTIME_STATUS_OK)
        destroy_child(child);
    return status;
}

void memory_stop(RuntimeContext *runtime)
{
    GuestMemoryContext *retired = NULL;
    memory_lock();
    RuntimeMemoryState **position = &memory_states;
    while (*position && (*position)->runtime != runtime)
        position = &(*position)->next;
    RuntimeMemoryState *state = *position;
    if (!state) {
        memory_unlock();
        return;
    }
    *position = state->next;
    GuestMemoryContext **child = &state->children;
    while (*child) {
        GuestMemoryContext *current = *child;
        RuntimeStatus status = clear_regions(current);
        if (status != RUNTIME_STATUS_OK) {
            memory_report_cleanup(status);
            child = &current->next;
            continue;
        }
        *child = current->next;
        current->next = retired;
        retired = current;
    }
    memory_report_cleanup(clear_regions(&state->root));
    memory_unlock();

    while (retired) {
        GuestMemoryContext *next = retired->next;
        destroy_child(retired);
        retired = next;
    }
    memory_lock();
    if (state->regions.next == &state->regions && !state->sections) {
        memory_low_window_close(state);
        free(state);
    } else {
        memory_report_cleanup(RUNTIME_STATUS_BUSY);
    }
    memory_unlock();
}

uint64_t memory_context_id(const GuestMemoryContext *context)
{
    return context->id;
}

HandleTable *memory_context_handles(GuestMemoryContext *context)
{
    return context->handles;
}

static RuntimeStatus allocate_view(GuestMemoryContext *context, const MemoryAllocationRequest *request,
                                   uint64_t minimum_address, MemoryView *out_view)
{
    size_t size;
    if (!memory_round_size(request->size, &size) || !memory_valid_protection(request->protection))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    MemoryAllocationRegion *region;
    RuntimeStatus status = memory_claim_region(context, &request->placement, minimum_address, size, &region);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = memory_platform_protect(region, request->protection);
    if (status != RUNTIME_STATUS_OK) {
        memory_report_cleanup(memory_drop_region(region));
        return status;
    }
    *out_view = region->view;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus memory_allocate(GuestMemoryContext *context, const MemoryAllocationRequest *request,
                              MemoryView *out_view)
{
    if (!context || !request || !out_view)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_view = (MemoryView){0};
    memory_lock();
    RuntimeStatus status = allocate_view(context, request, 0, out_view);
    memory_unlock();
    return status;
}

static MemoryAllocationRegion *find_allocation(GuestMemoryContext *context, MemoryView view)
{
    MemoryAllocationRegion *region = memory_find_region(context, view.address);
    if (!region || region->section_view || region->view.size != view.size || context->exiting)
        return NULL;
    return region;
}

RuntimeStatus memory_protect(GuestMemoryContext *context, MemoryView view, MemoryProtection protection)
{
    if (!context || !memory_valid_protection(protection))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    memory_lock();
    MemoryAllocationRegion *region = find_allocation(context, view);
    RuntimeStatus status = region ? memory_platform_protect(region, protection) : RUNTIME_STATUS_NOT_FOUND;
    memory_unlock();
    return status;
}

RuntimeStatus memory_release(GuestMemoryContext *context, MemoryView view)
{
    if (!context)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    memory_lock();
    MemoryAllocationRegion *region = find_allocation(context, view);
    RuntimeStatus status = region ? memory_drop_region(region) : RUNTIME_STATUS_NOT_FOUND;
    memory_unlock();
    return status;
}

RuntimeStatus memory_allocate_engine_view(GuestMemoryContext *context, const MemoryPlacement *placement,
                                          size_t size, uint32_t flags, MemoryView *out_view)
{
    const uint32_t allowed_flags = MEMORY_ENGINE_COMMIT | MEMORY_ENGINE_WIDE;
    if (!context || !placement || !out_view || (flags & ~allowed_flags))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_view = (MemoryView){0};
    MemoryAllocationRequest request = {.placement = *placement, .size = size};
    request.placement.flags |= MEMORY_PLACEMENT_TOP_DOWN;
    if (flags & MEMORY_ENGINE_COMMIT)
        request.protection = MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE;
    uint64_t minimum_address = !placement->address && (flags & MEMORY_ENGINE_WIDE) ? MEMORY_WIDE_BASE : 0;
    memory_lock();
    RuntimeStatus status = allocate_view(context, &request, minimum_address, out_view);
    memory_unlock();
    return status;
}

RuntimeStatus memory_allocate_native(RuntimeContext *runtime, size_t size, size_t alignment, void **out_address)
{
    if (!runtime || !out_address)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_address = NULL;
    MemoryAllocationRequest request = {
        .placement = {.alignment = alignment, .flags = MEMORY_PLACEMENT_TOP_DOWN},
        .size = size,
        .protection = MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE
    };
    MemoryView view;
    memory_lock();
    RuntimeMemoryState *state = memory_find_state_locked(runtime);
    RuntimeStatus status = state ? allocate_view(&state->root, &request, state->native_minimum_address, &view)
                                 : RUNTIME_STATUS_NOT_FOUND;
    memory_unlock();
    if (status == RUNTIME_STATUS_OK)
        *out_address = (void *)(uintptr_t)view.address;
    return status;
}

RuntimeStatus memory_release_native(RuntimeContext *runtime, void *address, size_t size)
{
    size_t rounded_size;
    if (!runtime || !address || !memory_round_size(size, &rounded_size))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    memory_lock();
    RuntimeMemoryState *state = memory_find_state_locked(runtime);
    MemoryView view = {(uintptr_t)address, rounded_size};
    MemoryAllocationRegion *region = state ? find_allocation(&state->root, view) : NULL;
    RuntimeStatus status = region ? memory_drop_region(region) : RUNTIME_STATUS_NOT_FOUND;
    memory_unlock();
    return status;
}
