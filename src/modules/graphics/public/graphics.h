#ifndef CARAFE_GRAPHICS_H
#define CARAFE_GRAPHICS_H

#include <stdbool.h>
#include "hot_path.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef uint64_t GraphicsSwapchain;
typedef uint64_t GraphicsMemoryExport;

typedef enum GraphicsSurfaceSource {
    GRAPHICS_SURFACE_NONE,
    GRAPHICS_SURFACE_GDI,
    GRAPHICS_SURFACE_OPENGL,
    GRAPHICS_SURFACE_VULKAN
} GraphicsSurfaceSource;

typedef struct GraphicsWindow {
    GuestProcess *process;
    uintptr_t id;
} GraphicsWindow;

typedef struct GraphicsWindowRequest {
    GraphicsWindow window;
    uint32_t width;
    uint32_t height;
} GraphicsWindowRequest;

enum { GRAPHICS_DISPLAY_WIDTH = 1280, GRAPHICS_DISPLAY_HEIGHT = 720 };

typedef struct GraphicsLayer GraphicsLayer;

typedef struct GraphicsFramebuffer {
    uint32_t *pixels;
    uint32_t width, height, stride_pixels;
} GraphicsFramebuffer;

typedef struct GraphicsDisplayBounds {
    uint32_t left, top, right, bottom;
} GraphicsDisplayBounds;

/* A non-NULL out_bounds receives the painted extent in a transparent frame. */
typedef struct GraphicsDisplayOverlay {
    uint64_t (*generation)(void *context);
    void (*draw)(void *context, const GraphicsFramebuffer *frame, GraphicsDisplayBounds *out_bounds);
    void *context;
    void (*presented)(void *context);
    /* Returns milliseconds to the next idle refresh, or zero to wait for an explicit frame request. */
    uint32_t (*refresh_interval_ms)(void *context);
} GraphicsDisplayOverlay;

typedef struct GraphicsPublication {
    GraphicsWindow window;
    GraphicsSurfaceSource source;
    bool primary_image;
} GraphicsPublication;

/* Suspend detaches the compositor before a direct producer claims VI. Resume
 * restores it after release. Both are optional as a pair. Published receives
 * changes of visible producer and acknowledged primary images. Callbacks run
 * in order under the surface lock and must not reenter graphics surface APIs. */
typedef struct GraphicsWindowSurfaceObserver {
    RuntimeStatus (*suspend_compositor)(void *context);
    void (*resume_compositor)(void *context);
    void (*published)(void *context, const GraphicsPublication *publication);
    void *context;
} GraphicsWindowSurfaceObserver;

typedef struct GraphicsMesaQueue {
    const void *queue;
    const char *name;
    uint32_t maximum_jobs;
    uint32_t worker_count;
    uint32_t flags;
} GraphicsMesaQueue;

typedef struct GraphicsQueueObserver {
    void (*queue_created)(void *context, const GraphicsMesaQueue *queue);
    void *context;
} GraphicsQueueObserver;

/* Vulkan device, queue and memory handles are native. On Switch create_info is
 * a borrowed VkSwapchainCreateInfoKHR and allocator is a VkAllocationCallbacks
 * kept live until the owned swapchain is retired. Optional out_native_result
 * receives VkResult only if the native driver call is made. */
typedef struct GraphicsSwapchainRequest {
    GraphicsWindow window;
    uintptr_t device;
    const void *create_info;
    const void *allocator;
    int32_t *out_native_result;
} GraphicsSwapchainRequest;

typedef struct GraphicsSwapchainResult {
    GraphicsSwapchain swapchain;
    uint64_t native_swapchain;
} GraphicsSwapchainResult;

/* HotPath.graphics.present accepts this structure. The Vulkan native_info is
 * a borrowed VkPresentInfoKHR describing exactly the tracked swapchain.
 * OpenGL uses the calling thread's current EGL surfaces on Switch. */
