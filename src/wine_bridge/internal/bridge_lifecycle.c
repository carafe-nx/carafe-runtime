#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "logging.h"
#include "named_pipes.h"
#include "windowing.h"
#include "wine_bridge_internal.h"

#if CARAFE_ENABLE_CONFIG
#include "config.h"
#endif

typedef struct WineBridgeState {
    RuntimeContext *runtime;
    size_t device_count;
    bool surface_observer;
    bool diagnostic_provider;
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

#if defined(__ELF__)
extern RuntimeStatus wine_bridge_run_frontend(RuntimeContext *runtime, int argc, char **argv)
    __attribute__((weak));
#endif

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

static RuntimeStatus connect_modules(RuntimeContext *runtime)
{
    for (; bridge.device_count < WINE_BRIDGE_DEVICE_COUNT; ++bridge.device_count) {
        RuntimeStatus status = wine_bridge_file_status(wine_bridge_register_device(runtime, bridge.device_count));
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    const GraphicsWindowSurfaceObserver surface_observer = {.published = publish_window_surface, .context = &bridge};
    RuntimeStatus status = graphics_set_window_surface_observer(runtime, &surface_observer);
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
    if (status != RUNTIME_STATUS_OK)
        disconnect_modules(runtime);
    return status;
}

#if CARAFE_ENABLE_CONFIG
static RuntimeStatus apply_config(RuntimeContext *runtime)
{
    CarafeConfig *config = malloc(sizeof(*config));
    if (!config)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    RuntimeStatus status = config_load(NULL, config);
    if (status == RUNTIME_STATUS_OK)
        status = windowing_set_keyboard_mouse_mode(runtime, config->input.mode == CARAFE_CONFIG_INPUT_KEYBOARD_MOUSE);
    free(config);
    return status;
}
#endif

RuntimeStatus wine_bridge_start(RuntimeContext *runtime, int argc, char **argv)
{
    if (argc < 0 || (argc && !argv))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RuntimeStatus status = wine_bridge_wire_modules(runtime);
#if CARAFE_ENABLE_CONFIG
    if (status == RUNTIME_STATUS_OK)
        status = apply_config(runtime);
#endif
#if defined(__ELF__)
    if (status == RUNTIME_STATUS_OK && wine_bridge_run_frontend)
        status = wine_bridge_run_frontend(runtime, argc, argv);
#endif
    return status;
}

RuntimeStatus wine_bridge_bind_process(RuntimeContext *runtime, GuestProcess *process,
                                       const AsyncDeliveryOps *delivery, void *delivery_context)
{
    if (!runtime || runtime != bridge.runtime || !process)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    uint32_t process_id = processes_guest_process_id(process);
    RuntimeStatus status = async_io_bind_process(runtime, process, process_id, delivery, delivery_context);
    if (status == RUNTIME_STATUS_OK)
        status = named_pipes_bind_process(runtime, process, process_id);
    if (status == RUNTIME_STATUS_OK)
        status = networking_bind_process(runtime, process, process_id);
    if (status == RUNTIME_STATUS_OK)
        status = windowing_bind_process(runtime, process, process_id);
    return status;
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

static void release_process_surface(RuntimeContext *runtime, GuestProcess *process)
{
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
    .on_process_exited = release_process_surface,
    .shutdown = disconnect_modules
};

CARAFE_REGISTER_MODULE(carafe_wine_bridge_module);
