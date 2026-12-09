#include "graphics.h"
#include "logging.h"
#include "memory.h"
#include "runtime.h"
#include "synchronization.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(condition) do { if (!(condition)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); exit(EXIT_FAILURE); } } while (0)
#define CHECK_OK(operation) CHECK((operation) == RUNTIME_STATUS_OK)

enum {
    WINDOW_WIDTH = 1280,
    WINDOW_HEIGHT = 720,
    NATIVE_DEVICE = 11,
    NATIVE_QUEUE = 12,
    FIRST_NATIVE_SWAPCHAIN = 100,
    EXPORTED_NVMAP = 32,
    OBSERVER_HISTORY_CAPACITY = 16
};

struct GuestProcess {
    unsigned int identity;
};

typedef struct FakeGraphics {
    RuntimeContext *runtime;
    GraphicsPublication publications[OBSERVER_HISTORY_CAPACITY];
    size_t publication_count;
    unsigned int acquisition_count;
    unsigned int release_count;
    unsigned int destruction_count;
    unsigned int present_count;
    unsigned int submit_count;
    unsigned int export_count;
    unsigned int memory_release_count;
    unsigned int queue_count;
    unsigned int cache_count;
    unsigned int suspend_count;
    unsigned int resume_count;
    uint64_t next_native_swapchain;
    RuntimeStatus create_status;
    RuntimeStatus present_status;
    pthread_mutex_t present_lock;
    pthread_cond_t present_condition;
    bool block_present;
    bool entered_present;
    bool block_framebuffer_end;
    bool entered_framebuffer_end;
    bool requested_frame_while_blocked;
    uint32_t *framebuffer;
    uint32_t last_pixel;
    unsigned int framebuffer_frames, framebuffer_opens, framebuffer_closes;
    uint64_t overlay_generation;
} FakeGraphics;

typedef struct Fixture {
    FakeGraphics backend;
    GuestProcess first_process;
    GuestProcess second_process;
} Fixture;