typedef struct GraphicsPresentRequest {
    GraphicsWindow window;
    GraphicsSurfaceSource source;
    GraphicsSwapchain swapchain;
    uintptr_t queue;
    const void *native_info;
    int32_t *out_native_result;
} GraphicsPresentRequest;

/* HotPath.graphics.submit accepts this structure and its exact size.
 * native_submissions is a VkSubmitInfo array on Switch. */
typedef struct GraphicsSubmitRequest {
    uintptr_t queue;
    const void *native_submissions;
    uint32_t submission_count;
    uint64_t fence;
    int32_t *out_native_result;
} GraphicsSubmitRequest;

typedef struct GraphicsSharedMemory {
    GraphicsMemoryExport handle;
    uint32_t nvmap_id;
} GraphicsSharedMemory;

typedef struct GraphicsShaderCache {
    const char *mesa_directory;
    const char *dxvk_directory;
    bool enabled;
} GraphicsShaderCache;

typedef struct GraphicsDxvkOptions {
    GraphicsShaderCache shader_cache;
    const char *config_file;
    const char *hud;
    uint32_t frame_rate_limit;
    bool vsync;
} GraphicsDxvkOptions;

typedef enum GraphicsDxvkTarget {
    GRAPHICS_DXVK_ENVIRONMENT,
    GRAPHICS_DXVK_CONFIG
} GraphicsDxvkTarget;

typedef RuntimeStatus (*GraphicsDxvkSetting)(void *context, GraphicsDxvkTarget target,
                                             const char *name, const char *value);

/* Lifecycle and export callbacks run under the surface lock. Submit and
 * present run outside it. A failed operation does not transfer ownership.
 * Destroy retires the native swapchain, including outstanding presentation
 * use supplied by the caller, before returning. Release callbacks consume one
 * owned reference. Window callbacks, swapchain callbacks and memory callbacks
 * may each be omitted as a group, as can the four framebuffer callbacks.
 * A successful begin borrows a writable RGBA buffer until end. */
typedef struct GraphicsBackendOps {
    RuntimeStatus (*get_window)(void *context, void **out_native_window);
    RuntimeStatus (*acquire_window)(void *context, void *native_window,
                                    const GraphicsWindowRequest *request);
    void (*release_window)(void *context, void *native_window, GraphicsSurfaceSource source);
    RuntimeStatus (*create_swapchain)(void *context, const GraphicsSwapchainRequest *request,
                                       uint64_t *out_native_swapchain);
    void (*destroy_swapchain)(void *context, uintptr_t device, uint64_t native_swapchain,
                               const void *allocator);
    RuntimeStatus (*present)(void *context, const GraphicsPresentRequest *request,
                             uint64_t native_swapchain);
    RuntimeStatus (*submit)(void *context, const GraphicsSubmitRequest *request);
    RuntimeStatus (*export_memory)(void *context, uint64_t native_memory, uint32_t *out_nvmap_id,
                                    void **out_reference);
    void (*release_memory)(void *context, void *reference);
    RuntimeStatus (*configure_shader_cache)(void *context, const GraphicsShaderCache *cache);
    RuntimeStatus (*open_framebuffer)(void *context, uint32_t width, uint32_t height);
    RuntimeStatus (*begin_framebuffer)(void *context, GraphicsFramebuffer *out_frame);
    void (*end_framebuffer)(void *context);
    void (*close_framebuffer)(void *context);
} GraphicsBackendOps;

RuntimeStatus graphics_compositor_enable(RuntimeContext *);
/* Starts the asynchronous presenter. The copied overlay callbacks are borrowed
 * until shutdown. Layer edits schedule frames without an explicit present. */
RuntimeStatus graphics_compositor_start(RuntimeContext *, const GraphicsDisplayOverlay *);
/* Requests presentation and waits for the compositor to process it. Call outside overlay callbacks. */
RuntimeStatus graphics_compositor_present_now(RuntimeContext *);
/* Selects the EGL compositor's swap interval for subsequent frames. */
RuntimeStatus graphics_compositor_set_vsync(RuntimeContext *, bool enabled);

