#include "memory_internal.h"

#ifdef __SWITCH__
#include <switch.h>
#include <stdatomic.h>

#define MEMORY_RUNTIME_VIRTUAL_LIMIT UINT64_C(0x8000000000)
#define MEMORY_COMPACT_NATIVE_WINDOW_MAX (UINT64_C(768) * 1024 * 1024)
#define MEMORY_VIRTUAL_ALLOCATION_ALIGNMENT UINT64_C(0x10000)

static bool memory_platform_active;
static bool compact_profile_checked;
static MemoryView compact_guest_window;
static uint64_t compact_stack_end;
static VirtmemReservation *compact_reservation;
static atomic_bool compact_window_active;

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

static RuntimeStatus reserve_guest_window(RuntimeMemoryState *state, MemoryAddressRange range)
{
    if (range.start >= range.end)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    virtmemLock();
    state->low_window_reservation = virtmemAddReservation(
        (void *)(uintptr_t)range.start, range.end - range.start);
    virtmemUnlock();
    return state->low_window_reservation ? RUNTIME_STATUS_OK : RUNTIME_STATUS_OUT_OF_MEMORY;
}

static RuntimeStatus read_compact_guest_window(void)
{
    MemoryAddressRange address_range;
    RuntimeStatus status = query_range(InfoType_AslrRegionAddress, InfoType_AslrRegionSize, &address_range);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (address_range.end > MEMORY_WIDE_BASE)
        return RUNTIME_STATUS_OK;

    MemoryAddressRange stack;
    status = query_range(InfoType_StackRegionAddress, InfoType_StackRegionSize, &stack);
    if (status != RUNTIME_STATUS_OK)
        return status;
    uint64_t native_size = (stack.end - stack.start) / 8 * 5;
    if (native_size > MEMORY_COMPACT_NATIVE_WINDOW_MAX)
        native_size = MEMORY_COMPACT_NATIVE_WINDOW_MAX;
    uint64_t guest_end = (stack.end - native_size) & ~(MEMORY_VIRTUAL_ALLOCATION_ALIGNMENT - 1);
    if (guest_end <= stack.start)
        return RUNTIME_STATUS_NOT_SUPPORTED;

    compact_guest_window = (MemoryView){stack.start, guest_end - stack.start};
    compact_stack_end = stack.end;
    atomic_store_explicit(&compact_window_active, true, memory_order_release);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus memory_switch_compact_guest_window(MemoryView *guest_window, uint64_t *stack_end)
{
    if (!compact_profile_checked) {
        RuntimeStatus status = read_compact_guest_window();
        if (status != RUNTIME_STATUS_OK)
            return status;
        compact_profile_checked = true;
    }
    *guest_window = compact_guest_window;
    *stack_end = compact_stack_end;
    return RUNTIME_STATUS_OK;
}

bool memory_compact_guest_overlaps(uint64_t address, size_t size)
{
    return atomic_load_explicit(&compact_window_active, memory_order_acquire) && size &&
           address < compact_guest_window.address + compact_guest_window.size &&
           (address >= compact_guest_window.address || size > compact_guest_window.address - address);
}

static RuntimeStatus reserve_compact_guest_window(void)
{
    MemoryView guest_window;
    uint64_t stack_end;
    RuntimeStatus status = memory_switch_compact_guest_window(&guest_window, &stack_end);
    if (status != RUNTIME_STATUS_OK || !guest_window.size || compact_reservation)
        return status;
    compact_reservation = virtmemAddReservation((void *)(uintptr_t)guest_window.address, guest_window.size);
    return compact_reservation ? RUNTIME_STATUS_OK : RUNTIME_STATUS_OUT_OF_MEMORY;
}

void *__real_virtmemFindAslr(size_t size, size_t guard);
void *__real_virtmemFindStack(size_t size, size_t guard);
void *__real_virtmemFindCodeMemory(size_t size, size_t guard);

void *__wrap_virtmemFindAslr(size_t size, size_t guard)
{
    return reserve_compact_guest_window() == RUNTIME_STATUS_OK ? __real_virtmemFindAslr(size, guard) : NULL;
}

void *__wrap_virtmemFindStack(size_t size, size_t guard)
{
    return reserve_compact_guest_window() == RUNTIME_STATUS_OK ? __real_virtmemFindStack(size, guard) : NULL;
}

void *__wrap_virtmemFindCodeMemory(size_t size, size_t guard)
{
    return reserve_compact_guest_window() == RUNTIME_STATUS_OK ? __real_virtmemFindCodeMemory(size, guard) : NULL;
}

RuntimeStatus memory_low_window_open(RuntimeMemoryState *state)
{
    static const struct {
        InfoType address;
        InfoType size;
    } exclusions[MEMORY_KERNEL_RANGE_COUNT] = {
        {InfoType_HeapRegionAddress, InfoType_HeapRegionSize},
        {InfoType_AliasRegionAddress, InfoType_AliasRegionSize}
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

    if (state->address_range.end <= MEMORY_WIDE_BASE) {
        virtmemLock();
        status = reserve_compact_guest_window();
        virtmemUnlock();
        if (status != RUNTIME_STATUS_OK)
            return status;
    } else if (state->address_range.start == MEMORY_LARGE_ALIGNMENT &&
        state->address_range.end == MEMORY_RUNTIME_VIRTUAL_LIMIT) {
        status = reserve_guest_window(state, (MemoryAddressRange){state->address_range.start, MEMORY_WIDE_BASE});
        if (status != RUNTIME_STATUS_OK)
            return status;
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
#endif
