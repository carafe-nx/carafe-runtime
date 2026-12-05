#include <stdlib.h>

#include "memory_internal.h"

bool memory_round_size(size_t size, size_t *rounded)
{
    const size_t page_mask = MEMORY_PAGE_SIZE - 1;
    if (!size || size > SIZE_MAX - page_mask)
        return false;
    *rounded = (size + page_mask) & ~page_mask;
    return true;
}

bool memory_valid_protection(MemoryProtection protection)
{
    return protection == MEMORY_PROTECTION_NONE || protection == MEMORY_PROTECTION_READ ||
        protection == (MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE) ||
        protection == (MEMORY_PROTECTION_READ | MEMORY_PROTECTION_EXECUTE);
}

uint64_t memory_region_end(const MemoryAllocationRegion *region)
{
    return region->view.address + region->view.size;
}

static uint64_t align_down(uint64_t address, uint64_t alignment)
{
    return address & ~(alignment - 1);
}

static RuntimeStatus reserve_in_gap(MemoryAllocationRegion *region, MemoryAddressRange gap, uint64_t alignment,
                                    uint64_t address, bool top_down)
{
    while (gap.start < gap.end && region->view.size <= gap.end - gap.start) {
        uint64_t candidate = address;
        if (!candidate && top_down)
            candidate = align_down(gap.end - region->view.size, alignment);
        if (!candidate && !top_down) {
            if (gap.start > UINT64_MAX - (alignment - 1))
                break;
            candidate = align_down(gap.start + alignment - 1, alignment);
        }
        if (candidate < gap.start || candidate > gap.end - region->view.size)
            break;
        region->view.address = candidate;
        uint64_t resume = 0;
        RuntimeStatus status = memory_platform_reserve(region, top_down, address ? NULL : &resume);
        if (status != RUNTIME_STATUS_ALREADY_EXISTS || address)
            return status;
        if (top_down)
            gap.end = resume;
        else
            gap.start = resume;
    }
    return RUNTIME_STATUS_NOT_FOUND;
}

static void insert_before(MemoryAllocationRegion *next, MemoryAllocationRegion *region)
{
    region->previous = next->previous;
    region->next = next;
    region->previous->next = region;
    next->previous = region;
}

static RuntimeStatus reserve_range(MemoryAllocationRegion *region, MemoryAddressRange bounds, uint64_t alignment,
                                   uint64_t address, bool top_down)
{
    MemoryAllocationRegion *sentinel = &region->owner->state->regions;
    MemoryAllocationRegion *next = top_down ? sentinel : sentinel->next;
    for (;;) {
        MemoryAllocationRegion *previous = next->previous;
        MemoryAddressRange gap = bounds;
        if (previous != sentinel && memory_region_end(previous) > gap.start)
            gap.start = memory_region_end(previous);
        if (next != sentinel && next->view.address < gap.end)
            gap.end = next->view.address;
        RuntimeStatus status = reserve_in_gap(region, gap, alignment, address, top_down);
        if (status == RUNTIME_STATUS_OK) {
            insert_before(next, region);
            return status;
        }
        if (status != RUNTIME_STATUS_NOT_FOUND)
            return status;
        if ((top_down && previous == sentinel) || (!top_down && next == sentinel))
            return address ? RUNTIME_STATUS_ALREADY_EXISTS : RUNTIME_STATUS_OUT_OF_MEMORY;
        next = top_down ? previous : next->next;
    }
}

static MemoryAddressRange placement_bounds(const GuestMemoryContext *context,
                                           const MemoryPlacement *placement, uint64_t minimum_address)
{
    MemoryAddressRange bounds = context->state->address_range;
    if (minimum_address > bounds.start)
        bounds.start = minimum_address;
    if (placement->address_limit && placement->address_limit < bounds.end)
        bounds.end = placement->address_limit;
    if (placement->flags & MEMORY_PLACEMENT_WOW64) {
        uint64_t wow64_limit = context->wow64_address_limit;
        if (!wow64_limit)
            wow64_limit = MEMORY_WIDE_BASE;
        if (wow64_limit < bounds.end)
            bounds.end = wow64_limit;
    }
    return bounds;
}

