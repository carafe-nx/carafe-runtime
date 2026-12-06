#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "logging.h"
#include "named_pipes.h"
#include "protocol_internal.h"
#include "windowing.h"
#include "hid_devices.h"
#include "wine_bridge_internal.h"

typedef struct WineBridgeState {
    RuntimeContext *runtime;
    size_t device_count;
    bool surface_observer;
    bool diagnostic_provider;
    bool input_observer;
    GuestProcess *surface_owner;
    WindowingSurface surface;
#if CARAFE_ENABLE_OVERLAY
    Overlay *overlay;
    const char *overlay_roots[OVERLAY_LAYER_ROMFS + 1];
#endif
#if CARAFE_ENABLE_ORCHESTRATOR
    bool queue_observer;
    size_t mesa_queues;
    size_t mesa_workers;
#endif
} WineBridgeState;

static WineBridgeState bridge;
static pthread_mutex_t bridge_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic(RuntimeContext *) active_runtime;
static _Atomic(GuestProcess *) root_process;

RuntimeContext *wine_bridge_active_runtime(void)
{
    return atomic_load_explicit(&active_runtime, memory_order_acquire);
}

GuestProcess *wine_bridge_current_process(void)
{
    WineBridgeConnection *connection = wine_bridge_current_connection();
    return connection ? connection->process : atomic_load_explicit(&root_process, memory_order_acquire);
}

RuntimeStatus wine_bridge_publish_desktop_locator(WineBridgeConnection *connection, ServerHandle desktop,
                                                  WineBridgeDesktopLocator locator)
{
    if (!connection)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return windowing_set_desktop_locator(connection->runtime, connection->process, desktop,
                                         (WindowingDesktopLocator){locator.id, locator.offset});
}

static RuntimeStatus locate_desktop(void *context, GuestProcess *process, ServerHandle desktop,
                                    WineBridgeDesktopLocator *out_locator)
{
    WineBridgeConnection *connection = context;
    WindowingDesktopLocator locator;
    RuntimeStatus status = windowing_ensure_desktop_locator(connection->runtime, process, desktop, &locator);
    if (status == RUNTIME_STATUS_OK)
        *out_locator = (WineBridgeDesktopLocator){locator.id, locator.offset};
    return status;
}

void wine_bridge_release_completion(WineBridgeConnection *connection)
{
    IoCompletionReservation *reservation = connection->completion_reservation;
    connection->completion_reservation = NULL;
    connection->completion_port = 0;
    io_completion_reservation_release(reservation);
}

static RuntimeStatus reserve_completion(void *context, GuestProcess *process, uint32_t thread_id, ServerHandle port,
                                         ServerObject **out_waitable)
{
    WineBridgeConnection *connection = context;
    if (!thread_id)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (connection->completion_port != port) {
        IoCompletionReservation *reservation;
        RuntimeStatus status = async_io_reserve_completion(connection->runtime, process, port, &reservation);
        if (status != RUNTIME_STATUS_OK)
            return status;
        wine_bridge_release_completion(connection);
        connection->completion_reservation = reservation;
        connection->completion_port = port;
    }
    ServerObject *waitable = io_completion_reservation_waitable(connection->completion_reservation);
    RuntimeStatus status = server_object_retain(waitable);
    if (status == RUNTIME_STATUS_OK)
        *out_waitable = waitable;
    return status;
}

static RuntimeStatus take_completion(void *context, GuestProcess *process, uint32_t thread_id,
                                     IoCompletionPacket *out_packet)
{
    (void)process;
    (void)thread_id;
    WineBridgeConnection *connection = context;
    if (!connection->completion_reservation)
        return RUNTIME_STATUS_NOT_FOUND;
    IoCompletionWait wait;
    RuntimeStatus status = io_completion_reservation_take(connection->completion_reservation, out_packet, &wait);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (wait != IO_COMPLETION_TIMED_OUT)
        wine_bridge_release_completion(connection);
    return wait == IO_COMPLETION_PACKET ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_FOUND;
}

void wine_bridge_bind_session(WineBridgeConnection *connection)
{
    connection->session = (WineBridgeSessionOps){
        .desktop_locator = locate_desktop, .wait_completion = reserve_completion, .take_completion = take_completion
    };
    connection->session_context = connection;
}

static void lock_bridge(void)
{
    if (pthread_mutex_lock(&bridge_lock) != 0)
        abort();
}

static void unlock_bridge(void)
{
    if (pthread_mutex_unlock(&bridge_lock) != 0)
        abort();
}

