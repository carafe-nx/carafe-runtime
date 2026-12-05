#include "graphics_internal.h"

#if defined(__SWITCH__)

#include <EGL/egl.h>
#include <stdlib.h>
#include <switch.h>
#include <vulkan/vulkan.h>

extern bool nvk_switch_export_memory(VkDeviceMemory memory, uint32_t *out_nvmap_id, void **out_reference);
extern void nvk_switch_release_memory_reference(void *reference);

enum { SWITCH_FRAMEBUFFER_BUFFERS = 3 };

static Framebuffer switch_framebuffer;

static RuntimeStatus switch_open_framebuffer(void *context, uint32_t width, uint32_t height)
{
    (void)context;
    NWindow *window = nwindowGetDefault();
    if (!window)
        return RUNTIME_STATUS_NOT_FOUND;
    Result result = framebufferCreate(&switch_framebuffer, window, width, height, PIXEL_FORMAT_RGBA_8888,
                                      SWITCH_FRAMEBUFFER_BUFFERS);
    if (R_FAILED(result))
        return RUNTIME_STATUS_IO_ERROR;
    result = framebufferMakeLinear(&switch_framebuffer);
    if (R_FAILED(result)) {
        framebufferClose(&switch_framebuffer);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus switch_begin_framebuffer(void *context, GraphicsFramebuffer *out_frame)
{
    (void)context;
    uint32_t stride;
    uint32_t *pixels = framebufferBegin(&switch_framebuffer, &stride);
    if (!pixels)
        return RUNTIME_STATUS_IO_ERROR;
    *out_frame = (GraphicsFramebuffer){
        pixels, GRAPHICS_DISPLAY_WIDTH, GRAPHICS_DISPLAY_HEIGHT, stride / sizeof(*pixels)
    };
    return RUNTIME_STATUS_OK;
}

static void switch_end_framebuffer(void *context)
{
    (void)context;
    framebufferEnd(&switch_framebuffer);
}

static void switch_close_framebuffer(void *context)
{
    (void)context;
    framebufferClose(&switch_framebuffer);
}

static RuntimeStatus vulkan_status(VkResult result)
{
    switch (result) {
    case VK_SUCCESS:
    case VK_SUBOPTIMAL_KHR:
        return RUNTIME_STATUS_OK;
    case VK_ERROR_OUT_OF_HOST_MEMORY:
    case VK_ERROR_OUT_OF_DEVICE_MEMORY:
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    case VK_ERROR_OUT_OF_DATE_KHR:
    case VK_ERROR_SURFACE_LOST_KHR:
        return RUNTIME_STATUS_NOT_FOUND;
    case VK_ERROR_FEATURE_NOT_PRESENT:
    case VK_ERROR_EXTENSION_NOT_PRESENT:
    case VK_ERROR_FORMAT_NOT_SUPPORTED:
        return RUNTIME_STATUS_NOT_SUPPORTED;
    case VK_NOT_READY:
    case VK_TIMEOUT:
    case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR:
        return RUNTIME_STATUS_BUSY;
    default:
        return RUNTIME_STATUS_IO_ERROR;
    }
}

static RuntimeStatus switch_get_window(void *context, void **out_native_window)
{
    (void)context;
    NWindow *native_window = nwindowGetDefault();
    if (!native_window)
        return RUNTIME_STATUS_NOT_FOUND;
    *out_native_window = native_window;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus switch_acquire_window(void *context, void *native_window, const GraphicsWindowRequest *request)
{
    (void)context;
    Result result = nwindowSetDimensions(native_window, request->width, request->height);
    return R_SUCCEEDED(result) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
}

static void switch_release_window(void *context, void *native_window, GraphicsSurfaceSource source)
{
    (void)context;
    (void)native_window;
    (void)source;
}

static RuntimeStatus switch_create_swapchain(void *context, const GraphicsSwapchainRequest *request,
                                              uint64_t *out_native_swapchain)
{
    (void)context;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkResult result = vkCreateSwapchainKHR((VkDevice)request->device, request->create_info, request->allocator,
                                           &swapchain);
    if (request->out_native_result)
        *request->out_native_result = result;
    if (result == VK_SUCCESS)
        *out_native_swapchain = (uint64_t)(uintptr_t)swapchain;
    return vulkan_status(result);
}

static void switch_destroy_swapchain(void *context, uintptr_t device, uint64_t native_swapchain,
                                      const void *allocator)
{
    (void)context;
    vkDestroySwapchainKHR((VkDevice)device, (VkSwapchainKHR)(uintptr_t)native_swapchain, allocator);
}

static RuntimeStatus switch_present(void *context, const GraphicsPresentRequest *request, uint64_t native_swapchain)
{
    (void)context;
    if (request->source == GRAPHICS_SURFACE_OPENGL) {
        EGLDisplay display = eglGetCurrentDisplay();
        EGLSurface surface = eglGetCurrentSurface(EGL_DRAW);
        if (display == EGL_NO_DISPLAY || surface == EGL_NO_SURFACE)
            return RUNTIME_STATUS_NOT_FOUND;
        return eglSwapBuffers(display, surface) == EGL_TRUE ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
    }

    const VkPresentInfoKHR *info = request->native_info;
    if (info->sType != VK_STRUCTURE_TYPE_PRESENT_INFO_KHR || info->swapchainCount != 1 || !info->pSwapchains ||
        info->pSwapchains[0] != (VkSwapchainKHR)(uintptr_t)native_swapchain)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    VkResult result = vkQueuePresentKHR((VkQueue)request->queue, info);
    if (request->out_native_result)
        *request->out_native_result = result;
    return vulkan_status(result);
}

static RuntimeStatus switch_submit(void *context, const GraphicsSubmitRequest *request)
{
    (void)context;
    VkResult result = vkQueueSubmit((VkQueue)request->queue, request->submission_count, request->native_submissions,
                                     (VkFence)(uintptr_t)request->fence);
    if (request->out_native_result)
        *request->out_native_result = result;
    return vulkan_status(result);
}

static RuntimeStatus switch_export_memory(void *context, uint64_t native_memory, uint32_t *out_nvmap_id,
                                           void **out_reference)
{
    (void)context;
    bool exported = nvk_switch_export_memory((VkDeviceMemory)(uintptr_t)native_memory, out_nvmap_id, out_reference);
    return exported ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_SUPPORTED;
}

static void switch_release_memory(void *context, void *reference)
{
    (void)context;
    nvk_switch_release_memory_reference(reference);
}

static RuntimeStatus switch_configure_cache(void *context, const GraphicsShaderCache *cache)
{
    (void)context;
    if (cache->mesa_directory && setenv("MESA_SHADER_CACHE_DIR", cache->mesa_directory, 1) != 0)
        return RUNTIME_STATUS_IO_ERROR;
    if (setenv("MESA_SHADER_CACHE_DISABLE", cache->enabled ? "false" : "true", 1) != 0)
        return RUNTIME_STATUS_IO_ERROR;
    return RUNTIME_STATUS_OK;
}

const GraphicsBackendOps graphics_platform_backend = {
    .get_window = switch_get_window,
    .acquire_window = switch_acquire_window,
    .release_window = switch_release_window,
    .create_swapchain = switch_create_swapchain,
    .destroy_swapchain = switch_destroy_swapchain,
    .present = switch_present,
    .submit = switch_submit,
    .export_memory = switch_export_memory,
    .release_memory = switch_release_memory,
    .configure_shader_cache = switch_configure_cache,
    .open_framebuffer = switch_open_framebuffer,
    .begin_framebuffer = switch_begin_framebuffer,
    .end_framebuffer = switch_end_framebuffer,
    .close_framebuffer = switch_close_framebuffer
};

#else

const GraphicsBackendOps graphics_platform_backend = {0};

#endif
