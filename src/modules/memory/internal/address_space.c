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
    state->next_allocation_id = 1;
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

static GuestMemoryContext *find_guest_pid(RuntimeMemoryState *state, uint32_t guest_pid)
{
    if (!guest_pid)
        return &state->root;
    for (GuestMemoryContext *child = state->children; child; child = child->next) {
        if (child->guest_pid == guest_pid)
            return child;
    }
    return NULL;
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

static RuntimeStatus create_child(RuntimeMemoryState *state, GuestProcess *process, uint32_t guest_pid,
                                   uint64_t wow64_address_limit, GuestMemoryContext **out_context)
{
    if (*find_child(state, process) || (guest_pid && find_guest_pid(state, guest_pid)))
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
    child->guest_pid = guest_pid;
    child->wow64_address_limit = wow64_address_limit;
    child->id = state->next_context_id++;
    child->next = state->children;
    state->children = child;
    *out_context = child;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus create_context(RuntimeContext *runtime, GuestProcess *process, uint32_t guest_pid,
                                    uint64_t wow64_address_limit, GuestMemoryContext **out_context)
{
    if (!runtime || !process || !out_context || wow64_address_limit > MEMORY_WIDE_BASE)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_context = NULL;
    memory_lock();
    RuntimeMemoryState *state = memory_find_state_locked(runtime);
    RuntimeStatus status = state ? create_child(state, process, guest_pid, wow64_address_limit, out_context)
                                 : RUNTIME_STATUS_NOT_FOUND;
    memory_unlock();
    return status;
}

RuntimeStatus memory_context_create(RuntimeContext *runtime, GuestProcess *process,
                                    uint64_t wow64_address_limit, GuestMemoryContext **out_context)
{
    return create_context(runtime, process, 0, wow64_address_limit, out_context);
}

RuntimeStatus memory_context_create_for_pid(RuntimeContext *runtime, GuestProcess *process, uint32_t guest_pid,
                                            uint64_t wow64_address_limit, GuestMemoryContext **out_context)
{
    if (!guest_pid)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return create_context(runtime, process, guest_pid, wow64_address_limit, out_context);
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
    memory_mapping_clear_locked(child);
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
        memory_mapping_clear_locked(current);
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
    memory_mapping_clear_locked(&state->root);
    memory_report_cleanup(clear_regions(&state->root));
    memory_unlock();

    while (retired) {
        GuestMemoryContext *next = retired->next;
        destroy_child(retired);
        retired = next;
    }
    memory_lock();
    if (state->regions.next == &state->regions && !state->sections && !state->mappings) {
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
    RuntimeMemoryState *state = context->state;
    if (!state->next_allocation_id)
        return RUNTIME_STATUS_LIMIT_REACHED;
    MemoryAllocationRegion *region;
    RuntimeStatus status = memory_claim_region(context, &request->placement, minimum_address, size, &region);
    if (status != RUNTIME_STATUS_OK)
        return status;
    const uint64_t allocation_id = state->next_allocation_id++;
    const MemoryView view = region->view;
    region->allocation_id = allocation_id;
    status = memory_platform_protect(region, request->protection);
    if (status != RUNTIME_STATUS_OK) {
        do {
            MemoryAllocationRegion *next = region->next;
            memory_report_cleanup(memory_drop_region(region));
            region = next;
        } while (region->allocation_id == allocation_id);
        return status;
    }
    *out_view = view;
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

typedef enum MemoryRangeAction {
    MEMORY_RANGE_PROTECT,
    MEMORY_RANGE_RELEASE,
    MEMORY_RANGE_ADVISE,
    MEMORY_RANGE_REPLACE
} MemoryRangeAction;

typedef struct MemoryRangeRequest {
    uint64_t start;
    uint64_t end;
    MemoryRangeAction action;
    MemoryProtection protection;
    uint32_t advice;
    MemoryProtection *previous_protection;
    bool whole_view;
    bool adjacent_allocations;
} MemoryRangeRequest;

static bool valid_subrange(uint64_t address, uint64_t size)
{
    return address && size && !(address % MEMORY_PAGE_SIZE) && !(size % MEMORY_PAGE_SIZE) &&
        size <= SIZE_MAX && size <= UINT64_MAX - address;
}

static MemoryAllocationRegion *find_range(GuestMemoryContext *context, const MemoryRangeRequest *request)
{
    if (!context || context->exiting || request->end <= request->start)
        return NULL;
    MemoryAllocationRegion *first = memory_find_containing_region(context, request->start);
    if (!first || !first->allocation_id)
        return NULL;
    MemoryAllocationRegion *last = first;
    while (memory_region_end(last) < request->end) {
        bool adjacent = request->adjacent_allocations && last->next->owner == context &&
                        last->next->allocation_id && memory_region_end(last) == last->next->view.address;
        if (!adjacent && !memory_same_allocation(last, last->next))
            return NULL;
        last = last->next;
    }
    if (request->whole_view &&
        (request->start != first->view.address || request->end != memory_region_end(last) ||
         memory_same_allocation(first->previous, first) || memory_same_allocation(last, last->next)))
        return NULL;
    return first;
}

static RuntimeStatus prepare_protection(MemoryAllocationRegion *first, const MemoryRangeRequest *request)
{
    for (MemoryAllocationRegion *region = first; region->owner && region->view.address < request->end;) {
        MemoryAllocationRegion *next = region->next;
        uint64_t start = region->view.address > request->start ? region->view.address : request->start;
        uint64_t end = memory_region_end(region) < request->end ? memory_region_end(region) : request->end;
        RuntimeStatus status = memory_platform_prepare_protection(region, start, end, request->protection);
        if (status != RUNTIME_STATUS_OK)
            return status;
        region = next;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus isolate_range(MemoryAllocationRegion *first, const MemoryRangeRequest *request,
                                   MemoryAllocationRegion **out_start)
{
    while (memory_region_end(first) <= request->start)
        first = first->next;
    RuntimeStatus status = memory_split_region(first, request->start, out_start);
    if (status != RUNTIME_STATUS_OK)
        return status;
    MemoryAllocationRegion *last = *out_start;
    while (memory_region_end(last) < request->end)
        last = last->next;
    if (request->end == memory_region_end(last))
        return RUNTIME_STATUS_OK;
    MemoryAllocationRegion *right;
    return memory_split_region(last, request->end, &right);
}

static RuntimeStatus discard_range_backing(MemoryAllocationRegion *region)
{
    if (region->shared_mapping) {
#ifdef __SWITCH__
        RuntimeStatus status = memory_switch_shared_detach(region, true);
#else
        RuntimeStatus status = memory_platform_discard_shared(region);
#endif
        if (status != RUNTIME_STATUS_OK)
            return status;
        memory_mapping_release_locked(region->shared_mapping);
        region->shared_mapping = NULL;
        return RUNTIME_STATUS_OK;
    }
    if (region->section_view)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    return memory_platform_advise(region, MEMORY_ADVICE_DONTNEED);
}

static RuntimeStatus apply_range_action(MemoryAllocationRegion *region, const MemoryRangeRequest *request)
{
    switch (request->action) {
    case MEMORY_RANGE_PROTECT:
        return memory_platform_protect(region, request->protection);
    case MEMORY_RANGE_RELEASE:
        return memory_drop_region(region);
    case MEMORY_RANGE_ADVISE:
        return memory_platform_advise(region, request->advice);
    case MEMORY_RANGE_REPLACE:
        return discard_range_backing(region);
    }
    return RUNTIME_STATUS_INVALID_ARGUMENT;
}

static RuntimeStatus apply_range(GuestMemoryContext *context, const MemoryRangeRequest *request)
{
    MemoryAllocationRegion *first = find_range(context, request);
    if (!first)
        return RUNTIME_STATUS_NOT_FOUND;
    bool complete_region = request->start == first->view.address && request->end == memory_region_end(first);
    MemoryProtection old_protection = first->protection;
    if (complete_region && (request->whole_view || request->action == MEMORY_RANGE_ADVISE))
        return apply_range_action(first, request);
    if (request->action == MEMORY_RANGE_PROTECT && request->end <= memory_region_end(first) &&
        old_protection == request->protection) {
        if (request->previous_protection)
            *request->previous_protection = old_protection;
        return RUNTIME_STATUS_OK;
    }

    MemoryAllocationRegion *before = first->previous;
    RuntimeStatus status = request->action == MEMORY_RANGE_PROTECT
        ? prepare_protection(first, request) : RUNTIME_STATUS_OK;
    MemoryAllocationRegion *start;
    if (status == RUNTIME_STATUS_OK)
        status = isolate_range(first, request, &start);
    if (status == RUNTIME_STATUS_OK) {
        for (MemoryAllocationRegion *region = start; region->owner && region->view.address < request->end;) {
            MemoryAllocationRegion *next = region->next;
            status = apply_range_action(region, request);
            if (status != RUNTIME_STATUS_OK)
                break;
            region = next;
        }
    }
    memory_coalesce_regions(before, request->end);
    if (status == RUNTIME_STATUS_OK && request->previous_protection)
        *request->previous_protection = old_protection;
    return status;
}

RuntimeStatus memory_protect(GuestMemoryContext *context, MemoryView view, MemoryProtection protection)
{
    if (!context || !memory_valid_protection(protection))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    const MemoryRangeRequest request = {.start = view.address, .end = view.address + view.size,
                                        .action = MEMORY_RANGE_PROTECT, .protection = protection, .whole_view = true};
    memory_lock();
    RuntimeStatus status = apply_range(context, &request);
    memory_unlock();
    return status;
}

RuntimeStatus memory_release(GuestMemoryContext *context, MemoryView view)
{
    if (!context)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    const MemoryRangeRequest request = {.start = view.address, .end = view.address + view.size,
                                        .action = MEMORY_RANGE_RELEASE, .whole_view = true};
    memory_lock();
    RuntimeStatus status = apply_range(context, &request);
    memory_unlock();
    return status;
}

static GuestMemoryContext *find_guest_range_owner(RuntimeContext *runtime, uint32_t guest_pid)
{
    RuntimeMemoryState *state = memory_find_state_locked(runtime);
    return state ? find_guest_pid(state, guest_pid) : NULL;
}

static RuntimeStatus apply_guest_range(RuntimeContext *runtime, uint32_t guest_pid, const MemoryRangeRequest *request)
{
    if (!runtime || !valid_subrange(request->start, request->end - request->start))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    memory_lock();
    RuntimeStatus status = apply_range(find_guest_range_owner(runtime, guest_pid), request);
    memory_unlock();
    return status;
}

RuntimeStatus memory_commit_subrange(RuntimeContext *context, uint32_t guest_pid, uint64_t address, uint64_t size,
                                     MemoryProtection protection)
{
    if (protection == MEMORY_PROTECTION_NONE)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return memory_protect_subrange(context, guest_pid, address, size, protection, NULL);
}

RuntimeStatus memory_protect_subrange(RuntimeContext *context, uint32_t guest_pid, uint64_t address, uint64_t size,
                                      MemoryProtection protection, MemoryProtection *previous_protection)
{
    if (!memory_valid_protection(protection))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    const MemoryRangeRequest request = {.start = address, .end = address + size, .action = MEMORY_RANGE_PROTECT,
                                        .protection = protection, .previous_protection = previous_protection};
    return apply_guest_range(context, guest_pid, &request);
}

RuntimeStatus memory_release_subrange(RuntimeContext *context, uint32_t guest_pid, uint64_t address, uint64_t size)
{
    const MemoryRangeRequest request = {.start = address, .end = address + size, .action = MEMORY_RANGE_RELEASE};
    return apply_guest_range(context, guest_pid, &request);
}

RuntimeStatus memory_advise_subrange(RuntimeContext *context, uint32_t guest_pid, uint64_t address, uint64_t size,
                                     uint32_t advice)
{
    if (advice != MEMORY_ADVICE_DONTNEED && advice != MEMORY_ADVICE_WILLNEED && advice != MEMORY_ADVICE_NOHUGEPAGE)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    const MemoryRangeRequest request = {.start = address, .end = address + size,
                                        .action = MEMORY_RANGE_ADVISE, .advice = advice};
    return apply_guest_range(context, guest_pid, &request);
}

RuntimeStatus memory_protect_owned_span(RuntimeContext *runtime, uint32_t guest_pid, MemoryView view,
                                       MemoryProtection protection, bool discard)
{
    if (!runtime || !valid_subrange(view.address, view.size) || !memory_valid_protection(protection))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    MemoryRangeRequest request = {.start = view.address, .end = view.address + view.size,
                                  .adjacent_allocations = true};
    memory_lock();
    GuestMemoryContext *owner = find_guest_range_owner(runtime, guest_pid);
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (discard) {
        request.action = MEMORY_RANGE_REPLACE;
        status = apply_range(owner, &request);
    }
    request.action = MEMORY_RANGE_PROTECT;
    request.protection = protection;
    if (status == RUNTIME_STATUS_OK)
        status = apply_range(owner, &request);
    memory_unlock();
    return status;
}

RuntimeStatus memory_release_owned_span(RuntimeContext *runtime, uint32_t guest_pid, MemoryView view)
{
    const MemoryRangeRequest request = {.start = view.address, .end = view.address + view.size,
                                        .action = MEMORY_RANGE_RELEASE, .adjacent_allocations = true};
    return apply_guest_range(runtime, guest_pid, &request);
}

RuntimeStatus memory_flush_owned_span(RuntimeContext *runtime, uint32_t guest_pid, MemoryView view)
{
    if (!runtime || !valid_subrange(view.address, view.size))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    const MemoryRangeRequest request = {.start = view.address, .end = view.address + view.size,
                                        .adjacent_allocations = true};
    memory_lock();
    MemoryAllocationRegion *region = find_range(find_guest_range_owner(runtime, guest_pid), &request);
    RuntimeStatus status = region ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_FOUND;
    for (; region && region->owner && region->view.address < request.end; region = region->next) {
        uint64_t start = region->view.address > request.start ? region->view.address : request.start;
        uint64_t end = memory_region_end(region) < request.end ? memory_region_end(region) : request.end;
        status = memory_platform_flush(region, (MemoryView){start, end - start});
        if (status != RUNTIME_STATUS_OK)
            break;
    }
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
    const MemoryRangeRequest request = {.start = (uintptr_t)address, .end = (uintptr_t)address + rounded_size,
                                        .action = MEMORY_RANGE_RELEASE, .whole_view = true};
    RuntimeStatus status = apply_range(state ? &state->root : NULL, &request);
    memory_unlock();
    return status;
}
