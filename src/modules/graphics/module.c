#define _POSIX_C_SOURCE 200809L

#include "graphics_internal.h"
#include "logging.h"

#include <pthread.h>
#include <errno.h>
#include <stdlib.h>
#include <time.h>

static GraphicsEngine active_graphics;
static pthread_mutex_t graphics_lock_state = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t queue_observer_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t graphics_present_idle = PTHREAD_COND_INITIALIZER;
static pthread_cond_t graphics_frame_requested = PTHREAD_COND_INITIALIZER;
static uint64_t next_graphics_handle = 1;
enum { GRAPHICS_PRESENTER_STACK_SIZE = 1024 * 1024 };

GraphicsEngine *graphics_engine(RuntimeContext *runtime)
{
    return runtime && active_graphics.runtime == runtime ? &active_graphics : NULL;
}

RuntimeStatus graphics_lock(RuntimeContext *runtime, GraphicsEngine **out_engine)
{
    if (!runtime)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (pthread_mutex_lock(&graphics_lock_state) != 0)
        return RUNTIME_STATUS_INTERNAL_ERROR;
    *out_engine = graphics_engine(runtime);
    if (!*out_engine) {
        graphics_unlock();
        return RUNTIME_STATUS_NOT_FOUND;
    }
    return RUNTIME_STATUS_OK;
}

static void unlock_mutex(pthread_mutex_t *mutex)
{
    if (pthread_mutex_unlock(mutex) != 0)
        abort();
}

void graphics_unlock(void)
{
    unlock_mutex(&graphics_lock_state);
}

void graphics_relock(void)
{
    if (pthread_mutex_lock(&graphics_lock_state) != 0)
        abort();
}

void graphics_wake_idle_waiters(void)
{
    if (pthread_cond_broadcast(&graphics_present_idle) != 0)
        abort();
}

