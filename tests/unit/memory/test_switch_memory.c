#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include <sys/wait.h>
#include <unistd.h>

#include "memory_internal.h"

struct VirtmemReservation {
    VirtmemReservation *next;
    uint64_t address;
    size_t size;
};

static VirtmemReservation *reservations;
static MemoryView native_mapping;
static size_t backing_ceiling;
static size_t mapped_bytes;
static size_t largest_piece;
static size_t smallest_piece;
static size_t map_count;
static size_t alias_map_count;
static size_t refuse_after;
static size_t cleanup_errors;
static bool virtmem_locked;
static bool refuse_reservation;
static bool verify_zero_code_pages = true;
static int anonymous_descriptor = -1;
static void *anonymous_source;
static unsigned int native_find_count;
static const uint64_t wide_profile_end = UINT64_C(0x8000000000);
static uint64_t aslr_start = MEMORY_LOW_BASE;
static uint64_t aslr_end = MEMORY_WIDE_BASE;

enum {
    COMPACT_GUEST_START = 0x200000,
    COMPACT_NATIVE_START = 0x18140000,
    COMPACT_STACK_END = 0x40000000,
    NATIVE_MAPPING_SIZE = 0x400000,
    LARGE_VIEW_SIZE = 0x84a0000,
    LARGE_COMMIT_SIZE = 0x900000,
    BACKING_UNIT = 0x10000,
    COMPACT_VIEW_FLOOR = 0x7b60000,
    COMPACT_VIEW_LIMIT = 0x14000000,
    NATIVE_PREFERRED_ADDRESS = 0xc000000
};

void *__real_memalign(size_t alignment, size_t size);
void *__wrap_virtmemFindAslr(size_t size, size_t guard);
void *__wrap_virtmemFindStack(size_t size, size_t guard);
void *__wrap_virtmemFindCodeMemory(size_t size, size_t guard);

void *__wrap_memalign(size_t alignment, size_t size)
{
    if (size > backing_ceiling) {
        errno = ENOMEM;
        return NULL;
    }
    return __real_memalign(alignment, size);
}

void virtmemLock(void)
{
    assert(!virtmem_locked);
    virtmem_locked = true;
}

void virtmemUnlock(void)
{
    assert(virtmem_locked);
    virtmem_locked = false;
}

VirtmemReservation *virtmemAddReservation(void *address, size_t size)
{
    assert(virtmem_locked);
    if (refuse_reservation)
        return NULL;
    VirtmemReservation *reservation = malloc(sizeof(*reservation));
    assert(reservation);
    *reservation = (VirtmemReservation){reservations, (uintptr_t)address, size};
    reservations = reservation;
    return reservation;
}

void virtmemRemoveReservation(VirtmemReservation *reservation)
{
    assert(virtmem_locked);
    VirtmemReservation **found = &reservations;
    while (*found != reservation) {
        assert(*found);
        found = &(*found)->next;
    }
    *found = reservation->next;
    free(reservation);
}

static void *find_native_space(size_t size, size_t guard)
{
    assert(virtmem_locked);
    ++native_find_count;
    uint64_t address = NATIVE_PREFERRED_ADDRESS;
    for (VirtmemReservation *reservation = reservations; reservation;) {
        uint64_t end = reservation->address + reservation->size + guard;
        if (address < end && reservation->address < address + size + guard) {
            address = end;
            reservation = reservations;
        } else {
            reservation = reservation->next;
        }
    }
    return (void *)(uintptr_t)address;
}

void *virtmemFindAslr(size_t size, size_t guard)
{
    return find_native_space(size, guard);
}

void *virtmemFindStack(size_t size, size_t guard)
{
    return find_native_space(size, guard);
}

void *virtmemFindCodeMemory(size_t size, size_t guard)
{
    return find_native_space(size, guard);
}