RuntimeStatus memory_claim_region(GuestMemoryContext *context, const MemoryPlacement *placement,
                                  uint64_t minimum_address, size_t size, MemoryAllocationRegion **out_region)
{
    const uint32_t allowed_flags = MEMORY_PLACEMENT_TOP_DOWN | MEMORY_PLACEMENT_WOW64;
    if (context->exiting || (placement->flags & ~allowed_flags))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    uint64_t alignment = placement->alignment;
    if (!alignment)
        alignment = MEMORY_PAGE_SIZE;
    if (alignment & (alignment - 1))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (alignment < MEMORY_PAGE_SIZE)
        alignment = MEMORY_PAGE_SIZE;
    uint64_t address = placement->address;
    MemoryAddressRange bounds = placement_bounds(context, placement, minimum_address);
    if (address && (address & (alignment - 1)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (address && (address < bounds.start || address >= bounds.end || size > bounds.end - address))
        return RUNTIME_STATUS_LIMIT_REACHED;
    if (bounds.start >= bounds.end || size > bounds.end - bounds.start)
        return RUNTIME_STATUS_OUT_OF_MEMORY;

    MemoryAllocationRegion *region = calloc(1, sizeof(*region));
    if (!region)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    region->owner = context;
    region->view.size = size;
    bool top_down = (placement->flags & MEMORY_PLACEMENT_TOP_DOWN) != 0;
    uint64_t preferred_alignment = !placement->alignment && !address && size >= MEMORY_LARGE_ALIGNMENT
        ? MEMORY_LARGE_ALIGNMENT : alignment;
    RuntimeStatus status = reserve_range(region, bounds, preferred_alignment, address, top_down);
    if (status == RUNTIME_STATUS_OUT_OF_MEMORY && preferred_alignment != alignment)
        status = reserve_range(region, bounds, alignment, address, top_down);
    if (status == RUNTIME_STATUS_OK)
        *out_region = region;
    else
        free(region);
    return status;
}

RuntimeStatus memory_drop_region(MemoryAllocationRegion *region)
{
    if (region->section) {
        RuntimeStatus status = memory_section_detach(region);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    RuntimeStatus status = memory_platform_release(region);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (region->shared_mapping)
        memory_mapping_release_locked(region->shared_mapping);
    region->previous->next = region->next;
    region->next->previous = region->previous;
    free(region);
    return RUNTIME_STATUS_OK;
}

MemoryAllocationRegion *memory_find_containing_region(GuestMemoryContext *context, uint64_t address)
{
    MemoryAllocationRegion *sentinel = &context->state->regions;
    for (MemoryAllocationRegion *region = sentinel->next; region != sentinel; region = region->next) {
        if (region->view.address > address)
            break;
        if (address < memory_region_end(region))
            return region->owner == context ? region : NULL;
    }
    return NULL;
}

MemoryAllocationRegion *memory_find_region(GuestMemoryContext *context, uint64_t address)
{
    MemoryAllocationRegion *region = memory_find_containing_region(context, address);
    return region && region->view.address == address ? region : NULL;
}

RuntimeStatus memory_split_region(MemoryAllocationRegion *region, uint64_t address,
                                  MemoryAllocationRegion **out_right)
{
    if (address == region->view.address) {
        *out_right = region;
        return RUNTIME_STATUS_OK;
    }

    MemoryAllocationRegion *right = malloc(sizeof(*right));
    if (!right)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    *right = *region;
    right->view = (MemoryView){address, memory_region_end(region) - address};
    if (right->shared_mapping) {
        RuntimeStatus status = memory_mapping_retain_locked(right->shared_mapping);
        if (status != RUNTIME_STATUS_OK) {
            free(right);
            return status;
        }
#ifdef __SWITCH__
        right->shared_offset += address - region->view.address;
#endif
    }
    RuntimeStatus status = memory_platform_split(region, right);
    if (status != RUNTIME_STATUS_OK) {
        if (right->shared_mapping)
            memory_mapping_release_locked(right->shared_mapping);
        free(right);
        return status;
    }

    region->view.size = address - region->view.address;
    insert_before(region->next, right);
    *out_right = right;
    return RUNTIME_STATUS_OK;
}

bool memory_same_allocation(const MemoryAllocationRegion *left, const MemoryAllocationRegion *right)
{
    return left->allocation_id && left->allocation_id == right->allocation_id &&
        memory_region_end(left) == right->view.address;
}

void memory_coalesce_regions(MemoryAllocationRegion *before, uint64_t end)
{
    MemoryAllocationRegion *region = before;
    while (region->next->owner && region->next->view.address <= end) {
        MemoryAllocationRegion *next = region->next;
        if (!memory_same_allocation(region, next) || region->protection != next->protection ||
            region->shared_mapping || next->shared_mapping ||
            !memory_platform_merge(region, next)) {
            region = next;
            continue;
        }
        region->view.size += next->view.size;
        region->next = next->next;
        next->next->previous = region;
        free(next);
    }
}
