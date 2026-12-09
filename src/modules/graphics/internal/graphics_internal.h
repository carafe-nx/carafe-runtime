#ifndef CARAFE_GRAPHICS_INTERNAL_H
#define CARAFE_GRAPHICS_INTERNAL_H

#include "graphics.h"
#include <pthread.h>

struct GraphicsLayer {
    GraphicsLayer *previous, *next;
    struct GraphicsDisplay *display;
    uint32_t width, height, visible_width, visible_height;
    int32_t x, y;
    uint32_t native_texture;
    GraphicsDisplayBounds damage;
    uint32_t pixels[];
};

typedef struct GraphicsDisplay {
    GraphicsLayer *bottom, *top;
    GraphicsLayer *retired;
    GraphicsFramebuffer fallback;
    GraphicsDisplayOverlay overlay;
    pthread_t editor;
    pthread_t presenter;
    size_t layer_bytes;
    size_t screen_claim_waiters;
    uint64_t overlay_generation;
    RuntimeStatus present_status;
    bool compositor_enabled, framebuffer_open, editing, dirty, fallback_dirty;
    bool presenter_started, frame_requested, presenter_stopping, compositor_failed, vsync_disabled;
    bool frame_in_flight, detach_requested;
} GraphicsDisplay;

typedef struct GraphicsWindowReservation {
    struct GraphicsWindowReservation *next;
    GraphicsWindowRequest request;
    void *native_window;
    size_t references;
    bool primary_pending;
} GraphicsWindowReservation;

typedef struct GraphicsSwapchainRecord {
    struct GraphicsSwapchainRecord *next;
    GraphicsWindowReservation *reservation;
    GraphicsSwapchain handle;
    uintptr_t device;
    uint64_t native_swapchain;
    const void *allocator;
    bool frontend_owned;
} GraphicsSwapchainRecord;

struct GraphicsMemoryRecord;

typedef struct GraphicsEngine {
    RuntimeContext *runtime;
    GraphicsBackendOps backend;
    void *backend_context;
    GraphicsWindowSurfaceObserver surface_observer;
    GraphicsQueueObserver queue_observer;
    GraphicsWindowReservation *reservations;
    GraphicsSwapchainRecord *swapchains;
    struct GraphicsMemoryRecord *memory_exports;
    GraphicsWindowRequest screen;
    void *native_window;
    GraphicsSurfaceSource screen_source;
    GraphicsPublication active;
    GraphicsWindow last_gdi;
    bool presenting;
    bool presenting_primary;
    bool waiting_for_present;
    GraphicsDisplay display;
} GraphicsEngine;

extern const GraphicsBackendOps graphics_platform_backend;

GraphicsEngine *graphics_engine(RuntimeContext *runtime);
RuntimeStatus graphics_lock(RuntimeContext *runtime, GraphicsEngine **out_engine);
RuntimeStatus graphics_lock_for_screen_claim(RuntimeContext *runtime, GraphicsEngine **out_engine);
void graphics_relock(void);
void graphics_unlock(void);
RuntimeStatus graphics_wait_for_framebuffer(GraphicsEngine *engine);
RuntimeStatus graphics_start_presenter(GraphicsEngine *engine, const GraphicsDisplayOverlay *overlay);
void graphics_request_frame(GraphicsEngine *engine);
void graphics_detach_presenter_compositor(GraphicsEngine *engine);
RuntimeStatus graphics_present_display(GraphicsEngine *engine, const GraphicsDisplayOverlay *overlay);
void graphics_display_detach(GraphicsEngine *engine);
void graphics_display_cleanup(GraphicsEngine *engine);
void graphics_wake_idle_waiters(void);
#if defined(__SWITCH__)
RuntimeStatus graphics_switch_composite(GraphicsDisplay *display, const GraphicsDisplayOverlay *overlay,
                                        uint64_t generation);
void graphics_switch_compositor_detach(GraphicsDisplay *display);
#endif
RuntimeStatus graphics_next_handle(uint64_t *out_handle);
RuntimeStatus graphics_submit_hot(RuntimeContext *runtime, const void *commands, size_t command_size);
RuntimeStatus graphics_present_hot(RuntimeContext *runtime, void *request);

bool graphics_window_valid(GraphicsWindow window);
bool graphics_windows_equal(GraphicsWindow first, GraphicsWindow second);
GraphicsWindowReservation **graphics_reservation_link(GraphicsEngine *engine, GraphicsWindow window);
RuntimeStatus graphics_claim_screen(GraphicsEngine *engine, const GraphicsWindowRequest *request,
                                     void *native_window, GraphicsSurfaceSource source);
void graphics_yield_screen(GraphicsEngine *engine);
void graphics_publish(GraphicsEngine *engine, GraphicsWindow window, GraphicsSurfaceSource source,
                      bool primary_image);
void graphics_publish_fallback(GraphicsEngine *engine);
void graphics_surface_cleanup(GraphicsEngine *engine, GuestProcess *process);

bool graphics_window_has_swapchain(const GraphicsEngine *engine, const GraphicsWindowReservation *reservation);
bool graphics_window_has_live_swapchain(const GraphicsEngine *engine, const GraphicsWindowReservation *reservation);
RuntimeStatus graphics_retire_swapchains(GraphicsEngine *engine, GraphicsWindowReservation *reservation);
void graphics_forget_swapchains(GraphicsEngine *engine, GraphicsWindowReservation *reservation);
GraphicsSwapchainRecord **graphics_swapchain_link(GraphicsEngine *engine, GraphicsWindow window,
                                                  GraphicsSwapchain swapchain);
void graphics_memory_cleanup(GraphicsEngine *engine, GuestProcess *process);

#endif