Result svcQueryMemory(MemoryInfo *memory, uint32_t *page, uint64_t address)
{
    *page = 0;
    if (!native_mapping.size)
        *memory = (MemoryInfo){0, MEMORY_WIDE_BASE, MemType_Unmapped};
    else if (address < native_mapping.address)
        *memory = (MemoryInfo){0, native_mapping.address, MemType_Unmapped};
    else if (address < native_mapping.address + native_mapping.size)
        *memory = (MemoryInfo){native_mapping.address, native_mapping.size, 1};
    else {
        uint64_t start = native_mapping.address + native_mapping.size;
        *memory = (MemoryInfo){start, MEMORY_WIDE_BASE - start, MemType_Unmapped};
    }
    return 0;
}

Result svcGetInfo(uint64_t *value, InfoType type, Handle handle, uint64_t id)
{
    const uint64_t values[] = {
        [InfoType_AslrRegionAddress] = aslr_start,
        [InfoType_AslrRegionSize] = aslr_end - aslr_start,
        [InfoType_HeapRegionAddress] = COMPACT_STACK_END,
        [InfoType_HeapRegionSize] = 0x80000000,
        [InfoType_AliasRegionAddress] = 0x5fc00000,
        [InfoType_AliasRegionSize] = 0,
        [InfoType_StackRegionAddress] = COMPACT_GUEST_START,
        [InfoType_StackRegionSize] = COMPACT_STACK_END - COMPACT_GUEST_START
    };
    assert(handle == CUR_PROCESS_HANDLE && id == 0 && (size_t)type < sizeof(values) / sizeof(values[0]));
    *value = values[type];
    return 0;
}

Handle envGetOwnProcessHandle(void)
{
    return CUR_PROCESS_HANDLE;
}

bool envIsSyscallHinted(unsigned int number)
{
    return number != 0;
}

Result svcMapProcessCodeMemory(Handle handle, uint64_t address, uint64_t source, size_t size)
{
    assert(handle == CUR_PROCESS_HANDLE && !(address % MEMORY_PAGE_SIZE) && !(source % MEMORY_PAGE_SIZE));
    assert(virtmem_locked == (address < COMPACT_NATIVE_START && address + size > COMPACT_GUEST_START));
    if (map_count == refuse_after)
        return (KernelError_InvalidMemoryState << 9) | Module_Kernel;
    const unsigned char *data = (const unsigned char *)(uintptr_t)source;
    if (verify_zero_code_pages) {
        for (size_t page = 0; page < size; page += MEMORY_PAGE_SIZE)
            assert(data[page] == 0);
    }
    mapped_bytes += size;
    map_count++;
    if (size > largest_piece)
        largest_piece = size;
    if (size < smallest_piece)
        smallest_piece = size;
    return 0;
}

Result svcUnmapProcessCodeMemory(Handle handle, uint64_t address, uint64_t source, size_t size)
{
    assert(handle == CUR_PROCESS_HANDLE && address && source && size <= mapped_bytes);
    mapped_bytes -= size;
    return 0;
}

Result svcSetProcessMemoryPermission(Handle handle, uint64_t address, size_t size, uint32_t protection)
{
    assert(handle == CUR_PROCESS_HANDLE && address && size && protection <= (Perm_R | Perm_W | Perm_X));
    return 0;
}

Result svcMapProcessMemory(void *address, Handle handle, uint64_t source, size_t size)
{
    assert(handle == CUR_PROCESS_HANDLE && address && source && size);
    alias_map_count++;
    return 0;
}

Result svcUnmapProcessMemory(void *address, Handle handle, uint64_t source, size_t size)
{
    assert(handle == CUR_PROCESS_HANDLE && address && source && size && alias_map_count > 0);
    alias_map_count--;
    return 0;
}

bool memory_switch_is_anonymous(int descriptor)
{
    return descriptor == anonymous_descriptor;
}

void *memory_switch_anonymous_lock_source(int descriptor)
{
    assert(descriptor == anonymous_descriptor && anonymous_source);
    return anonymous_source;
}

void memory_switch_anonymous_unlock_source(int descriptor, uint64_t anchor)
{
    assert(descriptor == anonymous_descriptor);
    (void)anchor;
}

void armDCacheFlush(void *address, size_t size)
{
    assert(address && size);
}

void armICacheInvalidate(void *address, size_t size)
{
    assert(address && size);
}

void memory_report_cleanup(RuntimeStatus status)
{
    cleanup_errors += status != RUNTIME_STATUS_OK;
}

