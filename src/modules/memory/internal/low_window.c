#include "memory_internal.h"

#define MEMORY_RUNTIME_VIRTUAL_LIMIT UINT64_C(0x8000000000)

#ifdef __SWITCH__
#include <switch.h>

static bool memory_platform_active;

static RuntimeStatus query_range(InfoType address_type, InfoType size_type, MemoryAddressRange *range)
{
    uint64_t size;
    if (R_FAILED(svcGetInfo(&range->start, address_type, CUR_PROCESS_HANDLE, 0)) ||
        R_FAILED(svcGetInfo(&size, size_type, CUR_PROCESS_HANDLE, 0)) ||
        size > UINT64_MAX - range->start)
        return RUNTIME_STATUS_IO_ERROR;
    range->end = range->start + size;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus memory_low_window_open(RuntimeMemoryState *state)
{
    static const struct {
        InfoType address;
        InfoType size;
    } exclusions[MEMORY_KERNEL_RANGE_COUNT] = {
        {InfoType_HeapRegionAddress, InfoType_HeapRegionSize},
        {InfoType_AliasRegionAddress, InfoType_AliasRegionSize},
        {InfoType_StackRegionAddress, InfoType_StackRegionSize}
    };
    if (memory_platform_active)
        return RUNTIME_STATUS_BUSY;
    RuntimeStatus status = query_range(InfoType_AslrRegionAddress, InfoType_AslrRegionSize, &state->address_range);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (state->address_range.start >= state->address_range.end)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    for (size_t index = 0; index < MEMORY_KERNEL_RANGE_COUNT; ++index) {
        status = query_range(exclusions[index].address, exclusions[index].size, &state->excluded_ranges[index]);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }

    if (state->address_range.start == MEMORY_LARGE_ALIGNMENT &&
        state->address_range.end == MEMORY_RUNTIME_VIRTUAL_LIMIT) {
        virtmemLock();
        state->low_window_reservation = virtmemAddReservation(
            (void *)(uintptr_t)state->address_range.start, MEMORY_WIDE_BASE - state->address_range.start);
        virtmemUnlock();
        if (!state->low_window_reservation)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        state->native_minimum_address = MEMORY_WIDE_BASE;
    }
    memory_platform_active = true;
    return RUNTIME_STATUS_OK;
}

void memory_low_window_close(RuntimeMemoryState *state)
{
    if (state->low_window_reservation) {
        virtmemLock();
        virtmemRemoveReservation(state->low_window_reservation);
        virtmemUnlock();
    }
    memory_platform_active = false;
}
#else
RuntimeStatus memory_low_window_open(RuntimeMemoryState *state)
{
    state->address_range = (MemoryAddressRange){MEMORY_LARGE_ALIGNMENT, MEMORY_RUNTIME_VIRTUAL_LIMIT};
    state->native_minimum_address = MEMORY_WIDE_BASE;
    return RUNTIME_STATUS_OK;
}

void memory_low_window_close(RuntimeMemoryState *state)
{
    (void)state;
}
#endif
