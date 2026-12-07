#undef NDEBUG
#include "graphics_internal.h"

#include <EGL/egl.h>
#include <assert.h>
#include <stdlib.h>
#include <switch.h>

struct NWindow {
    bool has_surface;
};

static NWindow native_window;
static bool display_initialized;
static bool context_live;
static unsigned int display_initializations;
static unsigned int compositor_frames;
static bool graphics_locked = true;
static unsigned int display_terminations;
static EGLContext current_context;
static int display_handle, config_handle, context_handle;

NWindow *nwindowGetDefault(void)
{
    return &native_window;
}

Result nwindowSetDimensions(NWindow *window, uint32_t width, uint32_t height)
{
    assert(window == &native_window);
    assert(width == GRAPHICS_DISPLAY_WIDTH && height == GRAPHICS_DISPLAY_HEIGHT);
    return 0;
}

EGLDisplay eglGetDisplay(EGLNativeDisplayType native_display)
{
    assert(native_display == EGL_DEFAULT_DISPLAY);
    return &display_handle;
}

EGLBoolean eglInitialize(EGLDisplay display, EGLint *major, EGLint *minor)
{
    assert(display == &display_handle && !major && !minor);
    ++display_initializations;
    display_initialized = true;
    return EGL_TRUE;
}

EGLBoolean eglTerminate(EGLDisplay display)
{
    assert(display == &display_handle && display_initialized && !context_live && !native_window.has_surface);
    ++display_terminations;
    display_initialized = false;
    return EGL_TRUE;
}

EGLBoolean eglBindAPI(EGLenum api)
{
    assert(api == EGL_OPENGL_API);
    return EGL_TRUE;
}

EGLBoolean eglChooseConfig(EGLDisplay display, const EGLint *attributes, EGLConfig *config,
                           EGLint capacity, EGLint *count)
{
    assert(display == &display_handle && display_initialized);
    assert(attributes && capacity == 1);
    *count = 1;
    *config = &config_handle;
    return EGL_TRUE;
}

EGLContext eglCreateContext(EGLDisplay display, EGLConfig config, EGLContext shared, const EGLint *attributes)
{
    assert(display == &display_handle && display_initialized && config == &config_handle);
    assert(!context_live && shared == EGL_NO_CONTEXT && attributes);
    context_live = true;
    return &context_handle;
}

EGLSurface eglCreateWindowSurface(EGLDisplay display, EGLConfig config, EGLNativeWindowType window,
                                  const EGLint *attributes)
{
    assert(display == &display_handle && config == &config_handle);
    assert(window == &native_window && !attributes);
    if (!display_initialized || window->has_surface)
        return EGL_NO_SURFACE;
    window->has_surface = true;
    return window;
}

EGLBoolean eglMakeCurrent(EGLDisplay display, EGLSurface draw, EGLSurface read, EGLContext context)
{
    assert(display == &display_handle && display_initialized && draw == read);
    if (context == EGL_NO_CONTEXT)
        assert(draw == EGL_NO_SURFACE);
    else
        assert(context_live && context == &context_handle && draw == &native_window && native_window.has_surface);
    current_context = context;
    return EGL_TRUE;
}

EGLContext eglGetCurrentContext(void)
{
    return current_context;
}

EGLBoolean eglDestroySurface(EGLDisplay display, EGLSurface surface)
{
    assert(display == &display_handle && display_initialized);
    assert(surface == &native_window && native_window.has_surface && current_context == EGL_NO_CONTEXT);
    native_window.has_surface = false;
    return EGL_TRUE;
}

EGLBoolean eglDestroyContext(EGLDisplay display, EGLContext context)
{
    assert(display == &display_handle && display_initialized);
    assert(context == &context_handle && context_live && current_context != context);
    context_live = false;
    return EGL_TRUE;
}

EGLBoolean eglSwapInterval(EGLDisplay display, EGLint interval)
{
    assert(display == &display_handle && current_context == &context_handle);
    assert(interval == 1);
    return EGL_TRUE;
}