RuntimeStatus memory_mapping_retain_locked(MemoryMappedSection *mapping)
{
    (void)mapping;
    abort();
}

void memory_mapping_release_locked(MemoryMappedSection *mapping)
{
    (void)mapping;
    abort();
}

RuntimeStatus memory_section_detach(MemoryAllocationRegion *region)
{
    (void)region;
    abort();
}

static void init_state(RuntimeMemoryState *state)
{
    state->root.state = state;
    state->regions.next = &state->regions;
    state->regions.previous = &state->regions;
    assert(memory_low_window_open(state) == RUNTIME_STATUS_OK);
}

static void test_early_virtmem_finders(void)
{
    virtmemLock();
    refuse_reservation = true;
    assert(!__wrap_virtmemFindAslr(NATIVE_MAPPING_SIZE, MEMORY_PAGE_SIZE));
    assert(!__wrap_virtmemFindStack(NATIVE_MAPPING_SIZE, MEMORY_PAGE_SIZE));
    assert(!__wrap_virtmemFindCodeMemory(NATIVE_MAPPING_SIZE, MEMORY_PAGE_SIZE));
    assert(native_find_count == 0 && !reservations);
    refuse_reservation = false;
    uintptr_t native = COMPACT_NATIVE_START + MEMORY_PAGE_SIZE;
    assert((uintptr_t)__wrap_virtmemFindAslr(NATIVE_MAPPING_SIZE, MEMORY_PAGE_SIZE) == native);
    assert((uintptr_t)__wrap_virtmemFindStack(NATIVE_MAPPING_SIZE, MEMORY_PAGE_SIZE) == native);
    assert((uintptr_t)__wrap_virtmemFindCodeMemory(NATIVE_MAPPING_SIZE, MEMORY_PAGE_SIZE) == native);
    assert(native_find_count == 3);
    assert(reservations && !reservations->next);
    assert(reservations->address == COMPACT_GUEST_START &&
           reservations->size == COMPACT_NATIVE_START - COMPACT_GUEST_START);
    virtmemUnlock();
}

static void test_wide_profile(uint64_t start)
{
    pid_t child = fork();
    assert(child >= 0);
    if (child) {
        int status;
        assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        return;
    }
    aslr_start = start;
    aslr_end = wide_profile_end;
    MemoryView guest;
    uint64_t native_end;
    bool low_layout = start == MEMORY_LOW_BASE;
    uintptr_t expected = low_layout ? MEMORY_WIDE_BASE + MEMORY_PAGE_SIZE : NATIVE_PREFERRED_ADDRESS;
    virtmemLock();
    assert(memory_switch_compact_guest_window(&guest, &native_end) == RUNTIME_STATUS_OK);
    assert(guest.address == MEMORY_LOW_BASE && guest.address + guest.size == MEMORY_WIDE_BASE);
    assert(native_end == wide_profile_end);
    assert(memory_compact_guest_overlaps(MEMORY_WIDE_BASE - MEMORY_PAGE_SIZE, MEMORY_PAGE_SIZE));
    assert(!memory_compact_guest_overlaps(MEMORY_WIDE_BASE, MEMORY_PAGE_SIZE));
    if (low_layout) {
        refuse_reservation = true;
        assert(!__wrap_virtmemFindStack(NATIVE_MAPPING_SIZE, MEMORY_PAGE_SIZE) && !native_find_count);
        refuse_reservation = false;
    }
    assert((uintptr_t)__wrap_virtmemFindAslr(NATIVE_MAPPING_SIZE, MEMORY_PAGE_SIZE) == expected);
    assert((uintptr_t)__wrap_virtmemFindStack(NATIVE_MAPPING_SIZE, MEMORY_PAGE_SIZE) == expected);
    assert((uintptr_t)__wrap_virtmemFindCodeMemory(NATIVE_MAPPING_SIZE, MEMORY_PAGE_SIZE) == expected);
    virtmemUnlock();
    RuntimeMemoryState state = {0};
    init_state(&state);
    assert(state.native_minimum_address == (low_layout ? MEMORY_WIDE_BASE : 0));
    if (low_layout)
        assert(reservations && !reservations->next && reservations->address == guest.address &&
               reservations->size == guest.size);
    else
        assert(!reservations);
    memory_low_window_close(&state);
    assert(!reservations);
    virtmemLock();
    assert((uintptr_t)__wrap_virtmemFindAslr(NATIVE_MAPPING_SIZE, MEMORY_PAGE_SIZE) == expected);
    virtmemUnlock();
    _exit(0);
}

