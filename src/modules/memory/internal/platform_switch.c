#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include <unistd.h>

#include "memory_internal.h"

enum {
    MEMORY_CODE_COMMIT_GRANULARITY = 0x10000,
    MEMORY_SVC_SET_PROCESS_PERMISSION = 0x73,
    MEMORY_SVC_MAP_PROCESS = 0x74,
    MEMORY_SVC_UNMAP_PROCESS = 0x75,
    MEMORY_SVC_MAP_PROCESS_CODE = 0x77,
    MEMORY_SVC_UNMAP_PROCESS_CODE = 0x78
};

struct MemoryCodeBacking {
    void *source;
    uint64_t address;
    size_t size;
    size_t references;
};

struct MemorySwitchSection {
    MemorySwitchAnchor *anchors;
    int descriptor;
    uint64_t size;
    bool anonymous;
};

struct MemorySwitchAnchor {
    MemorySwitchAnchor *next;
    MemorySwitchSection *section;
    MemoryPlatformBacking backing;
    uint64_t offset;
    size_t size;
    MemoryAllocationRegion *views;
};

static RuntimeStatus protect_shared_region(MemoryAllocationRegion *region, MemoryProtection protection);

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

static bool alias_region_available(void)
{
    uint64_t size = 0;
    return R_SUCCEEDED(svcGetInfo(&size, InfoType_AliasRegionSize, CUR_PROCESS_HANDLE, 0)) && size > 0;
}

