#include "wine_bridge_internal.h"

RuntimeStatus wine_bridge_set_fex_callbacks(RuntimeContext *runtime,
                                            const TranslationFexBridge *operations, void *context)
{
    return translation_register_fex_bridge(runtime, operations, context);
}

static RuntimeStatus guest_memory_context(RuntimeContext *runtime, GuestProcess *process,
                                          GuestMemoryContext **out_context)
{
    return memory_context_get(runtime, processes_guest_memory_pid(process) ? process : NULL, out_context);
}

RuntimeStatus wine_bridge_mmap(RuntimeContext *runtime, GuestProcess *process, const MemoryAllocationRequest *request,
                            MemoryView *out_view)
{
    GuestMemoryContext *memory;
    RuntimeStatus status = guest_memory_context(runtime, process, &memory);
    return status == RUNTIME_STATUS_OK ? memory_allocate(memory, request, out_view) : status;
}

RuntimeStatus wine_bridge_munmap(RuntimeContext *runtime, GuestProcess *process, MemoryView view)
{
    GuestMemoryContext *memory;
    RuntimeStatus status = guest_memory_context(runtime, process, &memory);
    return status == RUNTIME_STATUS_OK ? memory_release(memory, view) : status;
}

RuntimeStatus wine_bridge_mprotect(RuntimeContext *runtime, GuestProcess *process, MemoryView view,
                                MemoryProtection protection)
{
    GuestMemoryContext *memory;
    RuntimeStatus status = guest_memory_context(runtime, process, &memory);
    return status == RUNTIME_STATUS_OK ? memory_protect(memory, view, protection) : status;
}

RuntimeStatus wine_bridge_alloc_native(RuntimeContext *runtime, size_t size, size_t alignment,
                                           void **out_address)
{
    const MemoryHotPath *operations = hot_path_get_memory(runtime_hot_path(runtime));
    return operations ? operations->allocate(runtime, size, alignment, out_address) : RUNTIME_STATUS_NOT_SUPPORTED;
}

RuntimeStatus wine_bridge_free_native(RuntimeContext *runtime, void *address, size_t size)
{
    const MemoryHotPath *operations = hot_path_get_memory(runtime_hot_path(runtime));
    return operations ? operations->release(runtime, address, size) : RUNTIME_STATUS_NOT_SUPPORTED;
}

RuntimeStatus wine_bridge_anon_mmap_fixed(RuntimeContext *runtime, GuestProcess *process,
                                      const MemoryAllocationRequest *request, MemoryView *out_view)
{
    if (!request || !request->placement.address)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return wine_bridge_mmap(runtime, process, request, out_view);
}

RuntimeStatus wine_bridge_anon_mmap_alloc(RuntimeContext *runtime, GuestProcess *process,
                                      const MemoryAllocationRequest *request, MemoryView *out_view)
{
    if (!request || request->placement.address)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return wine_bridge_mmap(runtime, process, request, out_view);
}

RuntimeStatus wine_bridge_protect_fex_page(RuntimeContext *runtime, const TranslationGuest *guest,
                                       uintptr_t address, uint32_t enable)
{
    const TranslationJitHotPath *operations = translation_get_jit_hot_path(runtime);
    return operations ? operations->protect_code(runtime, guest, address, enable) : RUNTIME_STATUS_NOT_SUPPORTED;
}

RuntimeStatus wine_bridge_fex_enter(RuntimeContext *runtime, GuestProcess *process, uintptr_t entry_point)
{
    const TranslationHotPath *operations = hot_path_get_translation(runtime_hot_path(runtime));
    return operations ? operations->execute(runtime, process, entry_point) : RUNTIME_STATUS_NOT_SUPPORTED;
}

RuntimeStatus wine_bridge_fex_exception(RuntimeContext *runtime, GuestProcess *process, void *exception_context)
{
    const TranslationHotPath *operations = hot_path_get_translation(runtime_hot_path(runtime));
    return operations ? operations->handle_exception(runtime, process, exception_context) : RUNTIME_STATUS_NOT_SUPPORTED;
}

WineBridgeNtStatus wine_bridge_fex_protect_code(TranslationFexProtection *protection)
{
    return (WineBridgeNtStatus)translation_fex_unix_call(TRANSLATION_FEX_PROTECT_CODE, protection);
}