static void test_compact_reservation(void)
{
    RuntimeMemoryState state = {0};
    init_state(&state);
    virtmemLock();
    uint64_t native_address = (uintptr_t)virtmemFindCodeMemory(NATIVE_MAPPING_SIZE, 0);
    virtmemUnlock();
    native_mapping = (MemoryView){native_address, NATIVE_MAPPING_SIZE};

    const MemoryPlacement placement = {.address_limit = COMPACT_VIEW_LIMIT, .alignment = BACKING_UNIT};
    MemoryAllocationRegion *region;
    assert(memory_claim_region(&state.root, &placement, COMPACT_VIEW_FLOOR, LARGE_VIEW_SIZE, &region) ==
           RUNTIME_STATUS_OK);
    assert(region->view.address == COMPACT_VIEW_FLOOR);
    assert(native_mapping.address == COMPACT_NATIVE_START);
    assert(memory_drop_region(region) == RUNTIME_STATUS_OK);
    native_mapping = (MemoryView){0};
    memory_low_window_close(&state);
    assert(reservations && !reservations->next && reservations->address == COMPACT_GUEST_START);
}

static void test_fragmented_commit(size_t ceiling, size_t size, bool fail_partway)
{
    static const MemoryProtection protection = MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE;
    RuntimeMemoryState state = {0};
    init_state(&state);
    MemoryAllocationRegion *first;
    const MemoryPlacement placement = {.address = COMPACT_GUEST_START};
    assert(memory_claim_region(&state.root, &placement, 0, size, &first) == RUNTIME_STATUS_OK);
    first->allocation_id = 1;
    backing_ceiling = ceiling;
    largest_piece = 0;
    smallest_piece = SIZE_MAX;
    map_count = 0;
    refuse_after = fail_partway ? 2 : SIZE_MAX;
    RuntimeStatus result = memory_platform_protect(first, protection);
    if (fail_partway) {
        assert(result == RUNTIME_STATUS_BUSY && map_count == refuse_after);
        assert(state.heap.backing_bytes == 0 && mapped_bytes == 0 && cleanup_errors == 0);
        for (MemoryAllocationRegion *region = first; region->owner; region = region->next) {
            assert(region->protection == MEMORY_PROTECTION_NONE && !region->code_backing && !region->source_mapped);
        }
        memory_coalesce_regions(&state.regions, COMPACT_GUEST_START + size);
        assert(state.regions.next == first && first->view.size == size);
        refuse_after = SIZE_MAX;
        assert(memory_platform_protect(first, protection) == RUNTIME_STATUS_OK);
    } else {
        assert(result == RUNTIME_STATUS_OK && map_count > 1);
    }
    assert(largest_piece == ceiling && smallest_piece <= ceiling);
    assert(state.heap.backing_bytes == size && mapped_bytes == size);
    uint64_t end = COMPACT_GUEST_START;
    while (state.regions.next != &state.regions) {
        MemoryAllocationRegion *region = state.regions.next;
        assert(region->allocation_id == 1 && region->protection == protection && region->view.address == end);
        end = memory_region_end(region);
        assert(memory_drop_region(region) == RUNTIME_STATUS_OK);
    }
    assert(end == COMPACT_GUEST_START + size && !state.heap.backing_bytes && !mapped_bytes);
    memory_low_window_close(&state);
    assert(reservations && !reservations->next && reservations->address == COMPACT_GUEST_START);
}