RuntimeStatus wine_bridge_file_status(FileSystemStatus status)
{
    switch (status) {
    case FILE_SYSTEM_SUCCESS: return RUNTIME_STATUS_OK;
    case FILE_SYSTEM_NO_MEMORY: return RUNTIME_STATUS_OUT_OF_MEMORY;
    case FILE_SYSTEM_NAME_COLLISION: return RUNTIME_STATUS_ALREADY_EXISTS;
    case FILE_SYSTEM_NAME_NOT_FOUND:
    case FILE_SYSTEM_PATH_NOT_FOUND: return RUNTIME_STATUS_NOT_FOUND;
    case FILE_SYSTEM_INVALID_PARAMETER:
    case FILE_SYSTEM_NAME_INVALID: return RUNTIME_STATUS_INVALID_ARGUMENT;
    case FILE_SYSTEM_ACCESS_DENIED: return RUNTIME_STATUS_PERMISSION_DENIED;
    case FILE_SYSTEM_SHARING_VIOLATION: return RUNTIME_STATUS_BUSY;
    case FILE_SYSTEM_NOT_SUPPORTED: return RUNTIME_STATUS_NOT_SUPPORTED;
    default: return RUNTIME_STATUS_IO_ERROR;
    }
}

static void report_cleanup(RuntimeContext *runtime, RuntimeStatus status, const char *operation)
{
    if (status == RUNTIME_STATUS_OK || status == RUNTIME_STATUS_NOT_FOUND)
        return;
    char message[160];
    (void)snprintf(message, sizeof(message), "wine_bridge: %s (%s)", operation, runtime_status_to_string(status));
    if (logging_write(runtime, message) != RUNTIME_STATUS_OK)
        (void)fprintf(stderr, "%s\n", message);
}

WineBridgeNtStatus wine_bridge_file_descriptor(WineBridgeConnection *connection, const WireHandle *handle,
                                                uint32_t cookie, WireGetHandleFdReply *reply)
{
    if (handle->hid)
        return WIRE_STATUS_BAD_DEVICE_TYPE;
    FileSystemDescriptor file;
    FileSystemStatus status = file_system_export_descriptor(connection->runtime, connection->process,
                                                            handle->native, 0, false, &file);
    if (status == FILE_SYSTEM_FILE_IS_A_DIRECTORY)
        return WIRE_STATUS_BAD_DEVICE_TYPE;
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    RuntimeStatus queued = wine_bridge_queue_fd(connection, cookie, file.descriptor);
    if (queued != RUNTIME_STATUS_OK) {
        if (close(file.descriptor))
            report_cleanup(connection->runtime, RUNTIME_STATUS_IO_ERROR, "close unqueued file descriptor");
        return wire_status(queued);
    }
    reply->type = WINE_BRIDGE_FD_FILE;
    reply->access = handle->access & file.access;
    reply->options = file.options;
    return FILE_SYSTEM_SUCCESS;
}

static WindowingSurfaceKind windowing_surface_kind(GraphicsSurfaceSource source)
{
    switch (source) {
    case GRAPHICS_SURFACE_GDI: return WINDOWING_SURFACE_GDI;
    case GRAPHICS_SURFACE_OPENGL: return WINDOWING_SURFACE_OPENGL;
    case GRAPHICS_SURFACE_VULKAN: return WINDOWING_SURFACE_VULKAN;
    default: return 0;
    }
}

static RuntimeStatus withdraw_surface(WineBridgeState *state)
{
    if (!state->surface_owner)
        return RUNTIME_STATUS_OK;
    RuntimeStatus status = windowing_withdraw_surface(state->runtime, state->surface_owner, &state->surface);
    state->surface_owner = NULL;
    state->surface = (WindowingSurface){0};
    return status;
}

static void publish_window_surface(void *context, const GraphicsPublication *publication)
{
    WineBridgeState *state = context;
    lock_bridge();
    RuntimeStatus withdrawn = withdraw_surface(state);
    WindowingSurfaceKind kind = windowing_surface_kind(publication->source);
    RuntimeStatus published = RUNTIME_STATUS_OK;
    if (kind && publication->window.process && publication->window.id) {
        uint64_t generation;
        published = windowing_publish_surface(state->runtime, publication->window.process, publication->window.id,
                                              kind, publication->window.id, &generation);
        if (published == RUNTIME_STATUS_OK) {
            state->surface_owner = publication->window.process;
            state->surface = (WindowingSurface){
                .process_id = processes_guest_process_id(publication->window.process),
                .window = publication->window.id, .kind = kind, .token = publication->window.id,
                .publication = generation
            };
        }
    }
    unlock_bridge();
    report_cleanup(state->runtime, withdrawn, "withdraw surface");
    report_cleanup(state->runtime, published, "publish surface");
}