static RuntimeStatus get_window(void *context, void **out_native_window)
{
    *out_native_window = context;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus acquire_window(void *context, void *native_window, const GraphicsWindowRequest *request)
{
    FakeGraphics *backend = context;
    CHECK(native_window == context);
    CHECK(request->width == WINDOW_WIDTH && request->height == WINDOW_HEIGHT);
    CHECK(backend->suspend_count > backend->resume_count);
    CHECK(!backend->framebuffer);
    ++backend->acquisition_count;
    return RUNTIME_STATUS_OK;
}

static void release_window(void *context, void *native_window, GraphicsSurfaceSource source)
{
    FakeGraphics *backend = context;
    CHECK(native_window == context);
    CHECK(source == GRAPHICS_SURFACE_OPENGL || source == GRAPHICS_SURFACE_VULKAN);
    ++backend->release_count;
}

static RuntimeStatus create_swapchain(void *context, const GraphicsSwapchainRequest *request,
                                       uint64_t *out_native_swapchain)
{
    FakeGraphics *backend = context;
    CHECK(request->device == NATIVE_DEVICE && request->create_info);
    if (backend->create_status == RUNTIME_STATUS_OK)
        *out_native_swapchain = backend->next_native_swapchain++;
    return backend->create_status;
}

static void destroy_swapchain(void *context, uintptr_t device, uint64_t native_swapchain, const void *allocator)
{
    FakeGraphics *backend = context;
    CHECK(!allocator && device == NATIVE_DEVICE && native_swapchain >= FIRST_NATIVE_SWAPCHAIN);
    ++backend->destruction_count;
}

static RuntimeStatus present(void *context, const GraphicsPresentRequest *request, uint64_t native_swapchain)
{
    FakeGraphics *backend = context;
    if (request->source == GRAPHICS_SURFACE_VULKAN) {
        CHECK(request->queue == NATIVE_QUEUE);
        CHECK(*(const uint64_t *)request->native_info == native_swapchain);
    } else {
        CHECK(!native_swapchain && request->source == GRAPHICS_SURFACE_OPENGL);
    }

    CHECK(pthread_mutex_lock(&backend->present_lock) == 0);
    backend->entered_present = true;
    CHECK(pthread_cond_signal(&backend->present_condition) == 0);
    while (backend->block_present)
        CHECK(pthread_cond_wait(&backend->present_condition, &backend->present_lock) == 0);
    CHECK(pthread_mutex_unlock(&backend->present_lock) == 0);

    ++backend->present_count;
    return backend->present_status;
}

static RuntimeStatus submit(void *context, const GraphicsSubmitRequest *request)
{
    FakeGraphics *backend = context;
    CHECK(request->queue == NATIVE_QUEUE && request->submission_count == 1 && request->native_submissions);
    ++backend->submit_count;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus export_memory(void *context, uint64_t memory, uint32_t *out_nvmap_id, void **out_reference)
{
    FakeGraphics *backend = context;
    CHECK(memory);
    *out_reference = backend;
    *out_nvmap_id = EXPORTED_NVMAP;
    ++backend->export_count;
    return RUNTIME_STATUS_OK;
}

static void release_memory(void *context, void *reference)
{
    FakeGraphics *backend = context;
    CHECK(reference == context);
    ++backend->memory_release_count;
}

static RuntimeStatus configure_shader_cache(void *context, const GraphicsShaderCache *cache)
{
    FakeGraphics *backend = context;
    CHECK(strcmp(cache->mesa_directory, "sdmc:/cache/mesa") == 0 && cache->enabled);
    ++backend->cache_count;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus suspend_compositor(void *context)
{
    FakeGraphics *backend = context;
    ++backend->suspend_count;
    return RUNTIME_STATUS_OK;
}

static void resume_compositor(void *context)
{
    FakeGraphics *backend = context;
    CHECK(backend->acquisition_count == backend->release_count);
    ++backend->resume_count;
}

static void store_publication(void *context, const GraphicsPublication *publication)
{
    FakeGraphics *backend = context;
    CHECK(backend->publication_count < OBSERVER_HISTORY_CAPACITY);
    backend->publications[backend->publication_count++] = *publication;
}

static void mesa_queue_created(void *context, const GraphicsMesaQueue *queue)
{
    FakeGraphics *backend = context;
    CHECK(queue->queue == backend && strcmp(queue->name, "shader") == 0);
    CHECK(queue->worker_count == 2 && queue->maximum_jobs == 8);
    ++backend->queue_count;
}

static RuntimeStatus open_framebuffer(void *context, uint32_t width, uint32_t height)
{
    FakeGraphics *backend = context;
    CHECK(width == WINDOW_WIDTH && height == WINDOW_HEIGHT && !backend->framebuffer);
    backend->framebuffer = calloc((size_t)(width + 1) * height, sizeof(*backend->framebuffer));
    CHECK(backend->framebuffer);
    ++backend->framebuffer_opens;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus begin_framebuffer(void *context, GraphicsFramebuffer *frame)
{
    FakeGraphics *backend = context;
    CHECK(backend->framebuffer);
    *frame = (GraphicsFramebuffer){backend->framebuffer, WINDOW_WIDTH, WINDOW_HEIGHT, WINDOW_WIDTH + 1};
    return RUNTIME_STATUS_OK;
}

static void end_framebuffer(void *context)
{
    FakeGraphics *backend = context;
    CHECK(pthread_mutex_lock(&backend->present_lock) == 0);
    backend->entered_framebuffer_end = true;
    CHECK(pthread_cond_broadcast(&backend->present_condition) == 0);
    while (backend->block_framebuffer_end)
        CHECK(pthread_cond_wait(&backend->present_condition, &backend->present_lock) == 0);
    backend->last_pixel = backend->framebuffer[0];
    ++backend->framebuffer_frames;
    CHECK(pthread_cond_broadcast(&backend->present_condition) == 0);
    CHECK(pthread_mutex_unlock(&backend->present_lock) == 0);
}

static void close_framebuffer(void *context)
{
    FakeGraphics *backend = context;
    CHECK(backend->framebuffer);
    free(backend->framebuffer);
    backend->framebuffer = NULL;
    ++backend->framebuffer_closes;
}

static const GraphicsBackendOps backend_operations = {
    .get_window = get_window,
    .acquire_window = acquire_window,
    .release_window = release_window,
    .create_swapchain = create_swapchain,
    .destroy_swapchain = destroy_swapchain,
    .present = present,
    .submit = submit,
    .export_memory = export_memory,
    .release_memory = release_memory,
    .configure_shader_cache = configure_shader_cache,
    .open_framebuffer = open_framebuffer,
    .begin_framebuffer = begin_framebuffer,
    .end_framebuffer = end_framebuffer,
    .close_framebuffer = close_framebuffer
};

static void initialize_fixture(Fixture *fixture)
{
    *fixture = (Fixture){0};
    FakeGraphics *backend = &fixture->backend;
    backend->next_native_swapchain = FIRST_NATIVE_SWAPCHAIN;
    CHECK(pthread_mutex_init(&backend->present_lock, NULL) == 0);
    CHECK(pthread_cond_init(&backend->present_condition, NULL) == 0);
    CHECK_OK(runtime_create(&backend->runtime));
    CHECK_OK(runtime_register_module(backend->runtime, &graphics_module));
    CHECK_OK(runtime_register_module(backend->runtime, &logging_module));
    CHECK_OK(runtime_register_module(backend->runtime, &synchronization_module));
    CHECK_OK(runtime_register_module(backend->runtime, &carafe_module_memory));
    CHECK_OK(runtime_initialize(backend->runtime));
    CHECK_OK(graphics_set_backend(backend->runtime, &backend_operations, backend));
    const GraphicsWindowSurfaceObserver observer = {
        .suspend_compositor = suspend_compositor,
        .resume_compositor = resume_compositor,
        .published = store_publication,
        .context = backend
    };
    CHECK_OK(graphics_set_window_surface_observer(backend->runtime, &observer));
}

static void finish_fixture(Fixture *fixture)
{
    FakeGraphics *backend = &fixture->backend;
    CHECK_OK(runtime_destroy(backend->runtime));
    CHECK(backend->acquisition_count == backend->release_count);
    CHECK(backend->suspend_count == backend->resume_count);
    CHECK(pthread_cond_destroy(&backend->present_condition) == 0);
    CHECK(pthread_mutex_destroy(&backend->present_lock) == 0);
}

static GraphicsWindowRequest window_request(GuestProcess *process, uintptr_t id)
{
    return (GraphicsWindowRequest){.window = {process, id}, .width = WINDOW_WIDTH, .height = WINDOW_HEIGHT};
}

static GraphicsSwapchainResult make_swapchain(FakeGraphics *backend, GraphicsWindow window)
{
    const GraphicsSwapchainRequest request = {.window = window, .device = NATIVE_DEVICE, .create_info = backend};
    GraphicsSwapchainResult result;
    CHECK_OK(graphics_swapchain_create(backend->runtime, &request, &result));
    CHECK(result.swapchain && result.native_swapchain);
    return result;
}

static GraphicsPresentRequest present_request(GraphicsWindow window, const GraphicsSwapchainResult *swapchain)
{
    return (GraphicsPresentRequest){
        .window = window,
        .source = GRAPHICS_SURFACE_VULKAN,
        .swapchain = swapchain->swapchain,
        .queue = NATIVE_QUEUE,
        .native_info = &swapchain->native_swapchain
    };
}

static void check_active(FakeGraphics *backend, GraphicsWindow window, GraphicsSurfaceSource source)
{
    GraphicsPublication publication;
    CHECK_OK(graphics_active_surface(backend->runtime, &publication));
    CHECK(publication.source == source && !publication.primary_image);
    CHECK(publication.window.process == window.process && publication.window.id == window.id);
}

static void test_reservation_and_swapchain_lifecycle(void)
{
    Fixture fixture;
    initialize_fixture(&fixture);
    FakeGraphics *backend = &fixture.backend;
    RuntimeContext *runtime = backend->runtime;
    const GraphicsWindowRequest first = window_request(&fixture.first_process, 1);
    const GraphicsWindowRequest second = window_request(&fixture.second_process, 1);
    void *native_window = NULL;

    CHECK_OK(graphics_reserve_window(runtime, &first, &native_window));
    CHECK(native_window == backend);
    CHECK_OK(graphics_reserve_window(runtime, &first, &native_window));
    CHECK(native_window == backend);
    CHECK_OK(graphics_reserve_window(runtime, &second, &native_window));
    CHECK(!backend->acquisition_count);
    CHECK_OK(graphics_take_window(runtime, first.window));
    CHECK_OK(graphics_take_window(runtime, first.window));
    CHECK(graphics_take_window(runtime, second.window) == RUNTIME_STATUS_BUSY);
    CHECK(graphics_gl_acquire_window(runtime, &first, &native_window) == RUNTIME_STATUS_BUSY);

    GraphicsSwapchain first_chain;
    const GraphicsSwapchainRequest adoption = {.window = first.window, .device = NATIVE_DEVICE};
    uint64_t adopted_native = backend->next_native_swapchain++;
    CHECK_OK(graphics_swapchain_made(runtime, &adoption, adopted_native, &first_chain));
    GraphicsSwapchain duplicate;
    CHECK(graphics_swapchain_made(runtime, &adoption, adopted_native, &duplicate) == RUNTIME_STATUS_ALREADY_EXISTS);
    const GraphicsSwapchainResult second_chain = make_swapchain(backend, first.window);
    CHECK_OK(graphics_release_window(runtime, first.window));
    CHECK(graphics_release_window(runtime, first.window) == RUNTIME_STATUS_BUSY);
    CHECK(graphics_swapchain_gone(runtime, second.window, first_chain) == RUNTIME_STATUS_NOT_FOUND);
    CHECK_OK(graphics_swapchain_gone(runtime, first.window, first_chain));
    CHECK(backend->acquisition_count == 1 && !backend->release_count);
    CHECK_OK(graphics_swapchain_destroy(runtime, first.window, second_chain.swapchain));
    CHECK(backend->destruction_count == 2 && backend->release_count == 1);

    const GraphicsSwapchainRequest failed_creation = {.window = second.window, .device = NATIVE_DEVICE,
                                                      .create_info = backend};
    GraphicsSwapchainResult unused;
    backend->create_status = RUNTIME_STATUS_IO_ERROR;
    CHECK(graphics_swapchain_create(runtime, &failed_creation, &unused) == RUNTIME_STATUS_IO_ERROR);
    CHECK(backend->acquisition_count == 2 && backend->release_count == 2);
    CHECK_OK(graphics_release_window(runtime, first.window));
    CHECK_OK(graphics_release_window(runtime, second.window));
    finish_fixture(&fixture);
}

static void test_surface_precedence_and_primary_publication(void)
{
    Fixture fixture;
    initialize_fixture(&fixture);
    FakeGraphics *backend = &fixture.backend;
    RuntimeContext *runtime = backend->runtime;
    const GraphicsWindowRequest direct = window_request(&fixture.first_process, 5);
    const GraphicsWindowRequest desktop = window_request(&fixture.second_process, 9);
    void *native_window;

    CHECK_OK(graphics_publish_gdi(runtime, desktop.window));
    CHECK_OK(graphics_reserve_window(runtime, &direct, &native_window));
    check_active(backend, desktop.window, GRAPHICS_SURFACE_GDI);
    CHECK_OK(graphics_gl_acquire_window(runtime, &direct, &native_window));
    CHECK(graphics_take_window(runtime, direct.window) == RUNTIME_STATUS_BUSY);
    const GraphicsPresentRequest gl_frame = {.window = direct.window, .source = GRAPHICS_SURFACE_OPENGL};
    CHECK_OK(graphics_present(runtime, &gl_frame));
    CHECK_OK(graphics_publish_gdi(runtime, direct.window));
    check_active(backend, direct.window, GRAPHICS_SURFACE_OPENGL);
    CHECK_OK(graphics_gl_release_window(runtime, direct.window));
    check_active(backend, direct.window, GRAPHICS_SURFACE_GDI);

    const GraphicsSwapchainResult swapchain = make_swapchain(backend, direct.window);
    GraphicsPresentRequest frame = present_request(direct.window, &swapchain);
    CHECK_OK(graphics_arm_window_picture(runtime, direct.window));
    CHECK(backend->publication_count == 3);
    backend->present_status = RUNTIME_STATUS_IO_ERROR;
    CHECK(graphics_present(runtime, &frame) == RUNTIME_STATUS_IO_ERROR);
    check_active(backend, direct.window, GRAPHICS_SURFACE_GDI);
    backend->present_status = RUNTIME_STATUS_OK;
    CHECK_OK(runtime_hot_path(runtime)->graphics.present(runtime, &frame));
    CHECK(backend->publications[3].primary_image);
    check_active(backend, direct.window, GRAPHICS_SURFACE_VULKAN);
    CHECK_OK(graphics_present(runtime, &frame));
    CHECK_OK(graphics_window_picture_presented(runtime, direct.window));
    CHECK(backend->publication_count == 4);
    CHECK_OK(graphics_arm_window_picture(runtime, direct.window));
    CHECK_OK(graphics_window_picture_presented(runtime, direct.window));
    CHECK(backend->publication_count == 5 && backend->publications[4].primary_image);

    CHECK_OK(graphics_publish_gdi(runtime, desktop.window));
    check_active(backend, direct.window, GRAPHICS_SURFACE_VULKAN);
    CHECK_OK(graphics_publish_gdi(runtime, direct.window));
    check_active(backend, direct.window, GRAPHICS_SURFACE_GDI);
    CHECK(graphics_present(runtime, &frame) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(backend->destruction_count == 1);
    CHECK_OK(graphics_swapchain_gone(runtime, direct.window, swapchain.swapchain));

    const GraphicsSwapchainResult replacement = make_swapchain(backend, direct.window);
    CHECK_OK(graphics_displace_screen(runtime, direct.window));
    CHECK_OK(graphics_swapchain_gone(runtime, direct.window, replacement.swapchain));
    CHECK_OK(graphics_release_window(runtime, direct.window));
    CHECK(backend->destruction_count == 2);
    finish_fixture(&fixture);
}

static void test_frontend_owned_swapchains_and_first_picture(void)
{
    Fixture fixture;
    initialize_fixture(&fixture);
    FakeGraphics *backend = &fixture.backend;
    RuntimeContext *runtime = backend->runtime;
    const GraphicsWindowRequest window = window_request(&fixture.first_process, 5);
    const GraphicsWindowRequest foreign = window_request(&fixture.second_process, 5);
    void *native_window;
    GraphicsSwapchain first, replacement;

    CHECK_OK(graphics_reserve_window(runtime, &window, &native_window));
    CHECK_OK(graphics_reserve_window(runtime, &window, &native_window));
    CHECK_OK(graphics_take_window(runtime, window.window));
    GraphicsSurfaceSource source;
    CHECK_OK(graphics_screen_source(runtime, &source));
    CHECK(source == GRAPHICS_SURFACE_VULKAN && !backend->publication_count);
    CHECK(graphics_publish_external_frame(runtime, window.window, GRAPHICS_SURFACE_VULKAN, false) ==
          RUNTIME_STATUS_NOT_FOUND);
    CHECK_OK(graphics_cancel_window_take(runtime, window.window));
    CHECK_OK(graphics_screen_source(runtime, &source));
    CHECK(source == GRAPHICS_SURFACE_NONE);
    CHECK(!backend->publication_count);
    CHECK_OK(graphics_take_window(runtime, window.window));
    CHECK_OK(graphics_observe_swapchain(runtime, window.window, FIRST_NATIVE_SWAPCHAIN, &first));
    CHECK_OK(graphics_observe_swapchain(runtime, window.window, FIRST_NATIVE_SWAPCHAIN + 1, &replacement));
    CHECK(!backend->publication_count);
    CHECK(graphics_publish_external_frame(runtime, foreign.window, GRAPHICS_SURFACE_VULKAN, true) ==
          RUNTIME_STATUS_NOT_FOUND);
    CHECK_OK(graphics_publish_external_frame(runtime, window.window, GRAPHICS_SURFACE_VULKAN, true));
    CHECK(backend->publication_count == 1 && backend->publications[0].primary_image);
    CHECK_OK(graphics_publish_external_frame(runtime, window.window, GRAPHICS_SURFACE_VULKAN, false));
    CHECK(backend->publication_count == 1);
    CHECK(graphics_publish_gdi(runtime, window.window) == RUNTIME_STATUS_BUSY);
    CHECK(graphics_swapchain_gone(runtime, window.window, first) == RUNTIME_STATUS_NOT_FOUND);
    CHECK_OK(graphics_forget_swapchain(runtime, window.window, first));
    CHECK(graphics_vulkan_owns_window(runtime, window.window));
    CHECK_OK(graphics_forget_swapchain(runtime, window.window, replacement));
    CHECK(!graphics_vulkan_owns_window(runtime, window.window) && !backend->destruction_count);
    CHECK_OK(graphics_publish_gdi(runtime, window.window));
    check_active(backend, window.window, GRAPHICS_SURFACE_GDI);

    CHECK_OK(graphics_gl_acquire_window(runtime, &window, &native_window));
    check_active(backend, window.window, GRAPHICS_SURFACE_GDI);
    CHECK(graphics_take_window(runtime, window.window) == RUNTIME_STATUS_BUSY);
    CHECK_OK(graphics_publish_external_frame(runtime, window.window, GRAPHICS_SURFACE_OPENGL, false));
    check_active(backend, window.window, GRAPHICS_SURFACE_OPENGL);
    CHECK_OK(graphics_gl_release_window(runtime, window.window));
    check_active(backend, window.window, GRAPHICS_SURFACE_GDI);

    CHECK_OK(graphics_take_window(runtime, window.window));
    CHECK_OK(graphics_cancel_window_take(runtime, window.window));
    CHECK_OK(graphics_release_window(runtime, window.window));
    CHECK_OK(graphics_release_window(runtime, window.window));
    finish_fixture(&fixture);
}

typedef struct PresentationThread {
    RuntimeContext *runtime;
    GraphicsPresentRequest request;
    RuntimeStatus result;
} PresentationThread;

static void *run_present(void *argument)
{
    PresentationThread *thread = argument;
    thread->result = graphics_present(thread->runtime, &thread->request);
    return NULL;
}

static void test_in_flight_present_blocks_retirement(void)
{
    Fixture fixture;
    initialize_fixture(&fixture);
    FakeGraphics *backend = &fixture.backend;
    RuntimeContext *runtime = backend->runtime;
    const GraphicsWindowRequest request = window_request(&fixture.first_process, 1);
    void *native_window;
    CHECK_OK(graphics_reserve_window(runtime, &request, &native_window));
    const GraphicsSwapchainResult swapchain = make_swapchain(backend, request.window);
    PresentationThread thread = {.runtime = runtime, .request = present_request(request.window, &swapchain)};
    pthread_t presenter;
    backend->block_present = true;
    CHECK(pthread_create(&presenter, NULL, run_present, &thread) == 0);
    CHECK(pthread_mutex_lock(&backend->present_lock) == 0);
    while (!backend->entered_present)
        CHECK(pthread_cond_wait(&backend->present_condition, &backend->present_lock) == 0);
    CHECK(pthread_mutex_unlock(&backend->present_lock) == 0);

    CHECK(graphics_displace_screen(runtime, request.window) == RUNTIME_STATUS_BUSY);
    CHECK(graphics_publish_gdi(runtime, request.window) == RUNTIME_STATUS_BUSY);
    CHECK(graphics_swapchain_gone(runtime, request.window, swapchain.swapchain) == RUNTIME_STATUS_BUSY);
    CHECK_OK(graphics_arm_window_picture(runtime, request.window));
    CHECK(!backend->destruction_count);

    CHECK(pthread_mutex_lock(&backend->present_lock) == 0);
    backend->block_present = false;
    CHECK(pthread_cond_signal(&backend->present_condition) == 0);
    CHECK(pthread_mutex_unlock(&backend->present_lock) == 0);
    CHECK(pthread_join(presenter, NULL) == 0);
    CHECK(thread.result == RUNTIME_STATUS_OK);
    CHECK(backend->publication_count == 1 && !backend->publications[0].primary_image);
    CHECK_OK(graphics_present(runtime, &thread.request));
    CHECK(backend->publication_count == 2 && backend->publications[1].primary_image);
    CHECK_OK(graphics_displace_screen(runtime, request.window));
    CHECK(backend->destruction_count == 1);
    finish_fixture(&fixture);
}

static void test_shared_memory_and_guest_exit(void)
{
    Fixture fixture;
    initialize_fixture(&fixture);
    FakeGraphics *backend = &fixture.backend;
    RuntimeContext *runtime = backend->runtime;
    const GraphicsWindowRequest first = window_request(&fixture.first_process, 5);
    const GraphicsWindowRequest second = window_request(&fixture.second_process, 5);
    CHECK_OK(runtime_notify_process_created(runtime, first.window.process));
    CHECK_OK(runtime_notify_process_created(runtime, second.window.process));
    void *native_window;
    CHECK_OK(graphics_reserve_window(runtime, &first, &native_window));
    CHECK_OK(graphics_reserve_window(runtime, &second, &native_window));
    CHECK_OK(graphics_publish_gdi(runtime, second.window));
    const GraphicsSwapchainResult swapchain = make_swapchain(backend, first.window);
    GraphicsPresentRequest frame = present_request(first.window, &swapchain);
    CHECK_OK(graphics_present(runtime, &frame));

    GraphicsSharedMemory shared, exclusive;
    CHECK_OK(graphics_export_memory(runtime, first.window.process, 1, &shared));
    CHECK_OK(graphics_export_memory(runtime, first.window.process, 2, &exclusive));
    CHECK(shared.nvmap_id == EXPORTED_NVMAP && shared.handle != exclusive.handle);
    CHECK_OK(graphics_retain_memory(runtime, first.window.process, shared.handle));
    CHECK_OK(graphics_retain_memory(runtime, second.window.process, shared.handle));
    CHECK_OK(graphics_release_memory(runtime, first.window.process, shared.handle));
    CHECK(!backend->memory_release_count && backend->export_count == 2);
    CHECK_OK(runtime_notify_process_exited(runtime, first.window.process));
    CHECK(backend->destruction_count == 1 && backend->release_count == 1);
    CHECK(backend->memory_release_count == 1);
    check_active(backend, second.window, GRAPHICS_SURFACE_GDI);
    CHECK(graphics_release_window(runtime, first.window) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(graphics_release_memory(runtime, first.window.process, shared.handle) == RUNTIME_STATUS_NOT_FOUND);
    CHECK_OK(graphics_release_memory(runtime, second.window.process, shared.handle));
    CHECK(backend->memory_release_count == 2);
    CHECK(graphics_retain_memory(runtime, second.window.process, shared.handle) == RUNTIME_STATUS_NOT_FOUND);

    CHECK_OK(graphics_gl_acquire_window(runtime, &second, &native_window));
    CHECK_OK(runtime_notify_process_exited(runtime, second.window.process));
    CHECK(backend->release_count == 2);
    check_active(backend, (GraphicsWindow){0}, GRAPHICS_SURFACE_NONE);
    finish_fixture(&fixture);
}

typedef struct EmittedOptions {
    size_t environment_count;
    size_t config_count;
    bool has_shader_path;
    bool has_rate_limit;
    bool has_descriptor_buffer_disabled;
} EmittedOptions;

static RuntimeStatus emit_option(void *context, GraphicsDxvkTarget target, const char *name, const char *value)
{
    EmittedOptions *options = context;
    if (target == GRAPHICS_DXVK_ENVIRONMENT)
        ++options->environment_count;
    else
        ++options->config_count;
    if (strcmp(name, "DXVK_SHADER_CACHE_PATH") == 0)
        options->has_shader_path = strcmp(value, "C:\\cache\\dxvk") == 0;
    if (strcmp(name, "d3d9.maxFrameRate") == 0)
        options->has_rate_limit = strcmp(value, "45") == 0;
    if (strcmp(name, "dxvk.enableDescriptorBuffer") == 0)
        options->has_descriptor_buffer_disabled = strcmp(value, "False") == 0;
    return RUNTIME_STATUS_OK;
}

static void test_direct_submission_mesa_observer_and_config(void)
{
    Fixture fixture;
    initialize_fixture(&fixture);
    FakeGraphics *backend = &fixture.backend;
    RuntimeContext *runtime = backend->runtime;
    const GraphicsQueueObserver observer = {.queue_created = mesa_queue_created, .context = backend};
    const GraphicsMesaQueue queue = {.queue = backend, .name = "shader", .maximum_jobs = 8, .worker_count = 2};
    CHECK_OK(graphics_set_queue_observer(runtime, &observer));
    CHECK_OK(graphics_mesa_queue_created(runtime, &queue));
    CHECK_OK(graphics_set_queue_observer(runtime, NULL));
    CHECK_OK(graphics_mesa_queue_created(runtime, &queue));
    CHECK(backend->queue_count == 1);

    const GraphicsHotPath *graphics = hot_path_get_graphics(runtime_hot_path(runtime));
    CHECK(graphics && graphics->submit && graphics->present);
    const GraphicsSubmitRequest submission = {.queue = NATIVE_QUEUE, .native_submissions = backend,
                                              .submission_count = 1};
    CHECK(graphics->submit(runtime, &submission, sizeof(submission) - 1) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK_OK(graphics->submit(runtime, &submission, sizeof(submission)));
    CHECK(backend->submit_count == 1);

    const GraphicsDxvkOptions options = {
        .shader_cache = {.mesa_directory = "sdmc:/cache/mesa", .dxvk_directory = "C:\\cache\\dxvk", .enabled = true},
        .config_file = "C:\\cache\\dxvk.conf",
        .hud = "fps",
        .frame_rate_limit = 45,
        .vsync = true
    };
    EmittedOptions emitted = {0};
    CHECK_OK(graphics_configure_shader_cache(runtime, &options.shader_cache));
    CHECK_OK(graphics_emit_system_dxvk_options(&options, emit_option, &emitted));
    CHECK(emitted.environment_count == 4 && emitted.config_count == 6);
    CHECK(emitted.has_shader_path && emitted.has_rate_limit && emitted.has_descriptor_buffer_disabled &&
          backend->cache_count == 1);

    const GraphicsDxvkOptions hud_off_options = {.hud = "0"};
    EmittedOptions hud_off_emitted = {0};
    CHECK_OK(graphics_emit_system_dxvk_options(&hud_off_options, emit_option, &hud_off_emitted));
    CHECK(hud_off_emitted.config_count == 3 && hud_off_emitted.has_descriptor_buffer_disabled);
    CHECK(strcmp(graphics_system_dxvk_manifest_key(), "system-dxvk") == 0);
    finish_fixture(&fixture);
}

static uint64_t overlay_generation(void *context)
{
    return ((FakeGraphics *)context)->overlay_generation;
}

static void draw_overlay(void *context, const GraphicsFramebuffer *frame, GraphicsDisplayBounds *out_bounds)
{
    if (((FakeGraphics *)context)->overlay_generation) {
        frame->pixels[frame->stride_pixels + 1] = UINT32_MAX;
        if (out_bounds)
            *out_bounds = (GraphicsDisplayBounds){1, 1, 2, 2};
    }
}

static void test_display_layers_framebuffer_and_exclusive_gl(void)
{
    Fixture fixture;
    initialize_fixture(&fixture);
    FakeGraphics *backend = &fixture.backend;
    RuntimeContext *runtime = backend->runtime;
    const GraphicsDisplayOverlay overlay = {.generation = overlay_generation, .draw = draw_overlay, .context = backend};
    CHECK_OK(graphics_compositor_enable(runtime));
    GraphicsLayer *under, *over;
    CHECK_OK(graphics_layer_create(runtime, 2, 2, &under));
    CHECK_OK(graphics_layer_create(runtime, 1, 1, &over));
    const uint32_t lower_pixels[] = {0, 0x00ff0000, 0, 0x0000ff00};
    const uint32_t upper_pixels[] = {0x000000ff};
    CHECK_OK(graphics_layer_update(runtime, under, lower_pixels, 2, 1, 0, 2, 2));
    CHECK(graphics_layer_update(runtime, under, lower_pixels, 1, 1, 0, 2, 2) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK_OK(graphics_layer_update(runtime, over, upper_pixels, 1, 0, 0, 1, 1));
    CHECK_OK(graphics_layer_place(runtime, under, -1, 0, 2, 2));
    CHECK_OK(graphics_layer_place(runtime, over, 0, 0, 1, 1));
    CHECK_OK(graphics_framebuffer_present(runtime, &overlay));
    CHECK(backend->framebuffer[0] == UINT32_C(0xffff0000));
    CHECK(backend->framebuffer[WINDOW_WIDTH + 1] == UINT32_C(0xff00ff00));
    CHECK_OK(graphics_framebuffer_present(runtime, &overlay));
    CHECK(backend->framebuffer_frames == 1);
    CHECK_OK(graphics_compositor_restack(runtime, (GraphicsLayer *[]){under, over}, 2));
    CHECK_OK(graphics_framebuffer_present(runtime, &overlay));
    CHECK(backend->framebuffer[0] == UINT32_C(0xff0000ff));
    CHECK_OK(graphics_layer_place(runtime, under, 0, 0, 0, 0));
    CHECK_OK(graphics_layer_destroy(runtime, over));
    GraphicsFramebuffer fallback;
    CHECK_OK(graphics_framebuffer_lock(runtime, &fallback));
    fallback.pixels[0] = UINT32_C(0xffaabbcc);
    void *native;
    CHECK(graphics_gl_acquire_display(runtime, &fixture.first_process, &native) == RUNTIME_STATUS_BUSY);
    CHECK_OK(graphics_framebuffer_present(runtime, &overlay));
    CHECK(backend->framebuffer_frames == 2);
    CHECK_OK(graphics_framebuffer_unlock(runtime));
    CHECK_OK(graphics_gl_acquire_display(runtime, &fixture.first_process, &native));
    CHECK(native == backend && backend->framebuffer_closes == 1);
    CHECK(graphics_framebuffer_lock(runtime, &fallback) == RUNTIME_STATUS_BUSY);
    CHECK(graphics_gl_release_display(runtime, &fixture.second_process) == RUNTIME_STATUS_NOT_FOUND);
    CHECK_OK(graphics_gl_release_display(runtime, &fixture.first_process));
    CHECK_OK(graphics_framebuffer_present(runtime, &overlay));
    CHECK(backend->framebuffer_opens == 2 && backend->framebuffer[0] == UINT32_C(0xffaabbcc));
    backend->overlay_generation = 1;
    CHECK_OK(graphics_framebuffer_present(runtime, &overlay));
    CHECK(backend->framebuffer[WINDOW_WIDTH + 2] == UINT32_MAX);
    CHECK_OK(graphics_layer_destroy(runtime, under));
    finish_fixture(&fixture);
    CHECK(backend->framebuffer_closes == 2);
}

static struct timespec display_test_deadline(void)
{
    enum { DISPLAY_TEST_TIMEOUT_SECONDS = 5 };
    struct timespec deadline;
    CHECK(timespec_get(&deadline, TIME_UTC) == TIME_UTC);
    deadline.tv_sec += DISPLAY_TEST_TIMEOUT_SECONDS;
    return deadline;
}

static unsigned int wait_for_display(FakeGraphics *backend, unsigned int previous_frame, uint32_t pixel)
{
    struct timespec deadline = display_test_deadline();
    CHECK(pthread_mutex_lock(&backend->present_lock) == 0);
    while (backend->framebuffer_frames <= previous_frame || backend->last_pixel != pixel)
        CHECK(pthread_cond_timedwait(&backend->present_condition, &backend->present_lock, &deadline) == 0);
    unsigned int observed = backend->framebuffer_frames;
    CHECK(pthread_mutex_unlock(&backend->present_lock) == 0);
    return observed;
}

#define TEST_PENDING_FRAME_PIXEL UINT32_C(0xffaabbcc)

static void *request_frame_while_blocked(void *context)
{
    FakeGraphics *backend = context;
    CHECK_OK(graphics_framebuffer_present(backend->runtime, NULL));
    GraphicsFramebuffer fallback;
    CHECK_OK(graphics_framebuffer_lock(backend->runtime, &fallback));
    fallback.pixels[0] = TEST_PENDING_FRAME_PIXEL;
    CHECK_OK(graphics_framebuffer_unlock(backend->runtime));
    CHECK(pthread_mutex_lock(&backend->present_lock) == 0);
    backend->requested_frame_while_blocked = true;
    CHECK(pthread_cond_broadcast(&backend->present_condition) == 0);
    CHECK(pthread_mutex_unlock(&backend->present_lock) == 0);
    return NULL;
}

static void test_presenter_releases_lock_during_frame_submission(void)
{
    Fixture fixture;
    initialize_fixture(&fixture);
    FakeGraphics *backend = &fixture.backend;
    backend->block_framebuffer_end = true;
    CHECK_OK(graphics_compositor_start(backend->runtime, NULL));

    struct timespec deadline = display_test_deadline();
    CHECK(pthread_mutex_lock(&backend->present_lock) == 0);
    while (!backend->entered_framebuffer_end)
        CHECK(pthread_cond_timedwait(&backend->present_condition, &backend->present_lock, &deadline) == 0);

    pthread_t requester;
    CHECK(pthread_create(&requester, NULL, request_frame_while_blocked, backend) == 0);
    while (!backend->requested_frame_while_blocked)
        CHECK(pthread_cond_timedwait(&backend->present_condition, &backend->present_lock, &deadline) == 0);
    CHECK(backend->framebuffer_frames == 0);
    backend->block_framebuffer_end = false;
    CHECK(pthread_cond_broadcast(&backend->present_condition) == 0);
    CHECK(pthread_mutex_unlock(&backend->present_lock) == 0);

    CHECK(pthread_join(requester, NULL) == 0);
    CHECK_OK(graphics_compositor_present_now(backend->runtime));
    CHECK(wait_for_display(backend, 1, TEST_PENDING_FRAME_PIXEL) == 2);
    finish_fixture(&fixture);
}

static void test_presenter_schedules_layer_and_fallback_frames(void)
{
    Fixture fixture;
    initialize_fixture(&fixture);
    FakeGraphics *backend = &fixture.backend;
    RuntimeContext *runtime = backend->runtime;
    const GraphicsDisplayOverlay overlay = {.generation = overlay_generation, .draw = draw_overlay, .context = backend};
    CHECK_OK(graphics_compositor_start(runtime, &overlay));
    CHECK_OK(graphics_compositor_present_now(runtime));
    unsigned int frame = wait_for_display(backend, 0, UINT32_C(0xff000000));

    GraphicsLayer *under, *over;
    CHECK_OK(graphics_layer_create(runtime, 1, 1, &under));
    CHECK_OK(graphics_layer_create(runtime, 1, 1, &over));
    CHECK_OK(graphics_layer_place(runtime, under, 0, 0, 1, 1));
    const uint32_t red = UINT32_C(0x00ff0000), green = UINT32_C(0x0000ff00);
    CHECK_OK(graphics_layer_update(runtime, under, &red, 1, 0, 0, 1, 1));
    frame = wait_for_display(backend, frame, UINT32_C(0xff0000ff));
    CHECK_OK(graphics_layer_update(runtime, over, &green, 1, 0, 0, 1, 1));
    CHECK_OK(graphics_layer_place(runtime, over, 0, 0, 1, 1));
    frame = wait_for_display(backend, frame, UINT32_C(0xff00ff00));
    CHECK_OK(graphics_compositor_restack(runtime, (GraphicsLayer *[]){under, over}, 2));
    frame = wait_for_display(backend, frame, UINT32_C(0xff0000ff));

    void *native_window;
    CHECK_OK(graphics_gl_acquire_display(runtime, &fixture.first_process, &native_window));
    CHECK(native_window == backend && backend->framebuffer_closes == 1);
    CHECK_OK(graphics_layer_destroy(runtime, under));
    CHECK_OK(graphics_gl_release_display(runtime, &fixture.first_process));
    frame = wait_for_display(backend, frame, UINT32_C(0xff00ff00));
    CHECK_OK(graphics_layer_destroy(runtime, over));
    frame = wait_for_display(backend, frame, UINT32_C(0xff000000));

    GraphicsFramebuffer fallback;
    CHECK_OK(graphics_framebuffer_lock(runtime, &fallback));
    fallback.pixels[0] = UINT32_C(0xffaabbcc);
    CHECK_OK(graphics_framebuffer_unlock(runtime));
    frame = wait_for_display(backend, frame, UINT32_C(0xffaabbcc));

    GraphicsWindowRequest request = window_request(&fixture.first_process, 1);
    CHECK_OK(graphics_reserve_window(runtime, &request, &native_window));
    GraphicsSwapchainResult swapchain = make_swapchain(backend, request.window);
    CHECK(backend->framebuffer_closes == 2 && backend->framebuffer_frames == frame);
    CHECK_OK(graphics_swapchain_destroy(runtime, request.window, swapchain.swapchain));
    CHECK_OK(graphics_release_window(runtime, request.window));
    (void)wait_for_display(backend, frame, UINT32_C(0xffaabbcc));
    finish_fixture(&fixture);
    CHECK(backend->framebuffer_opens == 3 && backend->framebuffer_closes == 3);
}

static uint64_t timed_overlay_generation(void *context)
{
    return atomic_load_explicit((atomic_uint *)context, memory_order_relaxed);
}

static void draw_timed_overlay(void *context, const GraphicsFramebuffer *frame, GraphicsDisplayBounds *bounds)
{
    if (timed_overlay_generation(context)) {
        frame->pixels[0] = UINT32_MAX;
        if (bounds)
            *bounds = (GraphicsDisplayBounds){0, 0, 1, 1};
    }
}

static uint32_t timed_overlay_interval(void *context)
{
    (void)context;
    return 10;
}

static void test_presenter_refreshes_idle_overlay(void)
{
    Fixture fixture;
    initialize_fixture(&fixture);
    FakeGraphics *backend = &fixture.backend;
    atomic_uint revision = 0;
    const GraphicsDisplayOverlay overlay = {.generation = timed_overlay_generation, .draw = draw_timed_overlay,
        .context = &revision, .refresh_interval_ms = timed_overlay_interval};
    CHECK_OK(graphics_compositor_start(backend->runtime, &overlay));
    unsigned int frame = wait_for_display(backend, 0, UINT32_C(0xff000000));
    atomic_store_explicit(&revision, 1, memory_order_relaxed);
    (void)wait_for_display(backend, frame, UINT32_MAX);
    finish_fixture(&fixture);
}

static void test_presenter_detaches_on_screen_claim(void)
{
    Fixture fixture;
    initialize_fixture(&fixture);
    FakeGraphics *backend = &fixture.backend;
    RuntimeContext *runtime = backend->runtime;
    CHECK_OK(graphics_compositor_start(runtime, NULL));
    unsigned int frame = wait_for_display(backend, 0, UINT32_C(0xff000000));
    void *native = NULL;
    CHECK_OK(graphics_gl_acquire_display(runtime, &fixture.first_process, &native));
    CHECK(native == backend && backend->framebuffer_closes == 1);
    CHECK_OK(graphics_gl_release_display(runtime, &fixture.first_process));
    (void)wait_for_display(backend, frame, UINT32_C(0xff000000));
    finish_fixture(&fixture);
}

typedef struct ConcurrentClaimAttempt {
    RuntimeContext *runtime;
    GuestProcess *process;
    pthread_mutex_t *barrier_lock;
    pthread_cond_t *barrier_condition;
    unsigned int *ready_count;
    RuntimeStatus status;
    void *native;
} ConcurrentClaimAttempt;

static void *claim_display_concurrently(void *context)
{
    ConcurrentClaimAttempt *attempt = context;
    CHECK(pthread_mutex_lock(attempt->barrier_lock) == 0);
    ++*attempt->ready_count;
    CHECK(pthread_cond_broadcast(attempt->barrier_condition) == 0);
    while (*attempt->ready_count < 3)
        CHECK(pthread_cond_wait(attempt->barrier_condition, attempt->barrier_lock) == 0);
    CHECK(pthread_mutex_unlock(attempt->barrier_lock) == 0);
    attempt->status = graphics_gl_acquire_display(attempt->runtime, attempt->process, &attempt->native);
    return NULL;
}

static void test_concurrent_screen_claim_while_detaching(void)
{
    Fixture fixture;
    initialize_fixture(&fixture);
    FakeGraphics *backend = &fixture.backend;
    RuntimeContext *runtime = backend->runtime;
    CHECK_OK(graphics_compositor_start(runtime, NULL));
    unsigned int frame = wait_for_display(backend, 0, UINT32_C(0xff000000));

    pthread_mutex_t barrier_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t barrier_condition = PTHREAD_COND_INITIALIZER;
    unsigned int ready_count = 0;
    ConcurrentClaimAttempt first = {
        .runtime = runtime, .process = &fixture.first_process, .barrier_lock = &barrier_lock,
        .barrier_condition = &barrier_condition, .ready_count = &ready_count
    };
    ConcurrentClaimAttempt second = {
        .runtime = runtime, .process = &fixture.second_process, .barrier_lock = &barrier_lock,
        .barrier_condition = &barrier_condition, .ready_count = &ready_count
    };
    pthread_t first_thread, second_thread;
    CHECK(pthread_create(&first_thread, NULL, claim_display_concurrently, &first) == 0);
    CHECK(pthread_create(&second_thread, NULL, claim_display_concurrently, &second) == 0);

    struct timespec deadline = display_test_deadline();
    CHECK(pthread_mutex_lock(&barrier_lock) == 0);
    while (ready_count < 2)
        CHECK(pthread_cond_timedwait(&barrier_condition, &barrier_lock, &deadline) == 0);
    ready_count = 3;
    CHECK(pthread_cond_broadcast(&barrier_condition) == 0);
    CHECK(pthread_mutex_unlock(&barrier_lock) == 0);

    CHECK(pthread_join(first_thread, NULL) == 0);
    CHECK(pthread_join(second_thread, NULL) == 0);
    CHECK((first.status == RUNTIME_STATUS_OK && second.status == RUNTIME_STATUS_BUSY) ||
          (second.status == RUNTIME_STATUS_OK && first.status == RUNTIME_STATUS_BUSY));
    GuestProcess *winner = first.status == RUNTIME_STATUS_OK ? first.process : second.process;
    CHECK_OK(graphics_gl_release_display(runtime, winner));
    (void)wait_for_display(backend, frame, UINT32_C(0xff000000));
    finish_fixture(&fixture);
}

static void *claim_display_during_shutdown(void *context)
{
    ConcurrentClaimAttempt *attempt = context;
    CHECK(pthread_mutex_lock(attempt->barrier_lock) == 0);
    *attempt->ready_count = 1;
    CHECK(pthread_cond_broadcast(attempt->barrier_condition) == 0);
    CHECK(pthread_mutex_unlock(attempt->barrier_lock) == 0);
    attempt->status = graphics_gl_acquire_display(attempt->runtime, attempt->process, &attempt->native);
    return NULL;
}

static void test_shutdown_during_presenter_detach(void)
{
    Fixture fixture;
    initialize_fixture(&fixture);
    FakeGraphics *backend = &fixture.backend;
    RuntimeContext *runtime = backend->runtime;
    backend->block_framebuffer_end = true;
    CHECK_OK(graphics_compositor_start(runtime, NULL));

    struct timespec deadline = display_test_deadline();
    CHECK(pthread_mutex_lock(&backend->present_lock) == 0);
    while (!backend->entered_framebuffer_end)
        CHECK(pthread_cond_timedwait(&backend->present_condition, &backend->present_lock, &deadline) == 0);
    CHECK(pthread_mutex_unlock(&backend->present_lock) == 0);

    pthread_mutex_t start_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t start_condition = PTHREAD_COND_INITIALIZER;
    unsigned int started = 0;
    ConcurrentClaimAttempt claim = {
        .runtime = runtime, .process = &fixture.first_process,
        .barrier_lock = &start_lock, .barrier_condition = &start_condition, .ready_count = &started
    };
    pthread_t claim_thread;
    CHECK(pthread_create(&claim_thread, NULL, claim_display_during_shutdown, &claim) == 0);

    CHECK(pthread_mutex_lock(&start_lock) == 0);
    while (!started)
        CHECK(pthread_cond_timedwait(&start_condition, &start_lock, &deadline) == 0);
    struct timespec settle;
    CHECK(timespec_get(&settle, TIME_UTC) == TIME_UTC);
    enum { CLAIM_SETTLE_NS = 10 * 1000 * 1000L, NANOSECONDS_PER_SECOND = 1000000000L };
    settle.tv_nsec += CLAIM_SETTLE_NS;
    if (settle.tv_nsec >= NANOSECONDS_PER_SECOND) {
        ++settle.tv_sec;
        settle.tv_nsec -= NANOSECONDS_PER_SECOND;
    }
    (void)pthread_cond_timedwait(&start_condition, &start_lock, &settle);
    CHECK(pthread_mutex_unlock(&start_lock) == 0);

    CHECK(pthread_mutex_lock(&backend->present_lock) == 0);
    backend->block_framebuffer_end = false;
    CHECK(pthread_cond_broadcast(&backend->present_condition) == 0);
    CHECK(pthread_mutex_unlock(&backend->present_lock) == 0);

    finish_fixture(&fixture);
    CHECK(pthread_join(claim_thread, NULL) == 0);
    CHECK(claim.status == RUNTIME_STATUS_OK || claim.status == RUNTIME_STATUS_BUSY ||
          claim.status == RUNTIME_STATUS_NOT_FOUND);
}

int main(void)
{
    test_reservation_and_swapchain_lifecycle();
    test_surface_precedence_and_primary_publication();
    test_frontend_owned_swapchains_and_first_picture();
    test_in_flight_present_blocks_retirement();
    test_shared_memory_and_guest_exit();
    test_direct_submission_mesa_observer_and_config();
    test_display_layers_framebuffer_and_exclusive_gl();
    test_presenter_releases_lock_during_frame_submission();
    test_presenter_schedules_layer_and_fallback_frames();
    test_presenter_refreshes_idle_overlay();
    test_presenter_detaches_on_screen_claim();
    test_concurrent_screen_claim_while_detaching();
    test_shutdown_during_presenter_detach();
    return EXIT_SUCCESS;
}
