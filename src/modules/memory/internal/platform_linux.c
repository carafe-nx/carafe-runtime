#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#include "memory_internal.h"

static void *view_address(const MemoryAllocationRegion *region)
{
    return (void *)(uintptr_t)region->view.address;
}

static RuntimeStatus system_status(int error)
{
    switch (error) {
    case EEXIST:
        return RUNTIME_STATUS_ALREADY_EXISTS;
    case ENOMEM:
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    case EMFILE:
    case ENFILE:
        return RUNTIME_STATUS_LIMIT_REACHED;
    case EACCES:
    case EPERM:
        return RUNTIME_STATUS_PERMISSION_DENIED;
    default:
        return RUNTIME_STATUS_IO_ERROR;
    }
}

static int native_protection(MemoryProtection protection)
{
    int native = PROT_NONE;
    if (protection & MEMORY_PROTECTION_READ)
        native |= PROT_READ;
    if (protection & MEMORY_PROTECTION_WRITE)
        native |= PROT_WRITE;
    if (protection & MEMORY_PROTECTION_EXECUTE)
        native |= PROT_EXEC;
    return native;
}

RuntimeStatus memory_low_window_open(RuntimeMemoryState *state)
{
    void *probe = mmap(NULL, MEMORY_PAGE_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (probe == MAP_FAILED)
        return system_status(errno);
    uint64_t limit = (uintptr_t)probe + MEMORY_PAGE_SIZE;
    if (munmap(probe, MEMORY_PAGE_SIZE))
        return system_status(errno);
    if (limit <= MEMORY_WIDE_BASE)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    state->address_range = (MemoryAddressRange){MEMORY_LARGE_ALIGNMENT, limit};
    state->native_minimum_address = MEMORY_WIDE_BASE;
    return RUNTIME_STATUS_OK;
}

void memory_low_window_close(RuntimeMemoryState *state)
{
    (void)state;
}

static RuntimeStatus find_conflicting_mapping(FILE *maps, MemoryAddressRange requested, bool top_down,
                                              uint64_t *out_resume)
{
    RuntimeStatus status = RUNTIME_STATUS_BUSY;
    char *line = NULL;
    size_t capacity = 0;
    for (;;) {
        if (getline(&line, &capacity, maps) < 0) {
            if (!feof(maps))
                status = system_status(errno);
            break;
        }
        MemoryAddressRange mapped;
        if (sscanf(line, "%" SCNx64 "-%" SCNx64, &mapped.start, &mapped.end) != 2) {
            status = RUNTIME_STATUS_IO_ERROR;
            break;
        }
        if (mapped.start >= requested.end)
            break;
        if (mapped.end <= requested.start)
            continue;
        *out_resume = top_down ? mapped.start : mapped.end;
        status = RUNTIME_STATUS_ALREADY_EXISTS;
        if (!top_down)
            break;
    }
    free(line);
    return status;
}

static RuntimeStatus reservation_conflict(MemoryAddressRange requested, bool top_down, uint64_t *out_resume)
{
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps)
        return system_status(errno);
    RuntimeStatus status = find_conflicting_mapping(maps, requested, top_down, out_resume);
    if (fclose(maps))
        return system_status(errno);
    return status;
}