WineBridgeNtStatus wine_bridge_fex_exception_attach(void)
{
    return (WineBridgeNtStatus)translation_fex_unix_call(TRANSLATION_FEX_ATTACH_THREAD, NULL);
}

RuntimeStatus wine_bridge_vk_submit(RuntimeContext *runtime, const GraphicsSubmitRequest *request)
{
    const GraphicsHotPath *operations = hot_path_get_graphics(runtime_hot_path(runtime));
    return operations ? operations->submit(runtime, request, sizeof(*request)) : RUNTIME_STATUS_NOT_SUPPORTED;
}

RuntimeStatus wine_bridge_guest_process_create(RuntimeContext *runtime, uint32_t parent_id, const GuestProcessCreateInfo *info, GuestObjectHandle *out_process)
{
    return processes_guest_process_create(runtime, parent_id, info, out_process);
}

RuntimeStatus wine_bridge_guest_process_inherit_handles(RuntimeContext *runtime, uint32_t parent_id, uint32_t child_id, const GuestInheritedHandles *info)
{
    return processes_guest_process_inherit_handles(runtime, parent_id, child_id, info);
}

RuntimeStatus wine_bridge_guest_process_arm(RuntimeContext *runtime, uint32_t process_id)
{
    return processes_guest_process_arm(runtime, process_id);
}

RuntimeStatus wine_bridge_guest_process_destroy_failed(RuntimeContext *runtime, uint32_t process_id, uint32_t exit_code)
{
    return processes_guest_process_destroy_failed(runtime, process_id, exit_code);
}

RuntimeStatus wine_bridge_guest_process_queue_exited_thread(RuntimeContext *runtime, uint32_t process_id, void (*cleanup)(void *), void *data)
{
    return processes_guest_process_queue_exited_thread(runtime, process_id, cleanup, data);
}

RuntimeStatus wine_bridge_guest_process_is_exiting(RuntimeContext *runtime, uint32_t process_id, bool *out_exiting, uint32_t *out_exit_code)
{
    return processes_guest_process_is_exiting(runtime, process_id, out_exiting, out_exit_code);
}

RuntimeStatus wine_bridge_guest_process_begin_exit(RuntimeContext *runtime, uint32_t process_id, uint32_t excluded_thread_id, uint32_t exit_code)
{
    return processes_guest_process_begin_exit(runtime, process_id, excluded_thread_id, exit_code);
}

RuntimeStatus wine_bridge_guest_process_terminate_others(RuntimeContext *runtime, uint32_t process_id, uint32_t excluded_thread_id, uint32_t exit_code)
{
    return processes_guest_process_terminate_others(runtime, process_id, excluded_thread_id, exit_code);
}

RuntimeStatus wine_bridge_guest_process_terminate_handle(RuntimeContext *runtime, uint32_t caller_id, ServerHandle handle, uint32_t exit_code)
{
    return processes_guest_process_terminate_handle(runtime, caller_id, handle, exit_code);
}

RuntimeStatus wine_bridge_guest_process_query(RuntimeContext *runtime, uint32_t caller_id, ServerHandle handle, GuestProcessRecord *out_record)
{
    return processes_guest_process_query(runtime, caller_id, handle, out_record);
}

RuntimeStatus wine_bridge_fex_jit_create(RuntimeContext *runtime, const TranslationGuest *guest,
                                    size_t size, TranslationCodeRange *out_range)
{
    const TranslationJitHotPath *operations = translation_get_jit_hot_path(runtime);
    return operations ? operations->allocate(runtime, guest, size, out_range) : RUNTIME_STATUS_NOT_SUPPORTED;
}

RuntimeStatus wine_bridge_fex_jit_close(RuntimeContext *runtime, const TranslationGuest *guest,
                                    uintptr_t executable, size_t size)
{
    const TranslationJitHotPath *operations = translation_get_jit_hot_path(runtime);
    return operations ? operations->release(runtime, guest, executable, size) : RUNTIME_STATUS_NOT_SUPPORTED;
}

RuntimeStatus wine_bridge_fex_jit_flush(RuntimeContext *runtime, const TranslationGuest *guest,
                                    uintptr_t executable, size_t size)
{
    const TranslationJitHotPath *operations = translation_get_jit_hot_path(runtime);
    return operations ? operations->flush(runtime, guest, executable, size) : RUNTIME_STATUS_NOT_SUPPORTED;
}

