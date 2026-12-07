#include "graphics_internal.h"

#include <stdlib.h>

typedef struct GraphicsMemoryOwner {
    struct GraphicsMemoryOwner *next;
    GuestProcess *process;
    size_t references;
} GraphicsMemoryOwner;

typedef struct GraphicsMemoryRecord {
    struct GraphicsMemoryRecord *next;
    GraphicsMemoryOwner *owners;
    GraphicsMemoryExport handle;
    void *reference;
} GraphicsMemoryRecord;

GraphicsSwapchainRecord **graphics_swapchain_link(GraphicsEngine *engine, GraphicsWindow window,
                                                  GraphicsSwapchain swapchain)
{
    GraphicsSwapchainRecord **link = &engine->swapchains;
    while (*link && ((*link)->handle != swapchain ||
           !graphics_windows_equal((*link)->reservation->request.window, window)))
        link = &(*link)->next;
    return link;
}

bool graphics_window_has_swapchain(const GraphicsEngine *engine, const GraphicsWindowReservation *reservation)
{
    for (const GraphicsSwapchainRecord *record = engine->swapchains; record; record = record->next) {
        if (record->reservation == reservation)
            return true;
    }
    return false;
}

bool graphics_window_has_live_swapchain(const GraphicsEngine *engine, const GraphicsWindowReservation *reservation)
{
    for (const GraphicsSwapchainRecord *record = engine->swapchains; record; record = record->next) {
        if (record->reservation == reservation && record->native_swapchain)
            return true;
    }
    return false;
}

static void retire_swapchain(GraphicsEngine *engine, GraphicsSwapchainRecord *record)
{
    if (record->native_swapchain) {
        if (!record->frontend_owned)
            engine->backend.destroy_swapchain(engine->backend_context, record->device, record->native_swapchain,
                                              record->allocator);
        record->native_swapchain = 0;
    }
}

RuntimeStatus graphics_retire_swapchains(GraphicsEngine *engine, GraphicsWindowReservation *reservation)
{
    if (engine->presenting)
        return RUNTIME_STATUS_BUSY;
    for (const GraphicsSwapchainRecord *record = engine->swapchains; record; record = record->next) {
        if (record->reservation == reservation && record->frontend_owned && record->native_swapchain)
            return RUNTIME_STATUS_BUSY;
    }
    for (GraphicsSwapchainRecord *record = engine->swapchains; record; record = record->next) {
        if (record->reservation == reservation)
            retire_swapchain(engine, record);
    }
    return RUNTIME_STATUS_OK;
}

void graphics_forget_swapchains(GraphicsEngine *engine, GraphicsWindowReservation *reservation)
{
    GraphicsSwapchainRecord **link = &engine->swapchains;
    while (*link) {
        GraphicsSwapchainRecord *record = *link;
        if (record->reservation != reservation) {
            link = &record->next;
            continue;
        }
        retire_swapchain(engine, record);
        *link = record->next;
        free(record);
    }
}

static bool owns_vulkan_screen(const GraphicsEngine *engine, GraphicsWindow window)
{
    return engine->screen_source == GRAPHICS_SURFACE_VULKAN && graphics_windows_equal(engine->screen.window, window);
}

bool graphics_vulkan_owns_window(RuntimeContext *runtime, GraphicsWindow window)
{
    GraphicsEngine *engine;
    if (graphics_lock(runtime, &engine) != RUNTIME_STATUS_OK)
        return false;
    bool owns_screen = owns_vulkan_screen(engine, window);
    graphics_unlock();
    return owns_screen;
}

RuntimeStatus graphics_cancel_window_take(RuntimeContext *runtime, GraphicsWindow window)
{
    if (!graphics_window_valid(window))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (!owns_vulkan_screen(engine, window)) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        GraphicsWindowReservation *reservation = *graphics_reservation_link(engine, window);
        if (!graphics_window_has_live_swapchain(engine, reservation)) {
            graphics_yield_screen(engine);
            graphics_publish_fallback(engine);
        }
    }
    graphics_unlock();
    return status;
}

static void store_swapchain(GraphicsEngine *engine, GraphicsWindowReservation *reservation,
                             const GraphicsSwapchainRequest *request, GraphicsSwapchainRecord *record,
                             uint64_t native_swapchain)
{
    record->reservation = reservation;
    record->device = request->device;
    record->allocator = request->allocator;
    record->native_swapchain = native_swapchain;
    record->next = engine->swapchains;
    engine->swapchains = record;
}

