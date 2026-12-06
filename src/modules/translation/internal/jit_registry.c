#include <stdbool.h>
#include <stdlib.h>

#include "translation_internal.h"

enum {
    JIT_INITIAL_ARENA_SIZE = 16 * 1024 * 1024,
    JIT_MAXIMUM_ALLOCATION_SIZE = 64 * 1024 * 1024,
    JIT_MAXIMUM_ARENA_SIZE = 128 * 1024 * 1024
};

struct TranslationJitMapping {
    TranslationJitMapping *next;
    TranslationGuest owner;
    size_t offset;
    size_t size;
    bool owner_exited;
};

struct TranslationJitArena {
    TranslationJitArena *next;
    TranslationJitMapping *mappings;
    TranslationJitBacking backing;
    size_t capacity;
};

typedef struct TranslationJitLocation {
    TranslationJitArena *arena;
    TranslationJitMapping **position;
    size_t offset;
} TranslationJitLocation;

const TranslationJitHotPath *translation_get_jit_hot_path(const RuntimeContext *runtime)
{
    return translation_active_state(runtime) ? &translation_jit_hot_path : NULL;
}

static TranslationCodeRange code_range(const TranslationJitArena *arena, const TranslationJitMapping *mapping)
{
    return (TranslationCodeRange){
        .executable = (uintptr_t)arena->backing.executable.address + mapping->offset,
        .writable = (uintptr_t)arena->backing.writable.address + mapping->offset,
        .size = mapping->size
    };
}

static RuntimeStatus publish_range(TranslationState *state, const TranslationGuest *owner,
                                   TranslationCodeRange range, uint32_t enable)
{
    if (!owner->pid)
        return RUNTIME_STATUS_OK;
    if (!state->operations.set_code_range)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    return state->operations.set_code_range(state->bridge, owner, range.executable, range.size, enable);
}

static int find_arena_space(TranslationJitArena *arena, size_t size, TranslationJitLocation *out_location)
{
    size_t offset = 0;
    TranslationJitMapping **position = &arena->mappings;
    while (*position && size > (*position)->offset - offset) {
        offset = (*position)->offset + (*position)->size;
        position = &(*position)->next;
    }
    if (size > arena->capacity - offset)
        return 0;
    *out_location = (TranslationJitLocation){arena, position, offset};
    return 1;
}

