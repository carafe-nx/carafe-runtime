#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>

#include "memory_internal.h"

enum {
    MEMORY_SVC_SET_PROCESS_PERMISSION = 0x73,
    MEMORY_SVC_MAP_PROCESS = 0x74,
    MEMORY_SVC_UNMAP_PROCESS = 0x75,
    MEMORY_SVC_MAP_PROCESS_CODE = 0x77,
    MEMORY_SVC_UNMAP_PROCESS_CODE = 0x78
};

static RuntimeStatus kernel_status(Result result)
{
    if (R_SUCCEEDED(result))
        return RUNTIME_STATUS_OK;
    if (R_MODULE(result) == Module_Kernel) {
        switch (R_DESCRIPTION(result)) {
        case KernelError_OutOfMemory:
        case KernelError_ResourceExhausted:
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        case KernelError_InvalidMemoryState:
            return RUNTIME_STATUS_BUSY;
        default:
            break;
        }
    }
    return RUNTIME_STATUS_IO_ERROR;
}

static bool code_memory_available(void)
{
    return envGetOwnProcessHandle() != INVALID_HANDLE &&
        envIsSyscallHinted(MEMORY_SVC_SET_PROCESS_PERMISSION) &&
        envIsSyscallHinted(MEMORY_SVC_MAP_PROCESS_CODE) &&
        envIsSyscallHinted(MEMORY_SVC_UNMAP_PROCESS_CODE);
}

static bool section_alias_available(void)
{
    return code_memory_available() && envIsSyscallHinted(MEMORY_SVC_MAP_PROCESS) &&
        envIsSyscallHinted(MEMORY_SVC_UNMAP_PROCESS);
}

static RuntimeStatus kernel_range_available(MemoryAddressRange requested, bool top_down, uint64_t *out_resume)
{
    uint64_t cursor = top_down ? requested.end - 1 : requested.start;
    for (;;) {
        MemoryInfo region;
        uint32_t page_info;
        if (R_FAILED(svcQueryMemory(&region, &page_info, cursor)) || region.addr > cursor || !region.size)
            return RUNTIME_STATUS_IO_ERROR;
        uint64_t end = region.size > UINT64_MAX - region.addr ? UINT64_MAX : region.addr + region.size;
        if (end <= cursor)
            return RUNTIME_STATUS_IO_ERROR;
        if (region.type != MemType_Unmapped) {
            if (out_resume)
                *out_resume = top_down ? region.addr : end;
            return RUNTIME_STATUS_ALREADY_EXISTS;
        }
        if (top_down ? region.addr <= requested.start : end >= requested.end)
            return RUNTIME_STATUS_OK;
        cursor = top_down ? region.addr - 1 : end;
    }
}