static void test_readonly_file_section_without_alias_region(RuntimeMemoryState *state)
{
    FILE *backing_file = tmpfile();
    assert(backing_file);
    unsigned char file_page[MEMORY_PAGE_SIZE];
    memset(file_page, 0x5a, sizeof(file_page));
    assert(fwrite(file_page, 1, sizeof(file_page), backing_file) == sizeof(file_page));
    assert(fflush(backing_file) == 0);
    int file_descriptor = fileno(backing_file);
    assert(file_descriptor >= 0);

    MemorySwitchSection *file_section = NULL;
    assert(memory_switch_section_create(file_descriptor, MEMORY_PAGE_SIZE, &file_section) == RUNTIME_STATUS_OK);
    assert(file_section);

    MemoryAllocationRegion *file_region = NULL;
    const MemoryPlacement file_placement = {.address = COMPACT_GUEST_START};
    assert(memory_claim_region(&state->root, &file_placement, 0, MEMORY_PAGE_SIZE, &file_region) == RUNTIME_STATUS_OK);
    verify_zero_code_pages = false;
    assert(memory_switch_shared_attach(file_region, file_section, 0, MEMORY_PROTECTION_READ) == RUNTIME_STATUS_OK);
    verify_zero_code_pages = true;
    assert(file_region->shared_copy != NULL && !file_region->shared_aliased);
    assert(memory_switch_shared_detach(file_region, false) == RUNTIME_STATUS_OK);
    assert(memory_drop_region(file_region) == RUNTIME_STATUS_OK);
    memory_switch_section_destroy(state, file_section);
    fclose(backing_file);
}

static void test_rw_anonymous_section_without_alias_region(RuntimeMemoryState *state)
{
    anonymous_source = __real_memalign(MEMORY_PAGE_SIZE, MEMORY_PAGE_SIZE);
    assert(anonymous_source);
    memset(anonymous_source, 0, MEMORY_PAGE_SIZE);
    anonymous_descriptor = 1234;

    MemorySwitchSection *anon_section = NULL;
    assert(memory_switch_section_create(anonymous_descriptor, MEMORY_PAGE_SIZE, &anon_section) == RUNTIME_STATUS_OK);
    assert(anon_section);

    MemoryAllocationRegion *anon_region = NULL;
    const MemoryPlacement anon_placement = {.address = COMPACT_GUEST_START + MEMORY_PAGE_SIZE};
    assert(memory_claim_region(&state->root, &anon_placement, 0, MEMORY_PAGE_SIZE, &anon_region) == RUNTIME_STATUS_OK);
    assert(memory_switch_shared_attach(anon_region,
                                       anon_section,
                                       0,
                                       MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE) == RUNTIME_STATUS_OK);
    assert(anon_region->shared_aliased && alias_map_count == 1);
    assert(memory_switch_shared_detach(anon_region, false) == RUNTIME_STATUS_OK);
    assert(!anon_region->shared_aliased && alias_map_count == 0);
    assert(memory_drop_region(anon_region) == RUNTIME_STATUS_OK);
    memory_switch_section_destroy(state, anon_section);
    free(anonymous_source);
    anonymous_source = NULL;
    anonymous_descriptor = -1;
}

static void test_shared_sections_without_alias_region(void)
{
    uint64_t alias_size = 1;
    assert(R_SUCCEEDED(svcGetInfo(&alias_size, InfoType_AliasRegionSize, CUR_PROCESS_HANDLE, 0)));
    assert(alias_size == 0);

    RuntimeMemoryState state = {0};
    init_state(&state);
    backing_ceiling = SIZE_MAX;

    test_readonly_file_section_without_alias_region(&state);
    test_rw_anonymous_section_without_alias_region(&state);

    assert(!state.heap.backing_bytes && !mapped_bytes);
    memory_low_window_close(&state);
}

int main(void)
{
    test_wide_profile(MEMORY_LOW_BASE);
    test_wide_profile(UINT64_C(0x8000000));
    test_wide_profile(MEMORY_WIDE_BASE);
    test_early_virtmem_finders();
    test_compact_reservation();
    test_fragmented_commit(BACKING_UNIT, LARGE_COMMIT_SIZE, false);
    test_fragmented_commit(MEMORY_PAGE_SIZE, BACKING_UNIT, false);
    test_fragmented_commit(MEMORY_PAGE_SIZE, BACKING_UNIT, true);
    test_shared_sections_without_alias_region();
    return 0;
}
