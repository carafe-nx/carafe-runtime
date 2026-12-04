#include <stdlib.h>
#include <switch.h>

#include "translation_internal.h"

enum {
    CREATE_CODE_MEMORY_SYSCALL = 0x4b,
    CONTROL_CODE_MEMORY_SYSCALL = 0x4c
};

typedef struct SwitchCodeMemory {
    void *pages;
    Handle handle;
    bool writable_mapped;
    bool executable_mapped;
} SwitchCodeMemory;

static RuntimeStatus code_memory_status(Result result)
{
    if (R_SUCCEEDED(result))
        return RUNTIME_STATUS_OK;
    if (R_MODULE(result) == Module_Kernel) {
        if (R_DESCRIPTION(result) == KernelError_OutOfMemory ||
            R_DESCRIPTION(result) == KernelError_ResourceExhausted)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    return RUNTIME_STATUS_IO_ERROR;
}

static RuntimeStatus map_code(TranslationJitBacking *backing, SwitchCodeMemory *native, size_t size)
{
    Result result = svcControlCodeMemory(native->handle, CodeMapOperation_MapOwner,
        (void *)(uintptr_t)backing->writable.address, size, Perm_Rw);
    if (R_FAILED(result))
        return code_memory_status(result);
    native->writable_mapped = true;
    result = svcControlCodeMemory(native->handle, CodeMapOperation_MapSlave,
        (void *)(uintptr_t)backing->executable.address, size, Perm_Rx);
    native->executable_mapped = R_SUCCEEDED(result);
    return code_memory_status(result);
}

RuntimeStatus translation_jit_open_backing(GuestMemoryContext *root, RuntimeContext *runtime, size_t size,
                                           TranslationJitBacking *backing)
{
    (void)runtime;
    if (!envIsSyscallHinted(CREATE_CODE_MEMORY_SYSCALL) || !envIsSyscallHinted(CONTROL_CODE_MEMORY_SYSCALL))
        return RUNTIME_STATUS_NOT_SUPPORTED;

    SwitchCodeMemory *native = calloc(1, sizeof(*native));
    if (!native)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    native->handle = INVALID_HANDLE;
    backing->native = native;

    const MemoryAllocationRequest request = {.size = size, .placement.flags = MEMORY_PLACEMENT_TOP_DOWN};
    RuntimeStatus status = memory_allocate(root, &request, &backing->writable);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = memory_allocate(root, &request, &backing->executable);
    if (status != RUNTIME_STATUS_OK)
        return status;

    size_t alignment = size % MEMORY_LARGE_ALIGNMENT ? MEMORY_PAGE_SIZE : MEMORY_LARGE_ALIGNMENT;
    native->pages = aligned_alloc(alignment, size);
    if (!native->pages)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    Handle handle;
    Result result = svcCreateCodeMemory(&handle, native->pages, size);
    if (R_FAILED(result))
        return code_memory_status(result);
    native->handle = handle;
    return map_code(backing, native, size);
}

static RuntimeStatus unmap_code(Handle handle, CodeMapOperation operation, MemoryView view, bool *mapped)
{
    if (!*mapped)
        return RUNTIME_STATUS_OK;
    Result result = svcControlCodeMemory(handle, operation, (void *)(uintptr_t)view.address,
                                         view.size, Perm_None);
    if (R_SUCCEEDED(result))
        *mapped = false;
    return code_memory_status(result);
}

static RuntimeStatus release_reservation(GuestMemoryContext *root, MemoryView *view)
{
    if (!view->address)
        return RUNTIME_STATUS_OK;
    RuntimeStatus status = memory_release(root, *view);
    if (status == RUNTIME_STATUS_OK)
        *view = (MemoryView){0};
    return status;
}

RuntimeStatus translation_jit_close_backing(GuestMemoryContext *root, TranslationJitBacking *backing)
{
    SwitchCodeMemory *native = backing->native;
    if (native) {
        RuntimeStatus status = unmap_code(native->handle, CodeMapOperation_UnmapSlave,
                                           backing->executable, &native->executable_mapped);
        if (status != RUNTIME_STATUS_OK)
            return status;
        status = unmap_code(native->handle, CodeMapOperation_UnmapOwner,
                            backing->writable, &native->writable_mapped);
        if (status != RUNTIME_STATUS_OK)
            return status;
        if (native->handle != INVALID_HANDLE) {
            Result result = svcCloseHandle(native->handle);
            if (R_FAILED(result))
                return code_memory_status(result);
        }
        free(native->pages);
        free(native);
        backing->native = NULL;
    }
    RuntimeStatus status = release_reservation(root, &backing->executable);
    return status == RUNTIME_STATUS_OK ? release_reservation(root, &backing->writable) : status;
}

void translation_jit_flush_backing(uintptr_t writable, uintptr_t executable, size_t size)
{
    armDCacheFlush((void *)writable, size);
    armICacheInvalidate((void *)executable, size);
}