RuntimeStatus wine_bridge_fex_jit_find(RuntimeContext *runtime, const TranslationGuest *guest,
                                    uintptr_t executable, TranslationCodeRange *out_range)
{
    const TranslationJitHotPath *operations = translation_get_jit_hot_path(runtime);
    return operations ? operations->find_code_range(runtime, guest, executable, out_range) : RUNTIME_STATUS_NOT_SUPPORTED;
}

RuntimeStatus wine_bridge_fex_jit_size(RuntimeContext *runtime, const TranslationGuest *guest,
                                   uintptr_t executable, size_t *out_size)
{
    if (!out_size)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    TranslationCodeRange range;
    RuntimeStatus status = wine_bridge_fex_jit_find(runtime, guest, executable, &range);
    if (status == RUNTIME_STATUS_OK)
        *out_size = range.size;
    return status;
}

RuntimeStatus wine_bridge_vk_export_memory(RuntimeContext *runtime, GuestProcess *process, uint64_t native_memory,
                                       GraphicsSharedMemory *out_memory)
{
    return graphics_export_memory(runtime, process, native_memory, out_memory);
}

RuntimeStatus wine_bridge_vk_retain_memory_reference(RuntimeContext *runtime, GuestProcess *process,
                                                 GraphicsMemoryExport handle)
{
    return graphics_retain_memory(runtime, process, handle);
}

RuntimeStatus wine_bridge_vk_release_memory_reference(RuntimeContext *runtime, GuestProcess *process,
                                                  GraphicsMemoryExport handle)
{
    return graphics_release_memory(runtime, process, handle);
}

RuntimeStatus wine_bridge_vk_reserve_window(RuntimeContext *runtime, const GraphicsWindowRequest *request, void **out_native_window)
{
    return graphics_reserve_window(runtime, request, out_native_window);
}

RuntimeStatus wine_bridge_vk_take_window(RuntimeContext *runtime, GraphicsWindow window)
{
    return graphics_take_window(runtime, window);
}

RuntimeStatus wine_bridge_vk_release_window(RuntimeContext *runtime, GraphicsWindow window)
{
    return graphics_release_window(runtime, window);
}

RuntimeStatus wine_bridge_vk_swapchain_create(RuntimeContext *runtime, const GraphicsSwapchainRequest *request, GraphicsSwapchainResult *out_swapchain)
{
    return graphics_swapchain_create(runtime, request, out_swapchain);
}

RuntimeStatus wine_bridge_vk_swapchain_made(RuntimeContext *runtime, const GraphicsSwapchainRequest *request, uint64_t native_swapchain, GraphicsSwapchain *out_swapchain)
{
    return graphics_swapchain_made(runtime, request, native_swapchain, out_swapchain);
}

RuntimeStatus wine_bridge_vk_swapchain_gone(RuntimeContext *runtime, GraphicsWindow window, GraphicsSwapchain swapchain)
{
    return graphics_swapchain_gone(runtime, window, swapchain);
}

RuntimeStatus wine_bridge_vk_swapchain_destroy(RuntimeContext *runtime, GraphicsWindow window, GraphicsSwapchain swapchain)
{
    return graphics_swapchain_destroy(runtime, window, swapchain);
}

RuntimeStatus wine_bridge_vk_displace_screen(RuntimeContext *runtime, GraphicsWindow window)
{
    return graphics_displace_screen(runtime, window);
}

RuntimeStatus wine_bridge_gl_acquire_window(RuntimeContext *runtime, const GraphicsWindowRequest *request, void **out_native_window)
{
    return graphics_gl_acquire_window(runtime, request, out_native_window);
}

RuntimeStatus wine_bridge_gl_release_window(RuntimeContext *runtime, GraphicsWindow window)
{
    return graphics_gl_release_window(runtime, window);
}

RuntimeStatus wine_bridge_window_picture_presented(RuntimeContext *runtime, GraphicsWindow window)
{
    return graphics_window_picture_presented(runtime, window);
}

RuntimeStatus wine_bridge_vk_present(RuntimeContext *runtime, const GraphicsPresentRequest *request)
{
    if (!request || request->source != GRAPHICS_SURFACE_VULKAN)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return graphics_present(runtime, request);
}

RuntimeStatus wine_bridge_gl_present(RuntimeContext *runtime, const GraphicsPresentRequest *request)
{
    if (!request || request->source != GRAPHICS_SURFACE_OPENGL)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return graphics_present(runtime, request);
}