EGLBoolean eglSwapBuffers(EGLDisplay display, EGLSurface surface)
{
    assert(display == &display_handle && current_context == &context_handle);
    assert(surface == &native_window && native_window.has_surface);
    ++compositor_frames;
    return EGL_TRUE;
}

EGLBoolean eglReleaseThread(void)
{
    current_context = EGL_NO_CONTEXT;
    return EGL_TRUE;
}

void graphics_unlock(void)
{
    assert(graphics_locked);
    graphics_locked = false;
}

void graphics_relock(void)
{
    assert(!graphics_locked);
    graphics_locked = true;
}

static void draw_overlay_pixels(void *context, const GraphicsFramebuffer *frame, GraphicsDisplayBounds *bounds)
{
    unsigned int *draws = context;
    assert(!graphics_locked && frame->pixels && frame->pixels[0] == 0);
    frame->pixels[0] = ++*draws;
    *bounds = (GraphicsDisplayBounds){0, 0, 1, 1};
}

static void test_overlay_draw_lock(void)
{
    GraphicsDisplay display = {0};
    unsigned int draws = 0;
    GraphicsDisplayOverlay overlay = {.context = &draws, .draw = draw_overlay_pixels};
    assert(graphics_switch_composite(&display, &overlay, 0) == RUNTIME_STATUS_OK);
    assert(graphics_switch_composite(&display, &overlay, 0) == RUNTIME_STATUS_OK);
    assert(draws == 1 && graphics_locked);
    assert(graphics_switch_composite(&display, &overlay, 1) == RUNTIME_STATUS_OK);
    assert(draws == 2 && graphics_locked);
    graphics_switch_compositor_detach(&display);
}

static void check_final_egl_shutdown(void)
{
    assert(!display_initialized && display_terminations == 1);
}

static void test_shared_display_survives_compositor_handoff(void)
{
    GraphicsDisplay compositor_display = {0};
    assert(graphics_switch_composite(&compositor_display, NULL, 0) == RUNTIME_STATUS_OK);
    assert(compositor_frames == 1);

    EGLDisplay guest_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    graphics_switch_compositor_detach(&compositor_display);
    assert(!context_live);
    EGLSurface guest_surface = eglCreateWindowSurface(guest_display, &config_handle, nwindowGetDefault(), NULL);
    assert(guest_surface != EGL_NO_SURFACE);
    assert(eglDestroySurface(guest_display, guest_surface));

    assert(graphics_switch_composite(&compositor_display, NULL, 0) == RUNTIME_STATUS_OK);
    assert(compositor_frames == 2 && display_initializations == 1);
    assert(eglMakeCurrent(guest_display, &native_window, &native_window, &context_handle));
    graphics_switch_compositor_detach(&compositor_display);
    assert(current_context == EGL_NO_CONTEXT && !context_live && !native_window.has_surface);

    EGLContext guest_context = eglCreateContext(guest_display, &config_handle, EGL_NO_CONTEXT,
                                               (const EGLint[]){EGL_NONE});
    guest_surface = eglCreateWindowSurface(guest_display, &config_handle, nwindowGetDefault(), NULL);
    assert(guest_surface != EGL_NO_SURFACE);
    assert(eglMakeCurrent(guest_display, guest_surface, guest_surface, guest_context));
    graphics_switch_compositor_detach(&compositor_display);
    assert(eglGetCurrentContext() == guest_context);
    assert(eglMakeCurrent(guest_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    assert(eglDestroySurface(guest_display, guest_surface));
    assert(eglDestroyContext(guest_display, guest_context));
}

int main(void)
{
    assert(atexit(check_final_egl_shutdown) == 0);
    test_shared_display_survives_compositor_handoff();
    test_overlay_draw_lock();
    assert(display_initialized && !display_terminations);
    return 0;
}
