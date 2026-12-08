#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "logging.h"
#include "named_pipes.h"
#include "registry.h"
#include "protocol_codec_internal.h"

enum {
    WIRE_FIRST_HANDLE = 0x20,
    WIRE_HANDLE_STEP = 4,
    WIRE_INDEX_MASK = 0xffff,
    WIRE_GENERATION_SHIFT = 16,
    WIRE_GENERATION_MAXIMUM = 0x7fff,
    WIRE_GENERATION_RETIRED = WIRE_GENERATION_MAXIMUM + 1,
    WIRE_INITIAL_HANDLE_CAPACITY = 16,
    WIRE_MAXIMUM_HANDLES = (0xffef - WIRE_FIRST_HANDLE) / WIRE_HANDLE_STEP + 1
};

typedef struct WireSlot {
    WireHandle handle;
    WireDirectoryEntry *directory_entry;
    uint16_t generation;
    uint16_t next_free;
    bool aliased;
} WireSlot;

typedef struct WireStagedMappingFd {
    struct WireStagedMappingFd *next;
    WineBridgeConnection *connection;
    uint32_t handle;
} WireStagedMappingFd;

typedef struct WireProcess {
    struct WireProcess *next;
    RuntimeContext *runtime;
    GuestProcess *process;
    uint32_t process_id;
    WireSlot *slots;
    size_t count;
    size_t capacity;
    uint16_t free_slot;
    AsyncDeliveryOps delivery;
    void *delivery_context;
    WirePipeWrite *pipe_writes;
    WireStagedMappingFd *mapping_descriptors;
} WireProcess;

static pthread_mutex_t handle_lock = PTHREAD_MUTEX_INITIALIZER;
static WireProcess *wire_processes;

static atomic_size_t staged_mapping_fds;

void wire_lock_handles(void)
{
    if (pthread_mutex_lock(&handle_lock) != 0)
        abort();
}

void wire_unlock_handles(void)
{
    if (pthread_mutex_unlock(&handle_lock) != 0)
        abort();
}

static WireProcess **process_slot(GuestProcess *process)
{
    WireProcess **slot = &wire_processes;
    while (*slot && (*slot)->process != process)
        slot = &(*slot)->next;
    return slot;
}

static void release_wire_handle(WireHandle *handle)
{
    if (handle->kind == WIRE_HANDLE_MAPPING)
        memory_mapping_release(handle->mapping);
    else if (handle->kind == WIRE_HANDLE_OBJECT_DIRECTORY)
        wire_release_object_directory_locked(handle->object_directory);
}

static void release_wire_process(WireProcess *state)
{
    while (state->pipe_writes) {
        WirePipeWrite *write = state->pipe_writes;
        state->pipe_writes = write->next;
        free(write);
    }
    while (state->mapping_descriptors) {
        WireStagedMappingFd *staged = state->mapping_descriptors;
        state->mapping_descriptors = staged->next;
        atomic_fetch_sub_explicit(&staged_mapping_fds, 1, memory_order_relaxed);
        free(staged);
    }
    for (size_t index = 0; index < state->count; ++index) {
        free(state->slots[index].directory_entry);
        release_wire_handle(&state->slots[index].handle);
    }
    free(state->slots);
    free(state);
}

void wine_bridge_protocol_process_exit(GuestProcess *process)
{
    wire_lock_handles();
    WireProcess **slot = process_slot(process);
    WireProcess *state = *slot;
    if (state)
        *slot = state->next;
    if (state)
        release_wire_process(state);
    wire_unlock_handles();
}

void wine_bridge_protocol_shutdown(RuntimeContext *runtime)
{
    wire_lock_handles();
    WireProcess **slot = &wire_processes;
    while (*slot) {
        WireProcess *state = *slot;
        if (state->runtime == runtime) {
            *slot = state->next;
            release_wire_process(state);
        } else {
            slot = &state->next;
        }
    }
    wire_unlock_handles();
}

static WireProcess *ensure_wire_process(RuntimeContext *runtime, GuestProcess *process)
{
    WireProcess **slot = process_slot(process);
    if (!*slot) {
        *slot = calloc(1, sizeof(**slot));
        if (*slot) {
            (*slot)->runtime = runtime;
            (*slot)->process = process;
            (*slot)->process_id = processes_guest_process_id(process);
        }
    }
    return *slot;
}