RuntimeStatus memory_platform_reserve(MemoryAllocationRegion *region, bool top_down, uint64_t *out_resume)
{
    RuntimeMemoryState *state = region->owner->state;
    MemoryAddressRange requested = {region->view.address, region->view.address + region->view.size};
    for (size_t index = 0; index < MEMORY_KERNEL_RANGE_COUNT; ++index) {
        const MemoryAddressRange *excluded = &state->excluded_ranges[index];
        if (excluded->start < excluded->end && excluded->start < requested.end && requested.start < excluded->end) {
            if (out_resume)
                *out_resume = top_down ? excluded->start : excluded->end;
            return RUNTIME_STATUS_ALREADY_EXISTS;
        }
    }
    virtmemLock();
    RuntimeStatus status = kernel_range_available(requested, top_down, out_resume);
    if (status == RUNTIME_STATUS_OK) {
        region->reservation = virtmemAddReservation((void *)(uintptr_t)requested.start, region->view.size);
        if (!region->reservation)
            status = RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    virtmemUnlock();
    return status;
}

static RuntimeStatus unmap_code(uint64_t address, void *source, size_t size)
{
    return kernel_status(svcUnmapProcessCodeMemory(envGetOwnProcessHandle(), address, (uintptr_t)source, size));
}

static RuntimeStatus set_code_protection(uint64_t address, size_t size, MemoryProtection protection)
{
    uint32_t permission = Perm_None;
    if (protection & MEMORY_PROTECTION_READ)
        permission |= Perm_R;
    if (protection & MEMORY_PROTECTION_WRITE)
        permission |= Perm_W;
    if (protection & MEMORY_PROTECTION_EXECUTE)
        permission |= Perm_X;
    RuntimeStatus status = kernel_status(svcSetProcessMemoryPermission(envGetOwnProcessHandle(),
                                                                      address, size, permission));
    if (status == RUNTIME_STATUS_OK && (protection & MEMORY_PROTECTION_EXECUTE))
        armICacheInvalidate((void *)(uintptr_t)address, size);
    return status;
}

static RuntimeStatus map_code(uint64_t address, void *source, size_t size,
                              MemoryProtection protection, bool *mapped)
{
    if (protection & MEMORY_PROTECTION_EXECUTE)
        armDCacheFlush(source, size);
    RuntimeStatus status = kernel_status(svcMapProcessCodeMemory(envGetOwnProcessHandle(), address,
                                                                (uintptr_t)source, size));
    if (status != RUNTIME_STATUS_OK)
        return status;
    *mapped = true;
    status = set_code_protection(address, size, protection);
    if (status != RUNTIME_STATUS_OK) {
        RuntimeStatus cleanup = unmap_code(address, source, size);
        if (cleanup == RUNTIME_STATUS_OK)
            *mapped = false;
        memory_report_cleanup(cleanup);
    }
    return status;
}

static void release_reservation(void *reservation)
{
    virtmemLock();
    virtmemRemoveReservation(reservation);
    virtmemUnlock();
}

static void release_source(RuntimeMemoryState *state, void *source, size_t size)
{
    free(source);
    memory_heap_uncharge(state, size);
}

RuntimeStatus memory_platform_release(MemoryAllocationRegion *region)
{
    if (region->source_mapped) {
        RuntimeStatus status = unmap_code(region->view.address, region->source, region->view.size);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    if (region->source)
        release_source(region->owner->state, region->source, region->view.size);
    release_reservation(region->reservation);
    return RUNTIME_STATUS_OK;
}

static void *allocate_source(RuntimeMemoryState *state, size_t size, uint64_t address)
{
    if (!memory_heap_can_charge(state, size))
        return NULL;
    size_t alignment = MEMORY_PAGE_SIZE;
    if (!(address % MEMORY_LARGE_ALIGNMENT) && !(size % MEMORY_LARGE_ALIGNMENT))
        alignment = MEMORY_LARGE_ALIGNMENT;
    void *source = memalign(alignment, size);
    if (!source)
        return NULL;
    memset(source, 0, size);
    memory_heap_charge(state, size);
    return source;
}

static RuntimeStatus update_code_mapping(MemoryAllocationRegion *region, MemoryProtection protection)
{
    uint64_t address = region->view.address;
    size_t size = region->view.size;
    if (!region->source_mapped)
        return map_code(address, region->source, size, protection, &region->source_mapped);
    if (!(region->protection & MEMORY_PROTECTION_WRITE) || (protection & MEMORY_PROTECTION_WRITE))
        return set_code_protection(address, size, protection);

    RuntimeStatus status = unmap_code(address, region->source, size);
    if (status != RUNTIME_STATUS_OK)
        return status;
    region->source_mapped = false;
    status = map_code(address, region->source, size, protection, &region->source_mapped);
    if (status != RUNTIME_STATUS_OK && !region->source_mapped) {
        RuntimeStatus restored = map_code(address, region->source, size, region->protection, &region->source_mapped);
        if (restored != RUNTIME_STATUS_OK)
            region->protection = MEMORY_PROTECTION_NONE;
        memory_report_cleanup(restored);
    }
    return status;
}

RuntimeStatus memory_platform_protect(MemoryAllocationRegion *region, MemoryProtection protection)
{
    if (region->protection == protection)
        return RUNTIME_STATUS_OK;
    if (!code_memory_available())
        return RUNTIME_STATUS_NOT_SUPPORTED;
    if (!region->source) {
        region->source = allocate_source(region->owner->state, region->view.size, region->view.address);
        if (!region->source)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    RuntimeStatus status = update_code_mapping(region, protection);
    if (status == RUNTIME_STATUS_OK)
        region->protection = protection;
    return status;
}

static void *reserve_anchor(size_t size, void **out_reservation)
{
    virtmemLock();
    void *address = virtmemFindCodeMemory(size, MEMORY_PAGE_SIZE);
    if (address) {
        *out_reservation = virtmemAddReservation(address, size);
        if (!*out_reservation)
            address = NULL;
    }
    virtmemUnlock();
    return address;
}

RuntimeStatus memory_platform_backing_create(SectionObject *section)
{
    if (!section_alias_available())
        return RUNTIME_STATUS_NOT_SUPPORTED;
    MemoryPlatformBacking *backing = &section->anonymous;
    void *address = reserve_anchor(section->size, &backing->reservation);
    if (!address)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    backing->anchor = (uintptr_t)address;
    backing->source = allocate_source(section->state, section->size, backing->anchor);
    RuntimeStatus status = RUNTIME_STATUS_OUT_OF_MEMORY;
    bool mapped = false;
    if (backing->source) {
        status = map_code(backing->anchor, backing->source, section->size,
                          MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE, &mapped);
    }
    if (status == RUNTIME_STATUS_OK)
        return status;
    if (mapped) {
        backing->needs_cleanup = true;
        return status;
    }
    if (backing->source)
        release_source(section->state, backing->source, section->size);
    release_reservation(backing->reservation);
    *backing = (MemoryPlatformBacking){0};
    return status;
}

RuntimeStatus memory_platform_backing_destroy(SectionObject *section)
{
    MemoryPlatformBacking *backing = &section->anonymous;
    RuntimeStatus status = unmap_code(backing->anchor, backing->source, section->size);
    if (status != RUNTIME_STATUS_OK)
        return status;
    release_source(section->state, backing->source, section->size);
    release_reservation(backing->reservation);
    *backing = (MemoryPlatformBacking){0};
    return RUNTIME_STATUS_OK;
}

RuntimeStatus memory_platform_alias_map(MemoryAllocationRegion *region, size_t offset, MemoryProtection protection)
{
    if (protection == MEMORY_PROTECTION_NONE)
        return RUNTIME_STATUS_OK;
    if (protection != (MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE))
        return RUNTIME_STATUS_NOT_SUPPORTED;
    uint64_t source = region->section->anonymous.anchor + offset;
    void *address = (void *)(uintptr_t)region->view.address;
    RuntimeStatus status = kernel_status(svcMapProcessMemory(address, envGetOwnProcessHandle(),
                                                            source, region->view.size));
    if (status == RUNTIME_STATUS_OK)
        region->alias = (void *)(uintptr_t)source;
    return status;
}

RuntimeStatus memory_platform_alias_unmap(MemoryAllocationRegion *region)
{
    if (!region->alias)
        return RUNTIME_STATUS_OK;
    return kernel_status(svcUnmapProcessMemory((void *)(uintptr_t)region->view.address, envGetOwnProcessHandle(),
                                              (uintptr_t)region->alias, region->view.size));
}