static RuntimeStatus collect_runtime_snapshot(void *context, LoggingDiagnosticEmit emit, void *emit_context)
{
    WineBridgeState *state = context;
    MemoryNativeHeapStats stats;
    RuntimeStatus status = memory_native_heap_stats(state->runtime, &stats);
    if (status != RUNTIME_STATUS_OK)
        return status;
    char line[160];
    (void)snprintf(line, sizeof(line), "memory backing=%zu peak=%zu", stats.backing_bytes, stats.peak_backing_bytes);
    status = emit(emit_context, line);
#if CARAFE_ENABLE_ORCHESTRATOR
    if (status == RUNTIME_STATUS_OK) {
        lock_bridge();
        size_t queues = state->mesa_queues;
        size_t workers = state->mesa_workers;
        unlock_bridge();
        (void)snprintf(line, sizeof(line), "mesa queue registrations=%zu workers=%zu", queues, workers);
        status = emit(emit_context, line);
    }
#endif
    return status;
}

#if CARAFE_ENABLE_ORCHESTRATOR
static void observe_mesa_queue(void *context, const GraphicsMesaQueue *queue)
{
    WineBridgeState *state = context;
    lock_bridge();
    if (state->mesa_queues < SIZE_MAX)
        ++state->mesa_queues;
    if (queue->worker_count <= SIZE_MAX - state->mesa_workers)
        state->mesa_workers += queue->worker_count;
    unlock_bridge();
}

RuntimeStatus wine_bridge_thread_created(RuntimeContext *runtime,
                                          const OrchestratorThreadRegistration *registration)
{
    Orchestrator *orchestrator = orchestrator_runtime_instance(runtime);
    if (!orchestrator)
        return RUNTIME_STATUS_NOT_FOUND;
    return orchestrator_thread_created(orchestrator, registration);
}

RuntimeStatus wine_bridge_thread_exited(RuntimeContext *runtime, OrchestratorThreadId thread_id)
{
    Orchestrator *orchestrator = orchestrator_runtime_instance(runtime);
    return orchestrator ? orchestrator_thread_exited(orchestrator, thread_id) : RUNTIME_STATUS_NOT_FOUND;
}

RuntimeStatus wine_bridge_mesa_worker_registered(RuntimeContext *runtime, OrchestratorThreadId thread_id,
                                                 OrchestratorThreadRole role)
{
    Orchestrator *orchestrator = orchestrator_runtime_instance(runtime);
    if (!orchestrator)
        return RUNTIME_STATUS_NOT_FOUND;
    return orchestrator_mesa_queue_registered(orchestrator, thread_id, role);
}
#endif

#if CARAFE_ENABLE_OVERLAY
static FileSystemStatus resolve_overlay(void *context, GuestProcess *process, char drive, const char *relative,
                                        bool modifying, char *out_path, size_t capacity)
{
    (void)process;
    const WineBridgeState *state = context;
    if (drive != 'C' || !*relative)
        return FILE_SYSTEM_NOT_SUPPORTED;
    OverlayLayer layer;
    RuntimeStatus status = overlay_resolve(state->overlay, relative, &layer);
    if (status == RUNTIME_STATUS_NOT_FOUND)
        return FILE_SYSTEM_NAME_NOT_FOUND;
    if (status != RUNTIME_STATUS_OK)
        return wine_bridge_runtime_to_ntstatus(status);
    if (modifying && layer != OVERLAY_LAYER_SAVES)
        return FILE_SYSTEM_ACCESS_DENIED;
    int length = snprintf(out_path, capacity, "%s/%s", state->overlay_roots[layer], relative);
    return length < 0 || (size_t)length >= capacity ? FILE_SYSTEM_NAME_TOO_LONG : FILE_SYSTEM_SUCCESS;
}

RuntimeStatus wine_bridge_mount_overlay(RuntimeContext *runtime, Overlay *overlay,
                                         const char *saves_root, const char *sdmc_root, const char *romfs_root)
{
    if (!runtime || bridge.runtime != runtime || !overlay || !saves_root || !sdmc_root || !romfs_root)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (bridge.overlay)
        return RUNTIME_STATUS_ALREADY_EXISTS;
    static const FileSystemOverlayProvider provider = { .resolve = resolve_overlay };
    bridge.overlay = overlay;
    bridge.overlay_roots[OVERLAY_LAYER_SAVES] = saves_root;
    bridge.overlay_roots[OVERLAY_LAYER_SDMC] = sdmc_root;
    bridge.overlay_roots[OVERLAY_LAYER_ROMFS] = romfs_root;
    RuntimeStatus status = wine_bridge_file_status(file_system_register_overlay(runtime, &provider, &bridge));
    if (status != RUNTIME_STATUS_OK)
        bridge.overlay = NULL;
    return status;
}