RuntimeStatus wine_bridge_protocol_bind_delivery(RuntimeContext *runtime, GuestProcess *process,
                                                 const AsyncDeliveryOps *delivery,
                                                 void *context)
{
    if (!delivery)
        return RUNTIME_STATUS_OK;
    wire_lock_handles();
    WireProcess *state = ensure_wire_process(runtime, process);
    if (state) {
        state->delivery = *delivery;
        state->delivery_context = context;
    }
    wire_unlock_handles();
    return state ? RUNTIME_STATUS_OK : RUNTIME_STATUS_OUT_OF_MEMORY;
}

static uint32_t wire_handle_value(size_t index, const WireSlot *slot)
{
    return ((uint32_t)slot->generation << WIRE_GENERATION_SHIFT) |
           (WIRE_FIRST_HANDLE + (uint32_t)index * WIRE_HANDLE_STEP);
}

static uint32_t find_handle(const WireProcess *state, WireHandleKind kind, ServerHandle native)
{
    for (size_t index = 0; index < state->count; ++index)
        if (state->slots[index].handle.kind == kind && state->slots[index].handle.native == native)
            return wire_handle_value(index, &state->slots[index]);
    return 0;
}

static RuntimeStatus allocate_wire_slot(WireProcess *state, WireHandle handle, uint32_t *out_handle)
{
    size_t index;
    if (state->free_slot) {
        index = state->free_slot - 1;
        state->free_slot = state->slots[index].next_free;
    } else {
        if (state->count == WIRE_MAXIMUM_HANDLES)
            return RUNTIME_STATUS_LIMIT_REACHED;
        if (state->count == state->capacity) {
            size_t capacity = state->capacity ? state->capacity * 2 : WIRE_INITIAL_HANDLE_CAPACITY;
            if (capacity > WIRE_MAXIMUM_HANDLES)
                capacity = WIRE_MAXIMUM_HANDLES;
            WireSlot *slots = realloc(state->slots, capacity * sizeof(*slots));
            if (!slots)
                return RUNTIME_STATUS_OUT_OF_MEMORY;
            state->capacity = capacity;
            state->slots = slots;
        }
        index = state->count++;
        state->slots[index] = (WireSlot){.generation = 1};
    }
    state->slots[index].handle = handle;
    *out_handle = wire_handle_value(index, &state->slots[index]);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wire_publish(WireFrame *frame, WireHandle handle, bool canonical, uint32_t *out_handle)
{
    wire_lock_handles();
    WireProcess *state = ensure_wire_process(frame->connection->runtime, frame->connection->process);
    if (!state) {
        wire_unlock_handles();
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    *out_handle = canonical ? find_handle(state, handle.kind, handle.native) : 0;
    RuntimeStatus status = *out_handle ? RUNTIME_STATUS_OK : allocate_wire_slot(state, handle, out_handle);
    wire_unlock_handles();
    return status;
}

static WireSlot *find_wire_slot(WireProcess *state, uint32_t handle, WireHandleKind kind)
{
    uint32_t low = handle & WIRE_INDEX_MASK;
    if (low < WIRE_FIRST_HANDLE || low % WIRE_HANDLE_STEP)
        return NULL;
    size_t index = (low - WIRE_FIRST_HANDLE) / WIRE_HANDLE_STEP;
    WireSlot *slot = state && index < state->count ? &state->slots[index] : NULL;
    if (!slot || slot->generation != handle >> WIRE_GENERATION_SHIFT || slot->handle.kind == WIRE_HANDLE_NONE ||
        (kind != WIRE_HANDLE_ANY && slot->handle.kind != kind))
        return NULL;
    return slot;
}

static WireSlot *lookup_wire_slot(WireFrame *frame, uint32_t handle, WireHandleKind kind)
{
    return find_wire_slot(*process_slot(frame->connection->process), handle, kind);
}

static bool uses_process_handle(WireHandleKind kind)
{
    return kind == WIRE_HANDLE_PROCESS || kind == WIRE_HANDLE_THREAD || kind == WIRE_HANDLE_WAITABLE ||
           kind == WIRE_HANDLE_RESERVE;
}

static bool inheritable_wire_kind(WireHandleKind kind)
{
    return uses_process_handle(kind) || kind == WIRE_HANDLE_MAPPING || kind == WIRE_HANDLE_OBJECT_DIRECTORY ||
           kind == WIRE_HANDLE_PIPE;
}

static RuntimeStatus retain_wire_handle(const WireHandle *handle)
{
    if (handle->kind == WIRE_HANDLE_MAPPING)
        return memory_mapping_retain(handle->mapping);
    if (handle->kind == WIRE_HANDLE_OBJECT_DIRECTORY)
        wire_retain_object_directory_locked(handle->object_directory);
    return RUNTIME_STATUS_OK;
}

static bool same_wire_handle(const WireHandle *first, const WireHandle *second)
{
    if (first->kind != second->kind || first->native != second->native || first->access != second->access ||
        first->options != second->options || first->flags != second->flags)
        return false;
    if (first->kind == WIRE_HANDLE_MAPPING)
        return first->mapping == second->mapping;
    if (first->kind == WIRE_HANDLE_OBJECT_DIRECTORY)
        return first->object_directory == second->object_directory;
    return true;
}

static RuntimeStatus copy_inherited_wire_handle(const WireProcess *parent, const WireProcess *child,
                                                 const WireHandle *source, WireHandle *destination)
{
    *destination = *source;
    if (source->kind == WIRE_HANDLE_PIPE)
        return named_pipes_inherit(parent->runtime, parent->process, source->native, child->process,
                                   &destination->native);
    return retain_wire_handle(source);
}

static RuntimeStatus stage_inherited_slots(WireProcess *parent, const WireProcess *child, const uint32_t *cookies,
                                            size_t cookie_count, WireSlot *slots, size_t *count, ServerHandle *native,
                                            size_t *native_count)
{
    size_t requested_count = cookies ? cookie_count : parent->count;
    for (size_t cookie_index = 0; cookie_index < requested_count; ++cookie_index) {
        WireSlot *source = cookies ? find_wire_slot(parent, cookies[cookie_index], WIRE_HANDLE_ANY) :
                                    &parent->slots[cookie_index];
        if (!source || !inheritable_wire_kind(source->handle.kind))
            continue;
        if (!cookies && !(source->handle.flags & WIRE_HANDLE_INHERIT))
            continue;
        size_t index = (size_t)(source - parent->slots);
        WireSlot *destination = &slots[index];
        if (destination->handle.kind != WIRE_HANDLE_NONE) {
            if (index >= child->count || child->slots[index].handle.kind == WIRE_HANDLE_NONE)
                continue;
            if (destination->generation != source->generation || !same_wire_handle(&destination->handle, &source->handle))
                return RUNTIME_STATUS_ALREADY_EXISTS;
            continue;
        }
        if (index < child->count && destination->generation > source->generation)
            return RUNTIME_STATUS_ALREADY_EXISTS;
        WireHandle handle;
        RuntimeStatus status = copy_inherited_wire_handle(parent, child, &source->handle, &handle);
        if (status != RUNTIME_STATUS_OK)
            return status;
        *destination = (WireSlot){.handle = handle, .generation = source->generation};
        if (*count <= index)
            *count = index + 1;
        if (uses_process_handle(source->handle.kind))
            native[(*native_count)++] = source->handle.native;
    }
    return RUNTIME_STATUS_OK;
}

static void publish_inherited_slots(WireProcess *child, WireSlot *slots, size_t capacity, size_t count)
{
    uint16_t free_slot = 0;
    for (size_t index = count; index-- > 0;) {
        WireSlot *slot = &slots[index];
        if (!slot->generation)
            slot->generation = 1;
        if (slot->handle.kind == WIRE_HANDLE_NONE && slot->generation != WIRE_GENERATION_RETIRED) {
            slot->next_free = free_slot;
            free_slot = (uint16_t)(index + 1);
        }
    }
    free(child->slots);
    child->slots = slots;
    child->capacity = capacity;
    child->count = count;
    child->free_slot = free_slot;
}

static RuntimeStatus inherit_wire_slots(WireProcess *parent, WireProcess *child, const uint32_t *cookies,
                                         size_t cookie_count)
{
    size_t capacity = parent->count > child->capacity ? parent->count : child->capacity;
    size_t native_capacity = !cookies || parent->count < cookie_count ? parent->count : cookie_count;
    WireSlot *slots = calloc(capacity, sizeof(*slots));
    ServerHandle *native = malloc(native_capacity * sizeof(*native));
    if (!slots || !native) {
        free(native);
        free(slots);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    size_t count = child->count, native_count = 0;
    if (count)
        memcpy(slots, child->slots, count * sizeof(*slots));
    RuntimeStatus status = stage_inherited_slots(parent, child, cookies, cookie_count, slots, &count,
                                                  native, &native_count);
    if (status == RUNTIME_STATUS_OK && native_count) {
        const GuestInheritedHandles handles = {.process_flags = GUEST_PROCESS_INHERIT_HANDLES,
                                                .handles = native, .handle_count = native_count};
        status = processes_guest_process_inherit_handles(parent->runtime, parent->process_id, child->process_id, &handles);
    }
    if (status == RUNTIME_STATUS_OK) {
        publish_inherited_slots(child, slots, capacity, count);
    } else {
        for (size_t index = 0; index < count; ++index) {
            if (index < child->count && child->slots[index].handle.kind != WIRE_HANDLE_NONE)
                continue;
            WireHandle *handle = &slots[index].handle;
            if (handle->kind == WIRE_HANDLE_PIPE &&
                named_pipes_close(child->runtime, child->process, handle->native) != RUNTIME_STATUS_OK)
                (void)logging_write(child->runtime, "wine_bridge: inherited pipe rollback failed");
            release_wire_handle(handle);
        }
        free(slots);
    }
    free(native);
    return status;
}

RuntimeStatus wine_bridge_protocol_inherit_handles(GuestProcess *parent, GuestProcess *child,
                                                   const uint32_t *cookies, size_t cookie_count)
{
    if (!parent || !child || parent == child || (cookie_count && !cookies))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (cookies && !cookie_count)
        return RUNTIME_STATUS_OK;
    wire_lock_handles();
    WireProcess *source = *process_slot(parent);
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (source && source->count) {
        WireProcess *destination = ensure_wire_process(source->runtime, child);
        status = destination && destination->runtime == source->runtime ?
            inherit_wire_slots(source, destination, cookies, cookie_count) :
            destination ? RUNTIME_STATUS_INVALID_ARGUMENT : RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    wire_unlock_handles();
    return status;
}

static RuntimeStatus resolve_slot_locked(WireFrame *frame, uint32_t handle, WireHandleKind kind,
                                        WireHandle *out_handle, bool remove)
{
    WireSlot *slot = lookup_wire_slot(frame, handle, kind);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (slot && remove && (slot->handle.flags & WIRE_HANDLE_PROTECT_FROM_CLOSE)) {
        status = RUNTIME_STATUS_PERMISSION_DENIED;
    } else if (slot) {
        *out_handle = slot->handle;
        status = RUNTIME_STATUS_OK;
        if (remove) {
            WireProcess *state = *process_slot(frame->connection->process);
            free(slot->directory_entry);
            slot->directory_entry = NULL;
            release_wire_handle(&slot->handle);
            out_handle->mapping = NULL;
            slot->handle = (WireHandle){0};
            if (slot->aliased) {
                if (find_handle(state, out_handle->kind, out_handle->native))
                    out_handle->kind = WIRE_HANDLE_NONE;
                slot->aliased = false;
            }
            if (slot->generation < WIRE_GENERATION_MAXIMUM) {
                ++slot->generation;
                slot->next_free = state->free_slot;
                state->free_slot = (uint16_t)(slot - state->slots + 1);
            } else {
                slot->generation = WIRE_GENERATION_RETIRED;
            }
        }
    }
    return status;
}

static RuntimeStatus resolve_wire_slot(WireFrame *frame, uint32_t handle, WireHandleKind kind,
                                       WireHandle *out_handle, bool remove)
{
    wire_lock_handles();
    RuntimeStatus status = resolve_slot_locked(frame, handle, kind, out_handle, remove);
    wire_unlock_handles();
    return status;
}

static WineBridgeNtStatus duplicate_object_slot_locked(WireFrame *frame, const WireDuplicateHandleRequest *request,
                                                       uint32_t *out_cookie)
{
    WireSlot *source = lookup_wire_slot(frame, request->source_handle, WIRE_HANDLE_ANY);
    if (!source)
        return WINE_BRIDGE_STATUS_INVALID_HANDLE;
    WireHandle copy = source->handle;
    bool close_source = (request->options & GUEST_DUPLICATE_CLOSE_SOURCE) != 0;
    if (close_source && (copy.flags & WIRE_HANDLE_PROTECT_FROM_CLOSE))
        return WIRE_STATUS_HANDLE_NOT_CLOSABLE;
    copy.flags = wire_flags_from_attributes(request->attributes);
    if (!(request->options & GUEST_DUPLICATE_SAME_ACCESS) &&
        copy.kind != WIRE_HANDLE_STATION && copy.kind != WIRE_HANDLE_DESKTOP) {
        if (!(copy.access & (WIRE_GENERIC_ALL | WIRE_MAXIMUM_ALLOWED)) &&
            (request->access & ~(copy.access | WIRE_MAXIMUM_ALLOWED)))
            return WINE_BRIDGE_STATUS_ACCESS_DENIED;
        if (!(request->access & WIRE_MAXIMUM_ALLOWED))
            copy.access = request->access;
    }
    RuntimeStatus status = retain_wire_handle(&copy);
    if (status != RUNTIME_STATUS_OK)
        return wire_status(status);
    WireProcess *state = *process_slot(frame->connection->process);
    status = allocate_wire_slot(state, copy, out_cookie);
    if (status != RUNTIME_STATUS_OK) {
        release_wire_handle(&copy);
        return wire_status(status);
    }
    if (copy.kind == WIRE_HANDLE_FILE || copy.kind == WIRE_HANDLE_PIPE || copy.kind == WIRE_HANDLE_AFD ||
        copy.kind == WIRE_HANDLE_NSI || copy.kind == WIRE_HANDLE_PORT) {
        find_wire_slot(state, request->source_handle, copy.kind)->aliased = true;
        find_wire_slot(state, *out_cookie, copy.kind)->aliased = true;
    }
    return close_source ? wire_status(resolve_slot_locked(frame, request->source_handle, copy.kind, &copy, true)) :
                          WINE_BRIDGE_STATUS_SUCCESS;
}

WineBridgeNtStatus wire_duplicate_object_slot(WireFrame *frame, const WireDuplicateHandleRequest *request,
                                             uint32_t *out_cookie)
{
    wire_lock_handles();
    WineBridgeNtStatus status = duplicate_object_slot_locked(frame, request, out_cookie);
    wire_unlock_handles();
    return status;
}

RuntimeStatus wire_handle_flags(WireFrame *frame, uint32_t cookie, uint32_t flags, uint32_t mask, uint32_t *out_flags)
{
    const uint32_t supported = WIRE_HANDLE_INHERIT | WIRE_HANDLE_PROTECT_FROM_CLOSE;
    if (mask & ~supported)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    wire_lock_handles();
    WireSlot *slot = lookup_wire_slot(frame, cookie, WIRE_HANDLE_ANY);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (slot) {
        uint32_t previous = slot->handle.flags;
        uint32_t updated = (previous & ~mask) | (flags & mask);
        status = RUNTIME_STATUS_OK;
        if (((previous ^ updated) & WIRE_HANDLE_INHERIT) && uses_process_handle(slot->handle.kind))
            status = processes_handle_set_inheritable(frame->connection->runtime, wire_pid(frame), slot->handle.native,
                                                      (updated & WIRE_HANDLE_INHERIT) != 0);
        if (status == RUNTIME_STATUS_OK) {
            *out_flags = previous;
            slot->handle.flags = updated;
        }
    }
    wire_unlock_handles();
    return status;
}

RuntimeStatus wire_reference_mapping(WireFrame *frame, uint32_t handle, WireHandle *out_handle)
{
    wire_lock_handles();
    WireSlot *slot = lookup_wire_slot(frame, handle, WIRE_HANDLE_MAPPING);
    RuntimeStatus status = slot ? memory_mapping_retain(slot->handle.mapping) : RUNTIME_STATUS_NOT_FOUND;
    if (status == RUNTIME_STATUS_OK)
        *out_handle = slot->handle;
    wire_unlock_handles();
    return status;
}

RuntimeStatus wire_stage_mapping_fd(WireFrame *frame, uint32_t handle, int descriptor)
{
    WireStagedMappingFd *staged = malloc(sizeof(*staged));
    if (!staged)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    wire_lock_handles();
    WireProcess *state = *process_slot(frame->connection->process);
    RuntimeStatus status = !state ? RUNTIME_STATUS_NOT_FOUND :
        wine_bridge_server_queue_fd(frame->connection, descriptor, handle);
    if (status == RUNTIME_STATUS_OK) {
        *staged = (WireStagedMappingFd){state->mapping_descriptors, frame->connection, handle};
        state->mapping_descriptors = staged;
        atomic_fetch_add_explicit(&staged_mapping_fds, 1, memory_order_relaxed);
    } else {
        free(staged);
    }
    wire_unlock_handles();
    return status;
}

void wire_expire_mapping_fd(WireFrame *frame)
{
    if (!atomic_load_explicit(&staged_mapping_fds, memory_order_relaxed))
        return;
    wire_lock_handles();
    WireProcess *state = *process_slot(frame->connection->process);
    if (state) {
        WireStagedMappingFd **slot = &state->mapping_descriptors;
        while (*slot && (*slot)->connection != frame->connection)
            slot = &(*slot)->next;
        if (*slot) {
            WireStagedMappingFd *staged = *slot;
            *slot = staged->next;
            atomic_fetch_sub_explicit(&staged_mapping_fds, 1, memory_order_relaxed);
            frame->mapping_fd_staged = frame->header->opcode == WIRE_GET_HANDLE_FD &&
                frame->input.get_handle_fd.handle == staged->handle;
            if (!frame->mapping_fd_staged) {
                int descriptor;
                RuntimeStatus status = wine_bridge_take_fd(frame->connection, staged->handle, &descriptor);
                if (status == RUNTIME_STATUS_OK && close(descriptor))
                    (void)logging_write(state->runtime, "wine_bridge: failed to close staged mapping descriptor");
            }
            free(staged);
        }
    }
    wire_unlock_handles();
}

WineBridgeNtStatus wire_directory_entry(WireFrame *frame, uint32_t cookie, const uint16_t *mask, size_t length)
{
    if (length >= FILE_SYSTEM_NAME_CAPACITY)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    wire_lock_handles();
    WireSlot *slot = lookup_wire_slot(frame, cookie, WIRE_HANDLE_FILE);
    WineBridgeNtStatus status = slot ? wire_load_directory_entry(frame, slot->handle.native,
                                                                     &slot->directory_entry, mask, length) :
                                       WINE_BRIDGE_STATUS_INVALID_HANDLE;
    wire_unlock_handles();
    return status;
}

RuntimeStatus wire_lookup(WireFrame *frame, uint32_t handle, WireHandleKind kind, WireHandle *out_handle)
{
    if (handle == WIRE_CURRENT_PROCESS && kind == WIRE_HANDLE_PROCESS) {
        *out_handle = (WireHandle){.native = GUEST_CURRENT_PROCESS_HANDLE, .kind = kind};
        return RUNTIME_STATUS_OK;
    }
    if (handle == WIRE_CURRENT_THREAD && kind == WIRE_HANDLE_THREAD) {
        *out_handle = (WireHandle){.native = GUEST_CURRENT_THREAD_HANDLE, .kind = kind};
        return RUNTIME_STATUS_OK;
    }
    return resolve_wire_slot(frame, handle, kind, out_handle, false);
}

RuntimeStatus wire_remove(WireFrame *frame, uint32_t handle, WireHandleKind kind, WireHandle *out_handle)
{
    RuntimeStatus status = resolve_wire_slot(frame, handle, kind, out_handle, true);
    if (status == RUNTIME_STATUS_OK && out_handle->kind == WIRE_HANDLE_KEY)
        registry_key_handle_closed(frame->connection->runtime, frame->connection->process, out_handle->native, handle);
    return status;
}

RuntimeStatus wire_deliver_iosb(WireFrame *frame, const AsyncRegistration *registration, AsyncResult result)
{
    if (!registration->iosb)
        return RUNTIME_STATUS_OK;
    wire_lock_handles();
    WireProcess *state = *process_slot(frame->connection->process);
    void (*write_iosb)(void *, const AsyncOperation *, const AsyncResult *) = state ? state->delivery.write_iosb : NULL;
    void *context = state ? state->delivery_context : NULL;
    wire_unlock_handles();
    if (!write_iosb)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    AsyncOperation operation = {.process_id = wire_pid(frame), .registration = *registration};
    write_iosb(context, &operation, &result);
    return RUNTIME_STATUS_OK;
}

AsyncDeliveryOps wire_async_callbacks(RuntimeContext *runtime, uint32_t process_id, void **out_context)
{
    wire_lock_handles();
    const WireProcess *state = wire_processes;
    while (state && (state->runtime != runtime || state->process_id != process_id))
        state = state->next;
    AsyncDeliveryOps callbacks = state ? state->delivery : (AsyncDeliveryOps){0};
    *out_context = state ? state->delivery_context : NULL;
    wire_unlock_handles();
    return callbacks;
}

WirePipeWrite *wire_take_process_pipe_write(RuntimeContext *runtime, uint32_t process_id, AsyncOperationId id)
{
    WirePipeWrite *write = NULL;
    wire_lock_handles();
    WireProcess *state = wire_processes;
    while (state && (state->runtime != runtime || state->process_id != process_id))
        state = state->next;
    if (state) {
        WirePipeWrite **slot = &state->pipe_writes;
        while (*slot && (*slot)->id != id)
            slot = &(*slot)->next;
        if (*slot) {
            write = *slot;
            *slot = write->next;
        }
    }
    wire_unlock_handles();
    return write;
}

WirePipeWrite *wire_take_pipe_write(WireFrame *frame, AsyncOperationId id)
{
    return wire_take_process_pipe_write(frame->connection->runtime, wire_pid(frame), id);
}

void wire_keep_pipe_write(WireFrame *frame, AsyncOperationId id, WirePipeWrite *write)
{
    RuntimeContext *runtime = frame->connection->runtime;
    uint32_t process_id = wire_pid(frame);
    wire_lock_handles();
    WireProcess *state = *process_slot(frame->connection->process);
    if (state) {
        write->id = id;
        write->next = state->pipe_writes;
        state->pipe_writes = write;
    }
    wire_unlock_handles();
    if (!state) {
        free(write);
        return;
    }
    AsyncResult result;
    if (async_queue_get_result(async_io_runtime_queue(runtime), process_id, id, &result) == RUNTIME_STATUS_NOT_FOUND)
        free(wire_take_process_pipe_write(runtime, process_id, id));
}


const WireHandle *wire_lookup_handle_locked(WireFrame *frame, uint32_t cookie)
{
    WireSlot *slot = lookup_wire_slot(frame, cookie, WIRE_HANDLE_ANY);
    return slot ? &slot->handle : NULL;
}

void wire_clear_delete_on_close_locked(WireFrame *frame, ServerHandle native)
{
    WireProcess *state = *process_slot(frame->connection->process);
    for (size_t index = 0; index < state->count; ++index) {
        WireHandle *handle = &state->slots[index].handle;
        if (handle->kind == WIRE_HANDLE_FILE && handle->native == native)
            handle->options &= ~FILE_SYSTEM_OPEN_DELETE_ON_CLOSE;
    }
}

RuntimeStatus wire_publish_handle_locked(WireFrame *frame, WireHandle handle, uint32_t *out_cookie)
{
    WireProcess *state = ensure_wire_process(frame->connection->runtime, frame->connection->process);
    return state ? allocate_wire_slot(state, handle, out_cookie) : RUNTIME_STATUS_OUT_OF_MEMORY;
}
