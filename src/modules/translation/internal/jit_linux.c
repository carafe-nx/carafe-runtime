#include "translation_internal.h"

RuntimeStatus translation_jit_open_backing(GuestMemoryContext *root, RuntimeContext *runtime, size_t size,
                                           TranslationJitBacking *backing)
{
    const MemoryProtection readable = MEMORY_PROTECTION_READ;
    RuntimeStatus status = memory_section_create(runtime, size,
        readable | MEMORY_PROTECTION_WRITE | MEMORY_PROTECTION_EXECUTE, &backing->section);
    if (status != RUNTIME_STATUS_OK)
        return status;

    const MemoryPlacement placement = {.flags = MEMORY_PLACEMENT_TOP_DOWN};
    status = memory_section_map(root, backing->section, &placement, 0, size,
                                readable | MEMORY_PROTECTION_WRITE, &backing->writable);
    if (status != RUNTIME_STATUS_OK)
        return status;
    return memory_section_map(root, backing->section, &placement, 0, size,
                              readable | MEMORY_PROTECTION_EXECUTE, &backing->executable);
}

RuntimeStatus translation_jit_close_backing(GuestMemoryContext *root, TranslationJitBacking *backing)
{
    if (backing->executable.address) {
        RuntimeStatus status = memory_section_unmap(root, backing->executable.address);
        if (status != RUNTIME_STATUS_OK)
            return status;
        backing->executable = (MemoryView){0};
    }
    if (backing->writable.address) {
        RuntimeStatus status = memory_section_unmap(root, backing->writable.address);
        if (status != RUNTIME_STATUS_OK)
            return status;
        backing->writable = (MemoryView){0};
    }
    if (!backing->section)
        return RUNTIME_STATUS_OK;
    RuntimeStatus status = memory_section_release(backing->section);
    if (status == RUNTIME_STATUS_OK)
        backing->section = NULL;
    return status;
}

void translation_jit_flush_backing(uintptr_t writable, uintptr_t executable, size_t size)
{
    __builtin___clear_cache((char *)writable, (char *)(writable + size));
    __builtin___clear_cache((char *)executable, (char *)(executable + size));
}