RuntimeStatus graphics_lock_for_screen_claim(RuntimeContext *runtime, GraphicsEngine **out_engine)
{
    RuntimeStatus status = graphics_lock(runtime, out_engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GraphicsEngine *engine = *out_engine;
    GraphicsDisplay *display = &engine->display;
    if (display->presenter_started && pthread_equal(display->presenter, pthread_self())) {
        graphics_unlock();
        return RUNTIME_STATUS_BUSY;
    }
    if (!display->presenter_stopping &&
        (display->frame_in_flight || display->detach_requested ||
         (display->presenter_started && engine->screen_source == GRAPHICS_SURFACE_NONE && !display->editing))) {
        ++display->screen_claim_waiters;
        while ((display->frame_in_flight || display->detach_requested) && !display->presenter_stopping) {
            if (pthread_cond_wait(&graphics_present_idle, &graphics_lock_state) != 0) {
                status = RUNTIME_STATUS_INTERNAL_ERROR;
                break;
            }
        }
        if (status == RUNTIME_STATUS_OK && display->presenter_started && !display->presenter_stopping &&
            engine->screen_source == GRAPHICS_SURFACE_NONE && !display->editing) {
            display->detach_requested = true;
            if (pthread_cond_signal(&graphics_frame_requested) != 0)
                abort();
            graphics_wake_idle_waiters();
            while (display->detach_requested && !display->presenter_stopping) {
                if (pthread_cond_wait(&graphics_present_idle, &graphics_lock_state) != 0) {
                    status = RUNTIME_STATUS_INTERNAL_ERROR;
                    break;
                }
            }
        }
        if (!--display->screen_claim_waiters)
            graphics_wake_idle_waiters();
    }
    if (display->presenter_stopping)
        status = RUNTIME_STATUS_BUSY;
    if (status != RUNTIME_STATUS_OK)
        graphics_unlock();
    return status;
}

RuntimeStatus graphics_wait_for_framebuffer(GraphicsEngine *engine)
{
    while (engine->display.editing) {
        if (pthread_equal(engine->display.editor, pthread_self()))
            return RUNTIME_STATUS_BUSY;
        if (pthread_cond_wait(&graphics_present_idle, &graphics_lock_state) != 0)
            return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    return RUNTIME_STATUS_OK;
}

static int wait_for_display_frame(const GraphicsDisplayOverlay *overlay)
{
    uint32_t milliseconds = overlay->refresh_interval_ms ? overlay->refresh_interval_ms(overlay->context) : 0;
    if (!milliseconds)
        return pthread_cond_wait(&graphics_frame_requested, &graphics_lock_state);
    enum { MILLISECONDS_PER_SECOND = 1000, NANOSECONDS_PER_MILLISECOND = 1000000, NANOSECONDS_PER_SECOND = 1000000000 };
    struct timespec deadline;
    if (clock_gettime(CLOCK_REALTIME, &deadline) != 0)
        return errno;
    deadline.tv_sec += milliseconds / MILLISECONDS_PER_SECOND;
    deadline.tv_nsec += (long)(milliseconds % MILLISECONDS_PER_SECOND) * NANOSECONDS_PER_MILLISECOND;
    if (deadline.tv_nsec >= NANOSECONDS_PER_SECOND) {
        ++deadline.tv_sec;
        deadline.tv_nsec -= NANOSECONDS_PER_SECOND;
    }
    return pthread_cond_timedwait(&graphics_frame_requested, &graphics_lock_state, &deadline);
}

static void *present_display_frames(void *context)
{
    GraphicsEngine *engine = context;
    GraphicsDisplay *display = &engine->display;
    graphics_relock();
    while (!display->presenter_stopping) {
        if (display->detach_requested) {
#if defined(__SWITCH__)
            graphics_switch_compositor_detach(display);
#endif
            display->detach_requested = false;
            graphics_wake_idle_waiters();
            continue;
        }
        if (display->screen_claim_waiters) {
            if (pthread_cond_wait(&graphics_present_idle, &graphics_lock_state) != 0)
                abort();
            continue;
        }
        while (!display->frame_requested && !display->detach_requested && !display->presenter_stopping) {
            int error = wait_for_display_frame(&display->overlay);
            if (error == ETIMEDOUT)
                break;
            if (error != 0)
                abort();
        }
        if (display->presenter_stopping)
            break;
        if (display->detach_requested)
            continue;
        display->frame_requested = false;
        display->frame_in_flight = true;
        const GraphicsDisplayOverlay *overlay = display->overlay.draw ? &display->overlay : NULL;
        display->present_status = graphics_present_display(engine, overlay);
        display->frame_in_flight = false;
        graphics_wake_idle_waiters();
        if (display->present_status != RUNTIME_STATUS_OK)
            (void)logging_write(engine->runtime, "graphics: display presentation failed");
    }
#if defined(__SWITCH__)
    graphics_switch_compositor_detach(display);
#endif
    display->detach_requested = false;
    graphics_wake_idle_waiters();
    graphics_unlock();
    return NULL;
}

void graphics_request_frame(GraphicsEngine *engine)
{
    GraphicsDisplay *display = &engine->display;
    if (!display->presenter_started || display->presenter_stopping)
        return;
    display->frame_requested = true;
    if (pthread_cond_signal(&graphics_frame_requested) != 0)
        abort();
}

RuntimeStatus graphics_start_presenter(GraphicsEngine *engine, const GraphicsDisplayOverlay *overlay)
{
    GraphicsDisplay *display = &engine->display;
    if (!engine->backend.open_framebuffer)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    if (!display->presenter_started) {
        pthread_attr_t attributes;
        if (pthread_attr_init(&attributes) != 0)
            return RUNTIME_STATUS_INTERNAL_ERROR;
        int error = pthread_attr_setstacksize(&attributes, GRAPHICS_PRESENTER_STACK_SIZE);
        if (!error)
            error = pthread_create(&display->presenter, &attributes, present_display_frames, engine);
        if (pthread_attr_destroy(&attributes) != 0)
            abort();
        if (error)
            return RUNTIME_STATUS_INTERNAL_ERROR;
        display->overlay = overlay ? *overlay : (GraphicsDisplayOverlay){0};
        display->presenter_started = true;
        display->compositor_enabled = true;
        display->dirty = true;
        graphics_request_frame(engine);
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus graphics_compositor_present_now(RuntimeContext *runtime)
{
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GraphicsDisplay *display = &engine->display;
    if (!display->presenter_started || display->presenter_stopping)
        status = RUNTIME_STATUS_NOT_SUPPORTED;
    else {
        graphics_request_frame(engine);
        while ((display->frame_requested || display->frame_in_flight) && !display->presenter_stopping) {
            if (pthread_cond_wait(&graphics_present_idle, &graphics_lock_state) != 0) {
                graphics_unlock();
                return RUNTIME_STATUS_INTERNAL_ERROR;
            }
        }
        status = display->presenter_stopping ? RUNTIME_STATUS_BUSY : display->present_status;
    }
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_compositor_set_vsync(RuntimeContext *runtime, bool enabled)
{
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status == RUNTIME_STATUS_OK) {
        if (engine->display.vsync_disabled == enabled) {
            engine->display.vsync_disabled = !enabled;
            engine->display.dirty = true;
            graphics_request_frame(engine);
        }
        graphics_unlock();
    }
    return status;
}

RuntimeStatus graphics_next_handle(uint64_t *out_handle)
{
    if (!next_graphics_handle)
        return RUNTIME_STATUS_LIMIT_REACHED;
    *out_handle = next_graphics_handle++;
    return RUNTIME_STATUS_OK;
}

static bool backend_valid(const GraphicsBackendOps *operations)
{
    return (!operations->acquire_window == !operations->release_window) &&
        (!operations->get_window == !operations->acquire_window) &&
        (!operations->create_swapchain == !operations->destroy_swapchain) &&
        (!operations->export_memory == !operations->release_memory) &&
        (!operations->open_framebuffer == !operations->begin_framebuffer) &&
        (!operations->open_framebuffer == !operations->end_framebuffer) &&
        (!operations->open_framebuffer == !operations->close_framebuffer);
}

RuntimeStatus graphics_set_backend(RuntimeContext *runtime, const GraphicsBackendOps *operations,
                                    void *context)
{
    if (operations && !backend_valid(operations))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (engine->reservations || engine->memory_exports || engine->native_window || engine->presenting ||
        engine->display.framebuffer_open || engine->display.compositor_enabled || engine->display.editing) {
        graphics_unlock();
        return RUNTIME_STATUS_BUSY;
    }
    engine->backend = operations ? *operations : graphics_platform_backend;
    engine->backend_context = operations ? context : NULL;
    graphics_unlock();
    return RUNTIME_STATUS_OK;
}

RuntimeStatus graphics_set_window_surface_observer(RuntimeContext *runtime,
                                                     const GraphicsWindowSurfaceObserver *observer)
{
    if (observer && (!observer->suspend_compositor != !observer->resume_compositor))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (observer && (engine->native_window || engine->presenting)) {
        graphics_unlock();
        return RUNTIME_STATUS_BUSY;
    }
    engine->surface_observer = observer ? *observer : (GraphicsWindowSurfaceObserver){0};
    graphics_unlock();
    return RUNTIME_STATUS_OK;
}

RuntimeStatus graphics_set_queue_observer(RuntimeContext *runtime, const GraphicsQueueObserver *observer)
{
    GraphicsEngine *engine = graphics_engine(runtime);
    if (!engine)
        return runtime ? RUNTIME_STATUS_NOT_FOUND : RUNTIME_STATUS_INVALID_ARGUMENT;
    if (observer && !observer->queue_created)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (pthread_mutex_lock(&queue_observer_lock) != 0)
        return RUNTIME_STATUS_INTERNAL_ERROR;
    engine->queue_observer = observer ? *observer : (GraphicsQueueObserver){0};
    unlock_mutex(&queue_observer_lock);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus graphics_mesa_queue_created(RuntimeContext *runtime, const GraphicsMesaQueue *queue)
{
    GraphicsEngine *engine = graphics_engine(runtime);
    if (!engine)
        return runtime ? RUNTIME_STATUS_NOT_FOUND : RUNTIME_STATUS_INVALID_ARGUMENT;
    if (!queue || !queue->queue || !queue->worker_count)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (pthread_mutex_lock(&queue_observer_lock) != 0)
        return RUNTIME_STATUS_INTERNAL_ERROR;
    if (engine->queue_observer.queue_created)
        engine->queue_observer.queue_created(engine->queue_observer.context, queue);
    unlock_mutex(&queue_observer_lock);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus graphics_submit_hot(RuntimeContext *runtime, const void *commands, size_t command_size)
{
    if (!runtime || !commands || command_size != sizeof(GraphicsSubmitRequest))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    const GraphicsSubmitRequest *request = commands;
    if (!request->queue || (request->submission_count && !request->native_submissions))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine = graphics_engine(runtime);
    if (!engine)
        return RUNTIME_STATUS_NOT_FOUND;
    if (!engine->backend.submit)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    return engine->backend.submit(engine->backend_context, request);
}

RuntimeStatus graphics_present_hot(RuntimeContext *runtime, void *request)
{
    return graphics_present(runtime, request);
}

static int initialize_graphics(RuntimeContext *runtime)
{
    if (active_graphics.runtime)
        return RUNTIME_STATUS_BUSY;
    active_graphics.runtime = runtime;
    active_graphics.backend = graphics_platform_backend;
    return RUNTIME_STATUS_OK;
}

static int register_graphics_handlers(ServerBus *bus, HotPath *hot_path)
{
    (void)bus;
    const GraphicsHotPath operations = {
        .submit = graphics_submit_hot,
        .present = graphics_present_hot
    };
    return hot_path_register_graphics(hot_path, &operations);
}

static void graphics_process_exited(RuntimeContext *runtime, GuestProcess *process)
{
    GraphicsEngine *engine;
    if (graphics_lock(runtime, &engine) != RUNTIME_STATUS_OK) {
        (void)logging_write(runtime, "graphics: lock failed during guest process exit");
        return;
    }
    while (engine->presenting && engine->screen.window.process == process) {
        engine->waiting_for_present = true;
        int wait_status = pthread_cond_wait(&graphics_present_idle, &graphics_lock_state);
        engine->waiting_for_present = false;
        if (wait_status != 0) {
            graphics_unlock();
            (void)logging_write(runtime, "graphics: presentation wait failed during guest process exit");
            return;
        }
    }
    graphics_surface_cleanup(engine, process);
    graphics_memory_cleanup(engine, process);
    graphics_unlock();
}

static void shutdown_graphics(RuntimeContext *runtime)
{
    GraphicsEngine *engine;
    if (graphics_lock(runtime, &engine) != RUNTIME_STATUS_OK) {
        (void)logging_write(runtime, "graphics: lock failed during shutdown");
        return;
    }
    if (engine->display.presenter_started) {
        graphics_request_frame(engine);
        engine->display.presenter_stopping = true;
        graphics_wake_idle_waiters();
        pthread_t presenter = engine->display.presenter;
        graphics_unlock();
        if (pthread_join(presenter, NULL) != 0 || graphics_lock(runtime, &engine) != RUNTIME_STATUS_OK)
            abort();
        while (engine->display.screen_claim_waiters) {
            if (pthread_cond_wait(&graphics_present_idle, &graphics_lock_state) != 0)
                abort();
        }
    }
    graphics_surface_cleanup(engine, NULL);
    graphics_memory_cleanup(engine, NULL);
    graphics_display_cleanup(engine);
    *engine = (GraphicsEngine){0};
    graphics_unlock();
}

static const char *const graphics_dependencies[] = {"memory", "synchronization", "logging", NULL};

const RuntimeModule graphics_module = {
    .name = "graphics",
    .dependencies = graphics_dependencies,
    .initialize = initialize_graphics,
    .register_handlers = register_graphics_handlers,
    .on_process_exited = graphics_process_exited,
    .shutdown = shutdown_graphics
};

CARAFE_REGISTER_MODULE(graphics_module);