RuntimeStatus wine_bridge_unmount_overlay(RuntimeContext *runtime)
{
    if (!runtime || bridge.runtime != runtime || !bridge.overlay)
        return RUNTIME_STATUS_NOT_FOUND;
    RuntimeStatus status = wine_bridge_file_status(file_system_unregister_overlay(runtime, &bridge));
    if (status == RUNTIME_STATUS_OK)
        bridge.overlay = NULL;
    return status;
}
#endif

static void disconnect_modules(RuntimeContext *runtime)
{
    atomic_store_explicit(&active_runtime, NULL, memory_order_release);
    atomic_store_explicit(&root_process, NULL, memory_order_release);
    if (bridge.input_observer)
        report_cleanup(runtime, windowing_observe_input(runtime, NULL), "detach HID input observer");
    report_cleanup(runtime, wine_bridge_fd_shutdown(runtime), "close runtime descriptors");
    wine_bridge_protocol_shutdown(runtime);
#if CARAFE_ENABLE_OVERLAY
    if (bridge.overlay)
        report_cleanup(runtime, wine_bridge_unmount_overlay(runtime), "unmount overlay");
#endif
#if CARAFE_ENABLE_ORCHESTRATOR
    if (bridge.queue_observer)
        report_cleanup(runtime, graphics_set_queue_observer(runtime, NULL), "detach queue observer");
#endif
    if (bridge.diagnostic_provider)
        report_cleanup(runtime, logging_unregister_provider(runtime, LOGGING_DIAGNOSTIC_BENCHMARK),
                       "detach diagnostic provider");
    if (bridge.surface_observer)
        report_cleanup(runtime, graphics_set_window_surface_observer(runtime, NULL), "detach surface observer");
    report_cleanup(runtime, withdraw_surface(&bridge), "withdraw surface");
    while (bridge.device_count) {
        RuntimeStatus status = wine_bridge_file_status(wine_bridge_unregister_device(runtime, --bridge.device_count));
        report_cleanup(runtime, status, "unregister device");
    }
    bridge = (WineBridgeState){0};
}

static void report_raw_input_error(void *runtime, RuntimeStatus status)
{
    report_cleanup(runtime, status, "queue raw gamepad input");
}