/* The back buffer is borrowed until unlock on the same thread. Unlock marks it dirty.
 * Release the buffer and quiesce display callers before runtime shutdown.
 * Present displays pending changes without waiting for editing to finish. Optional
 * overlay callbacks borrow the RGBA frame under the display lock and must not reenter graphics. */
RuntimeStatus graphics_framebuffer_lock(RuntimeContext *, GraphicsFramebuffer *);
RuntimeStatus graphics_framebuffer_unlock(RuntimeContext *);
RuntimeStatus graphics_framebuffer_present(RuntimeContext *, const GraphicsDisplayOverlay *);

/* The caller owns a hidden opaque BGRX layer. Restack lists layers topmost first.
 * Updates read the rectangle at its original offsets in the source image. */
RuntimeStatus graphics_layer_create(RuntimeContext *, uint32_t width, uint32_t height, GraphicsLayer **);
RuntimeStatus graphics_layer_destroy(RuntimeContext *, GraphicsLayer *);
RuntimeStatus graphics_layer_place(RuntimeContext *, GraphicsLayer *, int32_t x, int32_t y,
                                   uint32_t width, uint32_t height);
RuntimeStatus graphics_layer_update(RuntimeContext *, GraphicsLayer *, const uint32_t *,
                                    uint32_t stride, int32_t left, int32_t top, int32_t right, int32_t bottom);
RuntimeStatus graphics_compositor_restack(RuntimeContext *, GraphicsLayer *const *, size_t count);

/* Acquire the display for OpenGL callers without a guest window ID. */
RuntimeStatus graphics_gl_acquire_display(RuntimeContext *, GuestProcess *, void **out_native_window);
RuntimeStatus graphics_gl_release_display(RuntimeContext *, GuestProcess *);

/* One active runtime. Set the backend with all graphics callers quiescent.
 * Tables are copied and contexts are borrowed until removed or shutdown.
 * NULL restores the default backend or removes the observer. */
extern const RuntimeModule graphics_module;
RuntimeStatus graphics_set_backend(RuntimeContext *runtime, const GraphicsBackendOps *operations,
                                    void *context);
RuntimeStatus graphics_set_window_surface_observer(RuntimeContext *runtime,
                                                     const GraphicsWindowSurfaceObserver *observer);

/* Install or remove the Mesa observer independently of surface state. The
 * callback is synchronous, may run on any thread and must not reenter graphics
 * APIs. Mesa's producer reports only successfully created queues. */
RuntimeStatus graphics_set_queue_observer(RuntimeContext *runtime, const GraphicsQueueObserver *observer);
RuntimeStatus graphics_mesa_queue_created(RuntimeContext *runtime, const GraphicsMesaQueue *queue);

/* A Vulkan reservation borrows the VI window without displacing GDI. Matching
 * reservations share a reference-counted lease. A take suspends GDI and is
 * exclusive with another window or GL. The last release requires all tracked
 * swapchains to be gone. */
RuntimeStatus graphics_reserve_window(RuntimeContext *runtime, const GraphicsWindowRequest *request,
                                       void **out_native_window);
RuntimeStatus graphics_take_window(RuntimeContext *runtime, GraphicsWindow window);
RuntimeStatus graphics_release_window(RuntimeContext *runtime, GraphicsWindow window);

/* Create claims the screen and registers a native swapchain. Made adopts an
 * existing swapchain after take. Both return a tracked ID and transfer one
 * native ownership on success. Gone retires it, yielding VI after the last
 * live swapchain. An already displaced ID can still be destroyed. */
RuntimeStatus graphics_swapchain_create(RuntimeContext *runtime, const GraphicsSwapchainRequest *request,
                                          GraphicsSwapchainResult *out_swapchain);
RuntimeStatus graphics_swapchain_made(RuntimeContext *runtime, const GraphicsSwapchainRequest *request,
                                        uint64_t native_swapchain, GraphicsSwapchain *out_swapchain);
RuntimeStatus graphics_swapchain_gone(RuntimeContext *runtime, GraphicsWindow window, GraphicsSwapchain swapchain);
RuntimeStatus graphics_swapchain_destroy(RuntimeContext *runtime, GraphicsWindow window, GraphicsSwapchain swapchain);