RuntimeStatus memory_platform_reserve(MemoryAllocationRegion *region, bool top_down, uint64_t *out_resume)
{
    void *address = view_address(region);
    void *reservation = mmap(address, region->view.size, PROT_NONE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (reservation == address)
        return RUNTIME_STATUS_OK;
    if (reservation != MAP_FAILED) {
        if (munmap(reservation, region->view.size))
            return system_status(errno);
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
    if (errno == EEXIST && out_resume) {
        MemoryAddressRange requested = {region->view.address, region->view.address + region->view.size};
        return reservation_conflict(requested, top_down, out_resume);
    }
    return system_status(errno);
}

RuntimeStatus memory_platform_release(MemoryAllocationRegion *region)
{
    if (munmap(view_address(region), region->view.size))
        return system_status(errno);
    if (region->backing_charged)
        memory_heap_uncharge(region->owner->state, region->view.size);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus memory_platform_map_shared(MemoryAllocationRegion *region, int descriptor, uint64_t offset,
                                        size_t size, MemoryProtection protection)
{
    if (mmap(view_address(region), size, native_protection(protection), MAP_SHARED | MAP_FIXED,
             descriptor, (off_t)offset) == MAP_FAILED)
        return system_status(errno);
    const uint64_t end = region->view.address + size;
    for (; region->owner && region->view.address < end; region = region->next) {
        if (region->backing_charged) {
            memory_heap_uncharge(region->owner->state, region->view.size);
            region->backing_charged = false;
        }
        region->protection = protection;
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus memory_platform_discard_shared(MemoryAllocationRegion *region)
{
    if (mmap(view_address(region), region->view.size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
             -1, 0) == MAP_FAILED)
        return system_status(errno);
    region->protection = MEMORY_PROTECTION_NONE;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus memory_platform_flush(MemoryAllocationRegion *region, MemoryView range)
{
    if (region->shared_mapping && msync((void *)(uintptr_t)range.address, range.size, MS_SYNC))
        return system_status(errno);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus memory_platform_protect(MemoryAllocationRegion *region, MemoryProtection protection)
{
    if (region->protection == protection)
        return RUNTIME_STATUS_OK;
    RuntimeMemoryState *state = region->owner->state;
    bool charge = !region->shared_mapping && !region->backing_charged && protection != MEMORY_PROTECTION_NONE;
    if (charge && !memory_heap_can_charge(state, region->view.size))
        return RUNTIME_STATUS_LIMIT_REACHED;
    void *address = view_address(region);
    if (mprotect(address, region->view.size, native_protection(protection)))
        return system_status(errno);
    if (charge) {
        memory_heap_charge(state, region->view.size);
        region->backing_charged = true;
    }
    if (protection & MEMORY_PROTECTION_EXECUTE)
        __builtin___clear_cache(address, (char *)address + region->view.size);
    region->protection = protection;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus memory_platform_prepare_protection(MemoryAllocationRegion *region, uint64_t start, uint64_t end,
                                                 MemoryProtection protection)
{
    (void)region;
    (void)start;
    (void)end;
    (void)protection;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus memory_platform_advise(MemoryAllocationRegion *region, uint32_t advice)
{
    int native_advice = MADV_DONTNEED;
    if (advice == MEMORY_ADVICE_WILLNEED)
        native_advice = MADV_WILLNEED;
    else if (advice == MEMORY_ADVICE_NOHUGEPAGE)
        native_advice = MADV_NOHUGEPAGE;
    return madvise(view_address(region), region->view.size, native_advice)
        ? system_status(errno) : RUNTIME_STATUS_OK;
}

RuntimeStatus memory_platform_split(MemoryAllocationRegion *left, MemoryAllocationRegion *right)
{
    (void)left;
    (void)right;
    return RUNTIME_STATUS_OK;
}

bool memory_platform_merge(MemoryAllocationRegion *left, MemoryAllocationRegion *right)
{
    return left->backing_charged == right->backing_charged;
}

RuntimeStatus memory_platform_backing_create(SectionObject *section)
{
    if (section->size > INT64_MAX || !memory_heap_can_charge(section->state, section->size))
        return RUNTIME_STATUS_LIMIT_REACHED;
    int descriptor = memfd_create("carafe-section", MFD_CLOEXEC);
    if (descriptor == -1)
        return system_status(errno);
    if (ftruncate(descriptor, (off_t)section->size)) {
        RuntimeStatus status = system_status(errno);
        if (close(descriptor))
            memory_report_cleanup(system_status(errno));
        return status;
    }
    section->anonymous.descriptor = descriptor;
    memory_heap_charge(section->state, section->size);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus memory_platform_backing_destroy(SectionObject *section)
{
    if (close(section->anonymous.descriptor))
        memory_report_cleanup(system_status(errno));
    memory_heap_uncharge(section->state, section->size);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus memory_platform_alias_map(MemoryAllocationRegion *region, size_t offset, MemoryProtection protection)
{
    int descriptor = region->section->anonymous.descriptor;
    void *result = mmap(view_address(region), region->view.size, native_protection(protection),
                        MAP_SHARED | MAP_FIXED, descriptor, (off_t)offset);
    return result == MAP_FAILED ? system_status(errno) : RUNTIME_STATUS_OK;
}

RuntimeStatus memory_platform_alias_unmap(MemoryAllocationRegion *region)
{
    void *result = mmap(view_address(region), region->view.size, PROT_NONE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    return result == MAP_FAILED ? system_status(errno) : RUNTIME_STATUS_OK;
}