static RuntimeStatus connect_modules(RuntimeContext *runtime)
{
    for (; bridge.device_count < WINE_BRIDGE_DEVICE_COUNT; ++bridge.device_count) {
        RuntimeStatus status = wine_bridge_file_status(wine_bridge_register_device(runtime, bridge.device_count));
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    const WindowingInputObserver input_observer = {.gamepad_changed = wine_hid_observe_pad, .context = runtime,
                                                   .raw_input_failed = report_raw_input_error};
    RuntimeStatus status = windowing_observe_input(runtime, &input_observer);
    if (status != RUNTIME_STATUS_OK)
        return status;
    bridge.input_observer = true;
    const GraphicsWindowSurfaceObserver surface_observer = {.published = publish_window_surface, .context = &bridge};
    status = graphics_set_window_surface_observer(runtime, &surface_observer);
    if (status != RUNTIME_STATUS_OK)
        return status;
    bridge.surface_observer = true;
    status = logging_register_provider(runtime, LOGGING_DIAGNOSTIC_BENCHMARK, collect_runtime_snapshot, &bridge);
    if (status != RUNTIME_STATUS_OK)
        return status;
    bridge.diagnostic_provider = true;
#if CARAFE_ENABLE_ORCHESTRATOR
    const GraphicsQueueObserver queue_observer = {.queue_created = observe_mesa_queue, .context = &bridge};
    status = graphics_set_queue_observer(runtime, &queue_observer);
    bridge.queue_observer = status == RUNTIME_STATUS_OK;
#endif
    return status;
}

RuntimeStatus wine_bridge_wire_modules(RuntimeContext *runtime)
{
    if (!runtime)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (bridge.runtime)
        return bridge.runtime == runtime ? RUNTIME_STATUS_OK : RUNTIME_STATUS_BUSY;
    bridge.runtime = runtime;
    RuntimeStatus status = connect_modules(runtime);
    if (status == RUNTIME_STATUS_OK)
        atomic_store_explicit(&active_runtime, runtime, memory_order_release);
    else
        disconnect_modules(runtime);
    return status;
}

RuntimeStatus wine_bridge_bind_process(RuntimeContext *runtime, GuestProcess *process,
                                       const AsyncDeliveryOps *delivery, void *delivery_context)
{
    if (!runtime || runtime != bridge.runtime || !process)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    uint32_t process_id = processes_guest_process_id(process);
    GuestProcessRecord record;
    RuntimeStatus status = processes_guest_process_query(runtime, process_id, GUEST_CURRENT_PROCESS_HANDLE, &record);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (record.phase != GUEST_PROCESS_CREATED || record.live_threads)
        return RUNTIME_STATUS_BUSY;
    status = async_io_bind_process(runtime, process, process_id, delivery, delivery_context);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = named_pipes_bind_process(runtime, process, process_id);
    if (status == RUNTIME_STATUS_OK)
        status = networking_bind_process(runtime, process, process_id);
    if (status == RUNTIME_STATUS_OK)
        status = windowing_bind_process(runtime, process, process_id);
    if (status == RUNTIME_STATUS_OK)
        status = wine_bridge_protocol_bind_delivery(runtime, process, delivery, delivery_context);
    if (status == RUNTIME_STATUS_OK) {
        if (!record.parent_process_id)
            atomic_store_explicit(&root_process, process, memory_order_release);
        return status;
    }
    RuntimeStatus cleanup = processes_guest_process_destroy_failed(runtime, process_id,
                                                                   wine_bridge_runtime_to_ntstatus(status));
    return cleanup == RUNTIME_STATUS_OK ? status : cleanup;
}

static int initialize_bridge(RuntimeContext *runtime)
{
    return wine_bridge_wire_modules(runtime);
}

static RuntimeStatus dispatch_ioctl(RuntimeContext *runtime, GuestProcess *process,
                                    const ServerRequest *request, ServerReply *reply)
{
    NamedPipeIoctlRequest input;
    NamedPipeIoctlReply output;
    if (request->size != sizeof(input) || reply->capacity < sizeof(output))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    memcpy(&input, request->data, sizeof(input));
    RuntimeStatus status = named_pipes_ioctl(runtime, process, &input, &output);
    if (status == RUNTIME_STATUS_OK) {
        memcpy(reply->data, &output, sizeof(output));
        reply->size = sizeof(output);
    }
    return status;
}

static int register_bridge_handlers(ServerBus *bus, HotPath *hot_path)
{
    (void)hot_path;
    return server_bus_register_handler(bus, NAMED_PIPE_OPCODE_IOCTL, dispatch_ioctl);
}

static void release_process_bridge_state(RuntimeContext *runtime, GuestProcess *process)
{
    GuestProcess *expected = process;
    bool root = atomic_compare_exchange_strong_explicit(&root_process, &expected, NULL,
                                                        memory_order_release, memory_order_relaxed);
    report_cleanup(runtime, wine_bridge_fd_process_exit(process), "close process descriptors");
    wine_bridge_protocol_process_exit(process);
    if (root) {
        GuestMemoryContext *memory;
        if (memory_context_get(runtime, NULL, &memory) == RUNTIME_STATUS_OK)
            memory_mapping_clear_views(memory);
    }
    lock_bridge();
    RuntimeStatus status = bridge.surface_owner == process ? withdraw_surface(&bridge) : RUNTIME_STATUS_OK;
    unlock_bridge();
    report_cleanup(runtime, status, "withdraw process surface");
}

static const char *const dependencies[] = {
    "async_io", "audio", "file_system", "graphics", "logging", "memory", "named_pipes",
    "networking", "processes", "registry", "synchronization", "translation", "windowing",
#if CARAFE_ENABLE_CONFIG
    "config",
#endif
#if CARAFE_ENABLE_OVERLAY
    "overlay",
#endif
#if CARAFE_ENABLE_ORCHESTRATOR
    "orchestrator",
#endif
    NULL
};

const RuntimeModule carafe_wine_bridge_module = {
    .name = "wine_bridge",
    .dependencies = dependencies,
    .initialize = initialize_bridge,
    .register_handlers = register_bridge_handlers,
    .on_process_exited = release_process_bridge_state,
    .shutdown = disconnect_modules
};

CARAFE_REGISTER_MODULE(carafe_wine_bridge_module);