/* Tracks a swapchain owned and destroyed by the frontend. Cancel a take if
 * creation failed. Report gone only after the frontend has retired its native handle. */
RuntimeStatus graphics_observe_swapchain(RuntimeContext *runtime, GraphicsWindow window,
                                         uint64_t native_swapchain, GraphicsSwapchain *out_swapchain);
RuntimeStatus graphics_forget_swapchain(RuntimeContext *runtime, GraphicsWindow window, GraphicsSwapchain swapchain);
RuntimeStatus graphics_cancel_window_take(RuntimeContext *runtime, GraphicsWindow window);

/* Acknowledges a successful frontend submission on the current native display. */
RuntimeStatus graphics_publish_external_frame(RuntimeContext *runtime, GraphicsWindow window,
                                              GraphicsSurfaceSource source, bool primary_image);
bool graphics_vulkan_owns_window(RuntimeContext *runtime, GraphicsWindow window);

/* Displace retires the window's native Vulkan swapchains and yields VI. An
 * in-flight present returns BUSY. Quiesce native image acquisition and use
 * before retirement. The GL caller destroys its EGL surface before release. */
RuntimeStatus graphics_displace_screen(RuntimeContext *runtime, GraphicsWindow window);
RuntimeStatus graphics_gl_acquire_window(RuntimeContext *runtime, const GraphicsWindowRequest *request,
                                           void **out_native_window);
RuntimeStatus graphics_gl_release_window(RuntimeContext *runtime, GraphicsWindow window);
RuntimeStatus graphics_present(RuntimeContext *runtime, const GraphicsPresentRequest *request);

/* The windowing bridge publishes GDI pictures and arms foreground primary
 * images. Publishing GDI on the same window can displace Vulkan and has the
 * same quiescence requirements as displace. A successful Vulkan present
 * consumes the preceding arm, or the bridge can acknowledge it after
 * successful image submission and before overlay work. */
RuntimeStatus graphics_publish_gdi(RuntimeContext *runtime, GraphicsWindow window);
RuntimeStatus graphics_arm_window_picture(RuntimeContext *runtime, GraphicsWindow window);
RuntimeStatus graphics_window_picture_presented(RuntimeContext *runtime, GraphicsWindow window);
RuntimeStatus graphics_active_surface(RuntimeContext *runtime, GraphicsPublication *out_publication);

/* Reports the native display source independently of publication, or NONE when unclaimed. */
RuntimeStatus graphics_screen_source(RuntimeContext *runtime, GraphicsSurfaceSource *out_source);

/* Export owns one driver reference. Retain adds an owned reference for the
 * supplied process, which need not be the exporter. Exit releases its refs.
 * The bridge controls access to the shareable handle and can pass it to retain. */
RuntimeStatus graphics_export_memory(RuntimeContext *runtime, GuestProcess *process, uint64_t native_memory,
                                       GraphicsSharedMemory *out_memory);
RuntimeStatus graphics_retain_memory(RuntimeContext *runtime, GuestProcess *process, GraphicsMemoryExport handle);
RuntimeStatus graphics_release_memory(RuntimeContext *runtime, GuestProcess *process, GraphicsMemoryExport handle);

/* Configure host Mesa before creating any GPU objects. A NULL directory keeps
 * the current path. DXVK settings are emitted with borrowed strings for the
 * guest environment or config file. Append any application-local settings
 * after the emitted config defaults to preserve the application's overrides. */
RuntimeStatus graphics_configure_shader_cache(RuntimeContext *runtime, const GraphicsShaderCache *cache);
RuntimeStatus graphics_emit_system_dxvk_options(const GraphicsDxvkOptions *options,
                                                 GraphicsDxvkSetting emit, void *context);

/* System DXVK uses the usual Windows DLL search and installed system paths. */
const char *graphics_system_dxvk_manifest_key(void);

#ifdef __cplusplus
}
#endif

#endif