static bool section_alias_available(void)
{
    return code_memory_available() && envIsSyscallHinted(MEMORY_SVC_MAP_PROCESS) &&
        envIsSyscallHinted(MEMORY_SVC_UNMAP_PROCESS) && alias_region_available();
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
    bool compact_guest = memory_compact_guest_overlaps(address, size);
    if (compact_guest)
        virtmemLock();
    RuntimeStatus status = kernel_status(svcMapProcessCodeMemory(envGetOwnProcessHandle(), address,
                                                                (uintptr_t)source, size));
    if (compact_guest)
        virtmemUnlock();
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

static void *backing_source(const MemoryAllocationRegion *region, const MemoryCodeBacking *backing)
{
    return (char *)backing->source + (region->view.address - backing->address);
}

static void *region_source(const MemoryAllocationRegion *region)
{
    return backing_source(region, region->code_backing);
}

static void release_backing(RuntimeMemoryState *state, MemoryCodeBacking *backing)
{
    if (backing && !--backing->references) {
        release_source(state, backing->source, backing->size);
        free(backing);
    }
}

static void release_code_backing(MemoryAllocationRegion *region)
{
    release_backing(region->owner->state, region->code_backing);
    region->code_backing = NULL;
}

RuntimeStatus memory_platform_release(MemoryAllocationRegion *region)
{
    if (region->shared_anchor) {
        RuntimeStatus status = memory_switch_shared_detach(region, true);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    if (region->source_mapped) {
        RuntimeStatus status = unmap_code(region->view.address, region_source(region), region->view.size);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    release_code_backing(region);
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
    void *source = memory_switch_allocate_backing(alignment, size);
    if (!source)
        return NULL;
    memset(source, 0, size);
    memory_heap_charge(state, size);
    return source;
}

static RuntimeStatus create_code_backing(MemoryAllocationRegion *region, size_t size,
                                         MemoryCodeBacking **out_backing)
{
    MemoryCodeBacking *backing = malloc(sizeof(*backing));
    if (!backing)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    void *source = allocate_source(region->owner->state, size, region->view.address);
    if (!source) {
        free(backing);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    *backing = (MemoryCodeBacking){.source = source, .address = region->view.address,
                                   .size = size, .references = 1};
    *out_backing = backing;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus map_region_code(MemoryAllocationRegion *region, MemoryProtection protection)
{
    return map_code(region->view.address, region_source(region), region->view.size, protection,
                    &region->source_mapped);
}

RuntimeStatus memory_switch_suspend_private_backing(MemoryAllocationRegion *region)
{
    if (!region->source_mapped)
        return RUNTIME_STATUS_OK;
    RuntimeStatus status = unmap_code(region->view.address, region_source(region), region->view.size);
    if (status == RUNTIME_STATUS_OK)
        region->source_mapped = false;
    return status;
}

RuntimeStatus memory_switch_restore_private_backing(MemoryAllocationRegion *region)
{
    if (!region->code_backing || region->source_mapped)
        return RUNTIME_STATUS_OK;
    RuntimeStatus status = map_region_code(region, region->protection);
    if (status != RUNTIME_STATUS_OK && !region->source_mapped)
        region->protection = MEMORY_PROTECTION_NONE;
    return status;
}

void memory_switch_discard_private_backing(MemoryAllocationRegion *region)
{
    release_code_backing(region);
}

static RuntimeStatus create_code_mapping(MemoryAllocationRegion *region, MemoryProtection protection)
{
    RuntimeStatus status = create_code_backing(region, region->view.size, &region->code_backing);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = map_region_code(region, protection);
    if (status != RUNTIME_STATUS_OK && !region->source_mapped)
        release_code_backing(region);
    return status;
}

static size_t smaller_backing_size(size_t size)
{
    size_t granularity = size > MEMORY_CODE_COMMIT_GRANULARITY ? MEMORY_CODE_COMMIT_GRANULARITY : MEMORY_PAGE_SIZE;
    size_t smaller = (size / 2) & ~(granularity - 1);
    return smaller > granularity ? smaller : granularity;
}

static RuntimeStatus map_backing_piece(MemoryAllocationRegion *region, size_t size, MemoryProtection protection)
{
    MemoryCodeBacking *backing;
    RuntimeStatus status = create_code_backing(region, size, &backing);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (size < region->view.size) {
        MemoryAllocationRegion *right;
        status = memory_split_region(region, region->view.address + size, &right);
        if (status != RUNTIME_STATUS_OK) {
            release_backing(region->owner->state, backing);
            return status;
        }
    }
    region->code_backing = backing;
    status = map_region_code(region, protection);
    if (status != RUNTIME_STATUS_OK && !region->source_mapped)
        release_code_backing(region);
    return status;
}

static void rollback_backing_pieces(MemoryAllocationRegion *first, uint64_t end)
{
    for (MemoryAllocationRegion *region = first; region->owner && region->view.address < end; region = region->next) {
        RuntimeStatus status = memory_switch_suspend_private_backing(region);
        if (status != RUNTIME_STATUS_OK) {
            memory_report_cleanup(status);
            continue;
        }
        release_code_backing(region);
        region->protection = MEMORY_PROTECTION_NONE;
    }
}

static RuntimeStatus create_fragmented_code_mapping(MemoryAllocationRegion *first, MemoryProtection protection)
{
    const uint64_t end = memory_region_end(first);
    size_t piece_size = smaller_backing_size(first->view.size);
    for (MemoryAllocationRegion *region = first; region->owner && region->view.address < end;) {
        size_t size = piece_size < region->view.size ? piece_size : region->view.size;
        RuntimeStatus status = map_backing_piece(region, size, protection);
        if (status == RUNTIME_STATUS_OK) {
            region->protection = protection;
            region = region->next;
        } else if (status == RUNTIME_STATUS_OUT_OF_MEMORY && size > MEMORY_PAGE_SIZE && !region->source_mapped) {
            piece_size = smaller_backing_size(size);
        } else {
            rollback_backing_pieces(first, end);
            return status;
        }
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus update_code_mapping(MemoryAllocationRegion *region, MemoryProtection protection)
{
    uint64_t address = region->view.address;
    size_t size = region->view.size;
    if (!region->source_mapped)
        return map_region_code(region, protection);
    if (!(region->protection & MEMORY_PROTECTION_WRITE) || (protection & MEMORY_PROTECTION_WRITE))
        return set_code_protection(address, size, protection);

    RuntimeStatus status = unmap_code(address, region_source(region), size);
    if (status != RUNTIME_STATUS_OK)
        return status;
    region->source_mapped = false;
    status = map_region_code(region, protection);
    if (status != RUNTIME_STATUS_OK && !region->source_mapped) {
        RuntimeStatus restored = map_region_code(region, region->protection);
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
    if (region->shared_anchor)
        return protect_shared_region(region, protection);
    if (!code_memory_available())
        return RUNTIME_STATUS_NOT_SUPPORTED;
    RuntimeStatus status = region->code_backing ? update_code_mapping(region, protection)
                                                : create_code_mapping(region, protection);
    if (status == RUNTIME_STATUS_OUT_OF_MEMORY && !region->code_backing && region->view.size > MEMORY_PAGE_SIZE)
        return create_fragmented_code_mapping(region, protection);
    if (status == RUNTIME_STATUS_OK)
        region->protection = protection;
    return status;
}

RuntimeStatus memory_platform_prepare_protection(MemoryAllocationRegion *region, uint64_t start, uint64_t end,
                                                 MemoryProtection protection)
{
    if (region->shared_anchor || region->code_backing || protection == MEMORY_PROTECTION_NONE ||
        (start == region->view.address && end == memory_region_end(region)))
        return RUNTIME_STATUS_OK;
    if (!code_memory_available())
        return RUNTIME_STATUS_NOT_SUPPORTED;

    const uint64_t chunk_mask = MEMORY_CODE_COMMIT_GRANULARITY - 1;
    uint64_t chunk_start = start & ~chunk_mask;
    if (chunk_start < region->view.address)
        chunk_start = region->view.address;
    uint64_t chunk_end = memory_region_end(region);
    if (end <= UINT64_MAX - chunk_mask) {
        uint64_t aligned_end = (end + chunk_mask) & ~chunk_mask;
        if (aligned_end < chunk_end)
            chunk_end = aligned_end;
    }
    if (chunk_start == start && chunk_end == end)
        return RUNTIME_STATUS_OK;

    RuntimeStatus status = memory_split_region(region, chunk_start, &region);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (chunk_end < memory_region_end(region)) {
        MemoryAllocationRegion *right;
        status = memory_split_region(region, chunk_end, &right);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    status = create_code_mapping(region, MEMORY_PROTECTION_NONE);
    return status == RUNTIME_STATUS_OUT_OF_MEMORY && !region->code_backing ? RUNTIME_STATUS_OK : status;
}

RuntimeStatus memory_platform_advise(MemoryAllocationRegion *region, uint32_t advice)
{
    if (advice != MEMORY_ADVICE_DONTNEED || !region->source_mapped)
        return RUNTIME_STATUS_OK;
    if (region->protection & MEMORY_PROTECTION_WRITE) {
        memset((void *)(uintptr_t)region->view.address, 0, region->view.size);
        return RUNTIME_STATUS_OK;
    }
    void *source = region_source(region);
    size_t size = region->view.size;
    RuntimeStatus status = unmap_code(region->view.address, source, size);
    if (status != RUNTIME_STATUS_OK)
        return status;
    region->source_mapped = false;
    memset(source, 0, size);
    status = map_region_code(region, region->protection);
    if (status != RUNTIME_STATUS_OK && !region->source_mapped)
        region->protection = MEMORY_PROTECTION_NONE;
    return status;
}

RuntimeStatus memory_platform_split(MemoryAllocationRegion *left, MemoryAllocationRegion *right)
{
    virtmemLock();
    VirtmemReservation *left_reservation = virtmemAddReservation(
        (void *)(uintptr_t)left->view.address, right->view.address - left->view.address);
    VirtmemReservation *right_reservation = left_reservation
        ? virtmemAddReservation((void *)(uintptr_t)right->view.address, right->view.size) : NULL;
    if (!right_reservation) {
        if (left_reservation)
            virtmemRemoveReservation(left_reservation);
        virtmemUnlock();
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    virtmemRemoveReservation(left->reservation);
    virtmemUnlock();
    left->reservation = left_reservation;
    right->reservation = right_reservation;
    if (right->code_backing)
        ++right->code_backing->references;
    if (right->shared_copy)
        ++right->shared_copy->references;
    if (right->shared_anchor)
        left->shared_next = right;
    return RUNTIME_STATUS_OK;
}

bool memory_platform_merge(MemoryAllocationRegion *left, MemoryAllocationRegion *right)
{
    if (left->shared_anchor || right->shared_anchor ||
        left->code_backing != right->code_backing || left->source_mapped != right->source_mapped)
        return false;
    virtmemLock();
    VirtmemReservation *reservation = virtmemAddReservation(
        (void *)(uintptr_t)left->view.address, left->view.size + right->view.size);
    if (reservation) {
        virtmemRemoveReservation(left->reservation);
        virtmemRemoveReservation(right->reservation);
    }
    virtmemUnlock();
    if (!reservation)
        return false;
    left->reservation = reservation;
    release_code_backing(right);
    return true;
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

static Result map_process_memory(void *address, Handle process, uint64_t source, size_t size)
{
    bool compact_guest = memory_compact_guest_overlaps((uintptr_t)address, size);
    if (compact_guest)
        virtmemLock();
    Result result = svcMapProcessMemory(address, process, source, size);
    if (compact_guest)
        virtmemUnlock();
    return result;
}

RuntimeStatus memory_platform_alias_map(MemoryAllocationRegion *region, size_t offset, MemoryProtection protection)
{
    if (protection == MEMORY_PROTECTION_NONE)
        return RUNTIME_STATUS_OK;
    if (protection != (MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE))
        return RUNTIME_STATUS_NOT_SUPPORTED;
    uint64_t source = region->section->anonymous.anchor + offset;
    void *address = (void *)(uintptr_t)region->view.address;
    RuntimeStatus status = kernel_status(map_process_memory(address, envGetOwnProcessHandle(),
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

RuntimeStatus memory_switch_section_create(int descriptor, uint64_t size, MemorySwitchSection **out_section)
{
    if (!section_alias_available())
        return RUNTIME_STATUS_NOT_SUPPORTED;
    MemorySwitchSection *section = calloc(1, sizeof(*section));
    if (!section)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    section->descriptor = descriptor;
    section->size = size;
    section->anonymous = memory_switch_is_anonymous(descriptor);
    *out_section = section;
    return RUNTIME_STATUS_OK;
}

static MemorySwitchAnchor **anchor_slot(MemorySwitchSection *section, uint64_t offset)
{
    MemorySwitchAnchor **slot = &section->anchors;
    while (*slot && (*slot)->offset + (*slot)->size <= offset)
        slot = &(*slot)->next;
    return slot;
}

size_t memory_switch_section_slice(const MemorySwitchSection *section, uint64_t offset, size_t size)
{
    for (const MemorySwitchAnchor *anchor = section->anchors; anchor; anchor = anchor->next) {
        if (offset >= anchor->offset + anchor->size)
            continue;
        uint64_t boundary = offset < anchor->offset ? anchor->offset : anchor->offset + anchor->size;
        if (size > boundary - offset)
            size = (size_t)(boundary - offset);
        break;
    }
    return size;
}

static RuntimeStatus read_shared_file(const MemorySwitchSection *section, uint64_t position,
                                     char *data, size_t size)
{
    if (size > section->size - position)
        size = (size_t)(section->size - position);
    while (size) {
        ssize_t transferred = pread(section->descriptor, data, size, (off_t)position);
        if (transferred < 0 && errno == EINTR)
            continue;
        if (transferred <= 0)
            return transferred ? RUNTIME_STATUS_IO_ERROR : RUNTIME_STATUS_OK;
        data += transferred;
        position += (uint64_t)transferred;
        size -= (size_t)transferred;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus allocate_anchor_source(RuntimeMemoryState *state, MemorySwitchAnchor *anchor)
{
    if (anchor->section->anonymous) {
        if (!memory_heap_can_charge(state, anchor->size))
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        anchor->backing.source = memory_switch_anonymous_lock_source(anchor->section->descriptor);
        if (!anchor->backing.source) {
            memory_switch_anonymous_unlock_source(anchor->section->descriptor, 0);
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        }
        memory_heap_charge(state, anchor->size);
        return RUNTIME_STATUS_OK;
    }
    anchor->backing.source = allocate_source(state, anchor->size, anchor->backing.anchor);
    if (!anchor->backing.source)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    RuntimeStatus status = read_shared_file(anchor->section, anchor->offset, anchor->backing.source, anchor->size);
    if (status != RUNTIME_STATUS_OK) {
        release_source(state, anchor->backing.source, anchor->size);
        anchor->backing.source = NULL;
    }
    return status;
}

static RuntimeStatus activate_anchor(RuntimeMemoryState *state, MemorySwitchAnchor *anchor)
{
    MemoryPlatformBacking *backing = &anchor->backing;
    if (backing->anchor)
        return RUNTIME_STATUS_OK;
    backing->anchor = (uintptr_t)reserve_anchor(anchor->size, &backing->reservation);
    if (!backing->anchor)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    MemorySwitchSection *section = anchor->section;
    RuntimeStatus status = allocate_anchor_source(state, anchor);
    bool mapped = false;
    if (status == RUNTIME_STATUS_OK) {
        status = map_code(backing->anchor, backing->source, anchor->size,
                          MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE, &mapped);
        if (section->anonymous)
            memory_switch_anonymous_unlock_source(section->descriptor, mapped ? backing->anchor : 0);
    }
    if (status != RUNTIME_STATUS_OK) {
        if (mapped)
            abort();
        if (backing->source) {
            if (!section->anonymous)
                free(backing->source);
            memory_heap_uncharge(state, anchor->size);
        }
        release_reservation(backing->reservation);
        *backing = (MemoryPlatformBacking){0};
    }
    return status;
}

static RuntimeStatus create_anchor(RuntimeMemoryState *state, MemorySwitchSection *section,
                                   MemorySwitchAnchor **slot, uint64_t offset, size_t size)
{
    MemorySwitchAnchor *anchor = calloc(1, sizeof(*anchor));
    if (!anchor)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    anchor->section = section;
    anchor->offset = section->anonymous ? 0 : offset;
    anchor->size = section->anonymous ? (size_t)section->size : size;
    RuntimeStatus status = section->anonymous ? activate_anchor(state, anchor) : RUNTIME_STATUS_OK;
    if (status != RUNTIME_STATUS_OK) {
        free(anchor);
        return status;
    }
    anchor->next = *slot;
    *slot = anchor;
    return status;
}

RuntimeStatus memory_switch_section_server_view(RuntimeMemoryState *state, MemorySwitchSection *section,
                                                 void **out_data)
{
    if (!section->anonymous || section->size > SIZE_MAX)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (!section->anchors)
        status = create_anchor(state, section, &section->anchors, 0, (size_t)section->size);
    if (status == RUNTIME_STATUS_OK)
        *out_data = (void *)(uintptr_t)section->anchors->backing.anchor;
    return status;
}

static RuntimeStatus deactivate_anchor(RuntimeMemoryState *state, MemorySwitchAnchor *anchor)
{
    if (!anchor->backing.anchor)
        return RUNTIME_STATUS_OK;
    MemorySwitchSection *section = anchor->section;
    if (section->anonymous)
        (void)memory_switch_anonymous_lock_source(section->descriptor);
    RuntimeStatus status = unmap_code(anchor->backing.anchor, anchor->backing.source, anchor->size);
    if (section->anonymous)
        memory_switch_anonymous_unlock_source(section->descriptor, status == RUNTIME_STATUS_OK ? 0 :
                                               anchor->backing.anchor);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (!section->anonymous)
        free(anchor->backing.source);
    memory_heap_uncharge(state, anchor->size);
    release_reservation(anchor->backing.reservation);
    anchor->backing = (MemoryPlatformBacking){0};
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus destroy_anchor(RuntimeMemoryState *state, MemorySwitchAnchor **slot)
{
    MemorySwitchAnchor *anchor = *slot;
    RuntimeStatus status = deactivate_anchor(state, anchor);
    if (status != RUNTIME_STATUS_OK)
        return status;
    *slot = anchor->next;
    free(anchor);
    return RUNTIME_STATUS_OK;
}

void memory_switch_section_destroy(RuntimeMemoryState *state, MemorySwitchSection *section)
{
    if (!section)
        return;
    while (section->anchors) {
        RuntimeStatus status = destroy_anchor(state, &section->anchors);
        if (status != RUNTIME_STATUS_OK) {
            memory_report_cleanup(status);
            abort();
        }
    }
    free(section);
}

static uint64_t shared_source(const MemoryAllocationRegion *region)
{
    const MemorySwitchAnchor *anchor = region->shared_anchor;
    return anchor->backing.anchor + (region->shared_offset - anchor->offset);
}

static RuntimeStatus set_shared_alias(MemoryAllocationRegion *region, bool map)
{
    if (map == region->shared_aliased)
        return RUNTIME_STATUS_OK;
    if (map) {
        RuntimeStatus status = activate_anchor(region->owner->state, region->shared_anchor);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    void *address = (void *)(uintptr_t)region->view.address;
    Handle process = envGetOwnProcessHandle();
    uint64_t source = shared_source(region);
    RuntimeStatus status = kernel_status(map ? map_process_memory(address, process, source, region->view.size) :
        svcUnmapProcessMemory(address, process, source, region->view.size));
    if (status == RUNTIME_STATUS_OK)
        region->shared_aliased = map;
    return status;
}

static RuntimeStatus map_shared_copy(MemoryAllocationRegion *region, MemoryCodeBacking *backing,
                                     MemoryProtection protection)
{
    bool mapped = false;
    RuntimeStatus status = map_code(region->view.address, backing_source(region, backing), region->view.size,
                                    protection, &mapped);
    if (status != RUNTIME_STATUS_OK && mapped)
        abort();
    return status;
}

static RuntimeStatus create_shared_copy(MemoryAllocationRegion *region, MemoryProtection protection)
{
    MemoryCodeBacking *backing;
    RuntimeStatus status = create_code_backing(region, region->view.size, &backing);
    if (status != RUNTIME_STATUS_OK)
        return status;
    MemorySwitchAnchor *anchor = region->shared_anchor;
    if (anchor->backing.anchor)
        memcpy(backing->source, (const void *)(uintptr_t)shared_source(region), region->view.size);
    else
        status = read_shared_file(anchor->section, region->shared_offset, backing->source, region->view.size);
    bool had_alias = region->shared_aliased;
    if (status == RUNTIME_STATUS_OK)
        status = set_shared_alias(region, false);
    if (status == RUNTIME_STATUS_OK)
        status = map_shared_copy(region, backing, protection);
    if (status == RUNTIME_STATUS_OK) {
        region->shared_copy = backing;
    } else {
        release_backing(region->owner->state, backing);
        RuntimeStatus restored = set_shared_alias(region, had_alias);
        if (restored != RUNTIME_STATUS_OK)
            region->protection = MEMORY_PROTECTION_NONE;
        memory_report_cleanup(restored);
    }
    return status;
}

static RuntimeStatus remove_shared_copy(MemoryAllocationRegion *region, bool map_alias)
{
    MemoryCodeBacking *backing = region->shared_copy;
    RuntimeStatus status = unmap_code(region->view.address, backing_source(region, backing), region->view.size);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = set_shared_alias(region, map_alias);
    if (status == RUNTIME_STATUS_OK) {
        release_backing(region->owner->state, backing);
        region->shared_copy = NULL;
    } else {
        RuntimeStatus restored = map_shared_copy(region, backing, region->protection);
        if (restored != RUNTIME_STATUS_OK) {
            release_backing(region->owner->state, backing);
            region->shared_copy = NULL;
            region->protection = MEMORY_PROTECTION_NONE;
        }
        memory_report_cleanup(restored);
    }
    return status;
}

static RuntimeStatus protect_shared_region(MemoryAllocationRegion *region, MemoryProtection protection)
{
    bool anonymous = region->shared_anchor->section->anonymous;
    bool writable = (protection & MEMORY_PROTECTION_WRITE) != 0;
    if ((anonymous || writable) && (protection & MEMORY_PROTECTION_EXECUTE))
        return RUNTIME_STATUS_NOT_SUPPORTED;
    RuntimeStatus status;
    if (region->shared_copy)
        status = writable ? remove_shared_copy(region, true) :
            set_code_protection(region->view.address, region->view.size, protection);
    else if (!anonymous && !writable && protection != MEMORY_PROTECTION_NONE)
        status = create_shared_copy(region, protection);
    else
        status = set_shared_alias(region, protection != MEMORY_PROTECTION_NONE);
    if (status == RUNTIME_STATUS_OK) {
        region->shared_writable |= (protection & MEMORY_PROTECTION_WRITE) != 0;
        region->protection = protection;
    }
    return status;
}

RuntimeStatus memory_switch_shared_attach(MemoryAllocationRegion *region, MemorySwitchSection *section,
                                          uint64_t offset, MemoryProtection protection)
{
    MemorySwitchAnchor **slot = anchor_slot(section, offset);
    if (!*slot || offset < (*slot)->offset) {
        RuntimeStatus status = create_anchor(region->owner->state, section, slot, offset, region->view.size);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    region->shared_anchor = *slot;
    region->shared_offset = offset;
    RuntimeStatus status = protect_shared_region(region, protection);
    if (status == RUNTIME_STATUS_OK) {
        region->shared_next = (*slot)->views;
        (*slot)->views = region;
    } else {
        region->shared_anchor = NULL;
        if (!(*slot)->views && !section->anonymous)
            memory_report_cleanup(destroy_anchor(region->owner->state, slot));
    }
    return status;
}

static RuntimeStatus write_shared_file(const MemorySwitchSection *section, uint64_t position,
                                      const char *data, size_t size)
{
    uint64_t available = section->size - position;
    if (size > available)
        size = (size_t)available;
    while (size) {
        ssize_t transferred = pwrite(section->descriptor, data, size, (off_t)position);
        if (transferred < 0 && errno == EINTR)
            continue;
        if (transferred <= 0)
            return RUNTIME_STATUS_IO_ERROR;
        data += transferred;
        position += (uint64_t)transferred;
        size -= (size_t)transferred;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus refresh_shared_copy(MemoryAllocationRegion *region, uint64_t start, uint64_t end)
{
    const uint64_t view_end = region->shared_offset + region->view.size;
    if (start < region->shared_offset)
        start = region->shared_offset;
    if (end > view_end)
        end = view_end;
    if (start >= end)
        return RUNTIME_STATUS_OK;
    const uint64_t offset = start - region->shared_offset;
    const uint64_t guest_address = region->view.address + offset;
    const size_t size = (size_t)(end - start);
    void *reservation;
    void *alias = reserve_anchor(size, &reservation);
    if (!alias)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    Handle process = envGetOwnProcessHandle();
    RuntimeStatus status = kernel_status(svcMapProcessMemory(alias, process, guest_address, size));
    if (status == RUNTIME_STATUS_OK) {
        memcpy(alias, (const void *)(uintptr_t)(shared_source(region) + offset), size);
        if (region->protection & MEMORY_PROTECTION_EXECUTE) {
            armDCacheFlush(alias, size);
            armICacheInvalidate((void *)(uintptr_t)guest_address, size);
        }
        RuntimeStatus cleanup = kernel_status(svcUnmapProcessMemory(alias, process, guest_address, size));
        if (cleanup != RUNTIME_STATUS_OK) {
            memory_report_cleanup(cleanup);
            abort();
        }
    }
    release_reservation(reservation);
    return status;
}

RuntimeStatus memory_platform_flush(MemoryAllocationRegion *region, MemoryView range)
{
    MemorySwitchAnchor *anchor = region->shared_anchor;
    if (!anchor || anchor->section->anonymous || !region->shared_writable)
        return RUNTIME_STATUS_OK;
    const uint64_t offset = range.address - region->view.address;
    const uint64_t start = region->shared_offset + offset;
    if (start >= anchor->section->size)
        return RUNTIME_STATUS_OK;
    const char *data = (const char *)(uintptr_t)(shared_source(region) + offset);
    RuntimeStatus status = write_shared_file(anchor->section, start, data, range.size);
    if (status != RUNTIME_STATUS_OK)
        return status;
    const uint64_t end = start + range.size;
    for (MemoryAllocationRegion *view = anchor->views; view; view = view->shared_next) {
        if (!view->shared_copy)
            continue;
        status = refresh_shared_copy(view, start, end);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    return RUNTIME_STATUS_OK;
}

static void release_unused_file_backing(RuntimeMemoryState *state, MemorySwitchAnchor *anchor)
{
    if (anchor->section->anonymous)
        return;
    if (!anchor->views) {
        MemorySwitchAnchor **slot = anchor_slot(anchor->section, anchor->offset);
        memory_report_cleanup(destroy_anchor(state, slot));
        return;
    }
    for (MemoryAllocationRegion *view = anchor->views; view; view = view->shared_next)
        if (view->shared_writable)
            return;
    memory_report_cleanup(deactivate_anchor(state, anchor));
}

RuntimeStatus memory_switch_shared_detach(MemoryAllocationRegion *region, bool flush)
{
    RuntimeStatus status = flush ? memory_platform_flush(region, region->view) : RUNTIME_STATUS_OK;
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = region->shared_copy ? remove_shared_copy(region, false) : set_shared_alias(region, false);
    if (status != RUNTIME_STATUS_OK)
        return status;
    MemorySwitchAnchor *anchor = region->shared_anchor;
    MemoryAllocationRegion **view = &anchor->views;
    while (*view != region)
        view = &(*view)->shared_next;
    *view = region->shared_next;
    if (!anchor->views || region->shared_writable)
        release_unused_file_backing(region->owner->state, anchor);
    region->shared_anchor = NULL;
    region->shared_next = NULL;
    region->shared_offset = 0;
    region->shared_writable = false;
    region->protection = MEMORY_PROTECTION_NONE;
    return RUNTIME_STATUS_OK;
}