static RuntimeStatus open_arena(TranslationState *state, size_t size, TranslationJitLocation *out_location)
{
    TranslationJitArena *arena = calloc(1, sizeof(*arena));
    if (!arena)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    size_t capacity = state->next_arena_size ? state->next_arena_size : JIT_INITIAL_ARENA_SIZE;
    if (capacity < size)
        capacity = size;
    arena->next = state->arenas;
    state->arenas = arena;
    for (;;) {
        RuntimeStatus status = translation_jit_open_backing(state->root_memory, state->runtime, capacity,
                                                            &arena->backing);
        if (status == RUNTIME_STATUS_OK)
            break;
        RuntimeStatus cleanup = translation_jit_close_backing(state->root_memory, &arena->backing);
        if (cleanup != RUNTIME_STATUS_OK) {
            translation_report_cleanup(state->runtime, cleanup);
            return status;
        }
        if ((status != RUNTIME_STATUS_OUT_OF_MEMORY && status != RUNTIME_STATUS_LIMIT_REACHED) ||
            capacity == size) {
            state->arenas = arena->next;
            free(arena);
            return status;
        }
        capacity = (capacity / 2) & ~(size_t)(MEMORY_PAGE_SIZE - 1);
        if (capacity < size)
            capacity = size;
    }
    arena->capacity = capacity;
    state->next_arena_size = capacity < JIT_MAXIMUM_ARENA_SIZE / 2 ? capacity * 2 : JIT_MAXIMUM_ARENA_SIZE;
    if (state->next_arena_size < JIT_INITIAL_ARENA_SIZE)
        state->next_arena_size = JIT_INITIAL_ARENA_SIZE;
    *out_location = (TranslationJitLocation){arena, &arena->mappings, 0};
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus find_free_range(TranslationState *state, size_t size, TranslationJitLocation *out_location)
{
    TranslationJitLocation best = {0};
    for (TranslationJitArena *arena = state->arenas; arena; arena = arena->next) {
        TranslationJitLocation candidate;
        if ((!best.arena || arena->capacity < best.arena->capacity) &&
            find_arena_space(arena, size, &candidate))
            best = candidate;
    }
    if (!best.arena)
        return open_arena(state, size, out_location);
    *out_location = best;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus release_idle_arenas(TranslationState *state)
{
    RuntimeStatus result = RUNTIME_STATUS_OK;
    TranslationJitArena **position = &state->arenas;
    while (*position) {
        TranslationJitArena *arena = *position;
        if (!arena->mappings) {
            arena->capacity = 0;
            RuntimeStatus status = translation_jit_close_backing(state->root_memory, &arena->backing);
            if (status == RUNTIME_STATUS_OK) {
                *position = arena->next;
                free(arena);
                continue;
            }
            if (result == RUNTIME_STATUS_OK)
                result = status;
        }
        position = &arena->next;
    }
    if (!state->arenas)
        state->next_arena_size = 0;
    return result;
}

static RuntimeStatus validate_owner(TranslationState *state, const TranslationGuest *guest,
                                    TranslationGuest *out_owner)
{
    RuntimeStatus status = translation_guest_owner(guest, out_owner);
    if (status != RUNTIME_STATUS_OK || !out_owner->pid)
        return status;
    GuestMemoryContext *guest_memory;
    return translation_guest_memory(state, out_owner->process, &guest_memory);
}

static RuntimeStatus allocate_range(RuntimeContext *runtime, const TranslationGuest *guest, size_t size,
                                    TranslationCodeRange *out_range)
{
    if (!out_range || !size || size > JIT_MAXIMUM_ALLOCATION_SIZE || size % MEMORY_PAGE_SIZE)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_range = (TranslationCodeRange){0};
    TranslationState *state = translation_active_state(runtime);
    if (!state)
        return RUNTIME_STATUS_NOT_FOUND;
    TranslationGuest owner;
    RuntimeStatus status = validate_owner(state, guest, &owner);
    if (status != RUNTIME_STATUS_OK)
        return status;
    TranslationJitMapping *mapping = malloc(sizeof(*mapping));
    if (!mapping)
        return RUNTIME_STATUS_OUT_OF_MEMORY;

    translation_lock(&state->registry_mutex);
    TranslationJitLocation location;
    status = find_free_range(state, size, &location);
    if (status == RUNTIME_STATUS_OK) {
        *mapping = (TranslationJitMapping){
            .next = *location.position, .owner = owner, .offset = location.offset, .size = size
        };
        TranslationCodeRange range = code_range(location.arena, mapping);
        status = publish_range(state, &owner, range, 1);
        if (status == RUNTIME_STATUS_OK) {
            *location.position = mapping;
            *out_range = range;
        } else {
            translation_report_cleanup(runtime, release_idle_arenas(state));
        }
    }
    translation_unlock(&state->registry_mutex);
    if (status != RUNTIME_STATUS_OK)
        free(mapping);
    return status;
}

static TranslationJitLocation locate_range(TranslationState *state, const TranslationGuest *owner,
                                           uintptr_t address)
{
    for (TranslationJitArena *arena = state->arenas; arena; arena = arena->next) {
        uintptr_t arena_base = (uintptr_t)arena->backing.executable.address;
        if (address < arena_base || address - arena_base >= arena->capacity)
            continue;
        size_t arena_offset = address - arena_base;
        for (TranslationJitMapping **position = &arena->mappings; *position; position = &(*position)->next) {
            TranslationJitMapping *mapping = *position;
            if (arena_offset < mapping->offset)
                break;
            if (arena_offset - mapping->offset < mapping->size && owner->pid == mapping->owner.pid &&
                owner->process == mapping->owner.process)
                return (TranslationJitLocation){arena, position, arena_offset - mapping->offset};
        }
        break;
    }
    return (TranslationJitLocation){0};
}

static void unlink_mapping(TranslationJitMapping **position)
{
    TranslationJitMapping *mapping = *position;
    *position = mapping->next;
    free(mapping);
}

static RuntimeStatus access_range(RuntimeContext *runtime, const TranslationGuest *guest,
                                  uintptr_t executable, size_t size, TranslationCodeRange *out_range)
{
    if (!executable)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    TranslationState *state = translation_active_state(runtime);
    if (!state)
        return RUNTIME_STATUS_NOT_FOUND;
    TranslationGuest owner;
    RuntimeStatus status = translation_guest_owner(guest, &owner);
    if (status != RUNTIME_STATUS_OK)
        return status;
    translation_lock(&state->registry_mutex);
    TranslationJitLocation location = locate_range(state, &owner, executable);
    if (!location.arena) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        TranslationCodeRange range = code_range(location.arena, *location.position);
        if (out_range) {
            *out_range = range;
        } else if (size > range.size - location.offset) {
            status = RUNTIME_STATUS_INVALID_ARGUMENT;
        } else {
            translation_jit_flush_backing(range.writable + location.offset, executable, size);
        }
    }
    translation_unlock(&state->registry_mutex);
    return status;
}

static RuntimeStatus find_code_range(RuntimeContext *runtime, const TranslationGuest *guest,
                                     uintptr_t executable, TranslationCodeRange *out_range)
{
    if (!out_range)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return access_range(runtime, guest, executable, 0, out_range);
}

static RuntimeStatus flush(RuntimeContext *runtime, const TranslationGuest *guest, uintptr_t executable, size_t size)
{
    if (!size)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return access_range(runtime, guest, executable, size, NULL);
}

static RuntimeStatus release_range(RuntimeContext *runtime, const TranslationGuest *guest,
                                   uintptr_t executable, size_t size)
{
    if (!executable || !size)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    TranslationState *state = translation_active_state(runtime);
    if (!state)
        return RUNTIME_STATUS_NOT_FOUND;
    TranslationGuest owner;
    RuntimeStatus status = translation_guest_owner(guest, &owner);
    if (status != RUNTIME_STATUS_OK)
        return status;
    translation_lock(&state->registry_mutex);
    TranslationJitLocation location = locate_range(state, &owner, executable);
    if (!location.arena) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (location.offset || size != (*location.position)->size) {
        status = RUNTIME_STATUS_INVALID_ARGUMENT;
    } else if ((*location.position)->owner_exited) {
        status = RUNTIME_STATUS_BUSY;
    } else {
        status = publish_range(state, &owner, code_range(location.arena, *location.position), 0);
        if (status == RUNTIME_STATUS_OK) {
            unlink_mapping(location.position);
            translation_report_cleanup(runtime, release_idle_arenas(state));
        }
    }
    translation_unlock(&state->registry_mutex);
    return status;
}

static RuntimeStatus protect_code(RuntimeContext *runtime, const TranslationGuest *guest,
                                  uintptr_t address, uint32_t enable)
{
    if (!address || address % MEMORY_PAGE_SIZE || enable > 1)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    TranslationState *state = translation_active_state(runtime);
    if (!state || !state->operations.protect_code)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    TranslationGuest owner;
    RuntimeStatus status = translation_guest_owner(guest, &owner);
    if (status != RUNTIME_STATUS_OK)
        return status;
    return state->operations.protect_code(state->bridge, guest, address, enable);
}

static RuntimeStatus release_owned_ranges(TranslationState *state, GuestProcess *process, bool finalizing)
{
    RuntimeStatus result = RUNTIME_STATUS_OK;
    translation_lock(&state->registry_mutex);
    for (TranslationJitArena *arena = state->arenas; arena; arena = arena->next) {
        TranslationJitMapping **position = &arena->mappings;
        while (*position) {
            TranslationJitMapping *mapping = *position;
            if (process && (mapping->owner.process != process || mapping->owner_exited)) {
                position = &mapping->next;
                continue;
            }
            RuntimeStatus status = mapping->owner_exited ? RUNTIME_STATUS_OK :
                publish_range(state, &mapping->owner, code_range(arena, mapping), 0);
            if (result == RUNTIME_STATUS_OK)
                result = status;
            if (!process || status == RUNTIME_STATUS_OK) {
                unlink_mapping(position);
            } else {
                mapping->owner_exited = finalizing;
                position = &mapping->next;
            }
        }
    }
    RuntimeStatus cleanup = release_idle_arenas(state);
    translation_unlock(&state->registry_mutex);
    return result == RUNTIME_STATUS_OK ? cleanup : result;
}

RuntimeStatus translation_release_guest_jit(RuntimeContext *runtime, GuestProcess *process)
{
    if (!runtime || !process)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    TranslationState *state = translation_active_state(runtime);
    if (!state)
        return RUNTIME_STATUS_NOT_FOUND;
    return release_owned_ranges(state, process, false);
}

void translation_jit_release_guest(TranslationState *state, GuestProcess *process)
{
    if (process)
        translation_report_cleanup(state->runtime, release_owned_ranges(state, process, true));
}

void translation_jit_release_all(TranslationState *state)
{
    translation_report_cleanup(state->runtime, release_owned_ranges(state, NULL, true));
}

const TranslationJitHotPath translation_jit_hot_path = {
    .allocate = allocate_range,
    .release = release_range,
    .find_code_range = find_code_range,
    .flush = flush,
    .protect_code = protect_code
};