static RuntimeStatus create_native_swapchain(GraphicsEngine *engine, GraphicsWindowReservation *reservation,
                                              const GraphicsSwapchainRequest *request,
                                              GraphicsSwapchainRecord *record, uint64_t *out_native_swapchain)
{
    bool already_claimed = owns_vulkan_screen(engine, request->window);
    if (engine->presenting)
        return RUNTIME_STATUS_BUSY;
    if (!already_claimed) {
        RuntimeStatus status = graphics_claim_screen(engine, &reservation->request, reservation->native_window,
                                                      GRAPHICS_SURFACE_VULKAN);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }

    uint64_t native_swapchain = 0;
    RuntimeStatus status = engine->backend.create_swapchain(engine->backend_context, request, &native_swapchain);
    if (status == RUNTIME_STATUS_OK && !native_swapchain)
        status = RUNTIME_STATUS_INTERNAL_ERROR;
    if (status == RUNTIME_STATUS_OK) {
        store_swapchain(engine, reservation, request, record, native_swapchain);
        *out_native_swapchain = native_swapchain;
    } else if (!already_claimed) {
        graphics_yield_screen(engine);
    }
    return status;
}

RuntimeStatus graphics_swapchain_create(RuntimeContext *runtime, const GraphicsSwapchainRequest *request,
                                          GraphicsSwapchainResult *out_swapchain)
{
    if (!request || !graphics_window_valid(request->window) || !request->device || !request->create_info ||
        !out_swapchain)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock_for_screen_claim(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GraphicsWindowReservation *reservation = *graphics_reservation_link(engine, request->window);
    if (!reservation || !engine->backend.create_swapchain) {
        graphics_unlock();
        return reservation ? RUNTIME_STATUS_NOT_SUPPORTED : RUNTIME_STATUS_NOT_FOUND;
    }

    GraphicsSwapchainRecord *record = calloc(1, sizeof(*record));
    if (!record) {
        graphics_unlock();
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    status = graphics_next_handle(&record->handle);
    uint64_t native_swapchain;
    if (status == RUNTIME_STATUS_OK)
        status = create_native_swapchain(engine, reservation, request, record, &native_swapchain);
    if (status == RUNTIME_STATUS_OK)
        *out_swapchain = (GraphicsSwapchainResult){.swapchain = record->handle, .native_swapchain = native_swapchain};
    else
        free(record);
    graphics_unlock();
    return status;
}

static bool native_swapchain_registered(const GraphicsEngine *engine, uintptr_t device, uint64_t native_swapchain)
{
    for (const GraphicsSwapchainRecord *record = engine->swapchains; record; record = record->next) {
        if (record->device == device && record->native_swapchain == native_swapchain)
            return true;
    }
    return false;
}

static RuntimeStatus register_swapchain(RuntimeContext *runtime, const GraphicsSwapchainRequest *request,
                                        uint64_t native_swapchain, bool frontend_owned, GraphicsSwapchain *out_swapchain)
{
    if (!request || !graphics_window_valid(request->window) || (!frontend_owned && !request->device) ||
        !native_swapchain || !out_swapchain)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (!frontend_owned && !engine->backend.destroy_swapchain)
        status = RUNTIME_STATUS_NOT_SUPPORTED;
    else if (!owns_vulkan_screen(engine, request->window))
        status = RUNTIME_STATUS_BUSY;
    else if (native_swapchain_registered(engine, request->device, native_swapchain))
        status = RUNTIME_STATUS_ALREADY_EXISTS;
    if (status != RUNTIME_STATUS_OK) {
        graphics_unlock();
        return status;
    }

    GraphicsSwapchainRecord *record = calloc(1, sizeof(*record));
    if (!record) {
        graphics_unlock();
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    status = graphics_next_handle(&record->handle);
    if (status == RUNTIME_STATUS_OK) {
        GraphicsWindowReservation *reservation = *graphics_reservation_link(engine, request->window);
        record->frontend_owned = frontend_owned;
        store_swapchain(engine, reservation, request, record, native_swapchain);
        *out_swapchain = record->handle;
    } else {
        free(record);
    }
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_swapchain_made(RuntimeContext *runtime, const GraphicsSwapchainRequest *request,
                                      uint64_t native_swapchain, GraphicsSwapchain *out_swapchain)
{
    return register_swapchain(runtime, request, native_swapchain, false, out_swapchain);
}

RuntimeStatus graphics_observe_swapchain(RuntimeContext *runtime, GraphicsWindow window,
                                         uint64_t native_swapchain, GraphicsSwapchain *out_swapchain)
{
    const GraphicsSwapchainRequest request = {.window = window};
    return register_swapchain(runtime, &request, native_swapchain, true, out_swapchain);
}

static RuntimeStatus forget_swapchain(RuntimeContext *runtime, GraphicsWindow window, GraphicsSwapchain swapchain,
                                      bool frontend_owned)
{
    if (!graphics_window_valid(window) || !swapchain)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GraphicsSwapchainRecord **link = graphics_swapchain_link(engine, window, swapchain);
    GraphicsSwapchainRecord *record = *link;
    if (!record || record->frontend_owned != frontend_owned) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (record->native_swapchain && engine->presenting) {
        status = RUNTIME_STATUS_BUSY;
    } else {
        GraphicsWindowReservation *reservation = record->reservation;
        bool was_live = record->native_swapchain != 0;
        retire_swapchain(engine, record);
        *link = record->next;
        free(record);
        if (was_live && !graphics_window_has_live_swapchain(engine, reservation)) {
            reservation->primary_pending = false;
            graphics_yield_screen(engine);
            graphics_publish_fallback(engine);
        }
    }
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_swapchain_gone(RuntimeContext *runtime, GraphicsWindow window, GraphicsSwapchain swapchain)
{
    return forget_swapchain(runtime, window, swapchain, false);
}

RuntimeStatus graphics_forget_swapchain(RuntimeContext *runtime, GraphicsWindow window, GraphicsSwapchain swapchain)
{
    return forget_swapchain(runtime, window, swapchain, true);
}

RuntimeStatus graphics_swapchain_destroy(RuntimeContext *runtime, GraphicsWindow window, GraphicsSwapchain swapchain)
{
    return graphics_swapchain_gone(runtime, window, swapchain);
}

RuntimeStatus graphics_arm_window_picture(RuntimeContext *runtime, GraphicsWindow window)
{
    if (!graphics_window_valid(window))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GraphicsWindowReservation *reservation = *graphics_reservation_link(engine, window);
    if (reservation)
        reservation->primary_pending = true;
    else
        status = RUNTIME_STATUS_NOT_FOUND;
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_window_picture_presented(RuntimeContext *runtime, GraphicsWindow window)
{
    if (!graphics_window_valid(window))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GraphicsWindowReservation *reservation = *graphics_reservation_link(engine, window);
    if (!reservation || !owns_vulkan_screen(engine, window) ||
        !graphics_window_has_live_swapchain(engine, reservation)) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        bool *pending = engine->presenting ? &engine->presenting_primary : &reservation->primary_pending;
        if (*pending) {
            *pending = false;
            graphics_publish(engine, window, GRAPHICS_SURFACE_VULKAN, true);
        }
    }
    graphics_unlock();
    return status;
}

static RuntimeStatus resolve_present(GraphicsEngine *engine, const GraphicsPresentRequest *request,
                                      GraphicsSwapchainRecord **out_record)
{
    if (request->source == GRAPHICS_SURFACE_VULKAN) {
        *out_record = *graphics_swapchain_link(engine, request->window, request->swapchain);
        if (!*out_record || !(*out_record)->native_swapchain || (*out_record)->frontend_owned)
            return RUNTIME_STATUS_NOT_FOUND;
    }
    if (engine->screen_source != request->source || !graphics_windows_equal(engine->screen.window, request->window))
        return RUNTIME_STATUS_NOT_FOUND;
    if (!engine->backend.present)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    return engine->presenting ? RUNTIME_STATUS_BUSY : RUNTIME_STATUS_OK;
}

RuntimeStatus graphics_publish_external_frame(RuntimeContext *runtime, GraphicsWindow window,
                                              GraphicsSurfaceSource source, bool primary_image)
{
    if (!graphics_window_valid(window) ||
        (source != GRAPHICS_SURFACE_OPENGL && source != GRAPHICS_SURFACE_VULKAN))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (engine->screen_source != source || !graphics_windows_equal(engine->screen.window, window)) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (source == GRAPHICS_SURFACE_VULKAN &&
               !graphics_window_has_live_swapchain(engine, *graphics_reservation_link(engine, window))) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        graphics_publish(engine, window, source, primary_image);
    }
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_present(RuntimeContext *runtime, const GraphicsPresentRequest *request)
{
    if (!request || !graphics_window_valid(request->window) ||
        (request->source != GRAPHICS_SURFACE_VULKAN && request->source != GRAPHICS_SURFACE_OPENGL) ||
        (request->source == GRAPHICS_SURFACE_VULKAN && (!request->swapchain || !request->queue || !request->native_info)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GraphicsSwapchainRecord *record = NULL;
    status = resolve_present(engine, request, &record);
    if (status != RUNTIME_STATUS_OK) {
        graphics_unlock();
        return status;
    }
    engine->presenting = true;
    if (record) {
        engine->presenting_primary = record->reservation->primary_pending;
        record->reservation->primary_pending = false;
    }
    graphics_unlock();

    status = engine->backend.present(engine->backend_context, request, record ? record->native_swapchain : 0);

    GraphicsEngine *locked_engine;
    if (graphics_lock(runtime, &locked_engine) != RUNTIME_STATUS_OK)
        abort();
    if (status == RUNTIME_STATUS_OK)
        graphics_publish(locked_engine, request->window, request->source, locked_engine->presenting_primary);
    else if (record && locked_engine->presenting_primary)
        record->reservation->primary_pending = true;
    locked_engine->presenting = false;
    locked_engine->presenting_primary = false;
    if (locked_engine->waiting_for_present)
        graphics_wake_idle_waiters();
    graphics_unlock();
    return status;
}

static GraphicsMemoryRecord **find_memory_link(GraphicsEngine *engine, GraphicsMemoryExport handle)
{
    GraphicsMemoryRecord **link = &engine->memory_exports;
    while (*link && (*link)->handle != handle)
        link = &(*link)->next;
    return link;
}

static GraphicsMemoryOwner **find_memory_owner(GraphicsMemoryRecord *record, GuestProcess *process)
{
    GraphicsMemoryOwner **link = &record->owners;
    while (*link && (*link)->process != process)
        link = &(*link)->next;
    return link;
}

static RuntimeStatus get_memory_owner(GraphicsMemoryRecord *record, GuestProcess *process)
{
    GraphicsMemoryOwner **link = find_memory_owner(record, process);
    if (!*link) {
        *link = calloc(1, sizeof(**link));
        if (!*link)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        (*link)->process = process;
    }
    if ((*link)->references == SIZE_MAX)
        return RUNTIME_STATUS_LIMIT_REACHED;
    ++(*link)->references;
    return RUNTIME_STATUS_OK;
}

static void free_memory_owner(GraphicsMemoryOwner **link)
{
    GraphicsMemoryOwner *owner = *link;
    *link = owner->next;
    free(owner);
}

static void release_unowned_memory(GraphicsEngine *engine, GraphicsMemoryRecord **link)
{
    GraphicsMemoryRecord *record = *link;
    if (!record->owners) {
        *link = record->next;
        engine->backend.release_memory(engine->backend_context, record->reference);
        free(record);
    }
}

static RuntimeStatus export_memory(GraphicsEngine *engine, GuestProcess *process, uint64_t native_memory,
                                   GraphicsSharedMemory *out_memory)
{
    GraphicsMemoryRecord *record = calloc(1, sizeof(*record));
    if (!record)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    RuntimeStatus status = graphics_next_handle(&record->handle);
    if (status == RUNTIME_STATUS_OK)
        status = get_memory_owner(record, process);
    uint32_t nvmap_id = 0;
    if (status == RUNTIME_STATUS_OK)
        status = engine->backend.export_memory(engine->backend_context, native_memory, &nvmap_id, &record->reference);
    if (status == RUNTIME_STATUS_OK && (!nvmap_id || !record->reference)) {
        if (record->reference)
            engine->backend.release_memory(engine->backend_context, record->reference);
        status = RUNTIME_STATUS_INTERNAL_ERROR;
    }
    if (status == RUNTIME_STATUS_OK) {
        record->next = engine->memory_exports;
        engine->memory_exports = record;
        *out_memory = (GraphicsSharedMemory){.handle = record->handle, .nvmap_id = nvmap_id};
    } else {
        free(record->owners);
        free(record);
    }
    return status;
}

RuntimeStatus graphics_export_memory(RuntimeContext *runtime, GuestProcess *process, uint64_t native_memory,
                                       GraphicsSharedMemory *out_memory)
{
    if (!process || !native_memory || !out_memory)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = engine->backend.export_memory
        ? export_memory(engine, process, native_memory, out_memory) : RUNTIME_STATUS_NOT_SUPPORTED;
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_retain_memory(RuntimeContext *runtime, GuestProcess *process, GraphicsMemoryExport handle)
{
    if (!process || !handle)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GraphicsMemoryRecord *record = *find_memory_link(engine, handle);
    status = record ? get_memory_owner(record, process) : RUNTIME_STATUS_NOT_FOUND;
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_release_memory(RuntimeContext *runtime, GuestProcess *process, GraphicsMemoryExport handle)
{
    if (!process || !handle)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GraphicsMemoryRecord **link = find_memory_link(engine, handle);
    GraphicsMemoryOwner **owner = *link ? find_memory_owner(*link, process) : NULL;
    if (!owner || !*owner) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        if (!--(*owner)->references)
            free_memory_owner(owner);
        release_unowned_memory(engine, link);
    }
    graphics_unlock();
    return status;
}

void graphics_memory_cleanup(GraphicsEngine *engine, GuestProcess *process)
{
    GraphicsMemoryRecord **link = &engine->memory_exports;
    while (*link) {
        GraphicsMemoryRecord *record = *link;
        if (process) {
            GraphicsMemoryOwner **owner = find_memory_owner(record, process);
            if (*owner)
                free_memory_owner(owner);
        } else {
            while (record->owners)
                free_memory_owner(&record->owners);
        }
        if (record->owners)
            link = &record->next;
        else
            release_unowned_memory(engine, link);
    }
}
