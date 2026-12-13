#ifndef CARAFE_MEMORY_INTERNAL_H
#define CARAFE_MEMORY_INTERNAL_H

#include <stdbool.h>

#include "memory.h"
#include "runtime.h"

typedef struct RuntimeMemoryState RuntimeMemoryState;
typedef struct MemoryAllocationRegion MemoryAllocationRegion;
typedef struct MemoryCodeBacking MemoryCodeBacking;
typedef struct MemoryMappedView MemoryMappedView;
#ifdef __SWITCH__
typedef struct MemorySwitchAnchor MemorySwitchAnchor;
typedef struct MemorySwitchSection MemorySwitchSection;
#endif

enum { MEMORY_KERNEL_RANGE_COUNT = 2 };
enum { PE_MACHINE_ARM64 = 0xaa64 };

typedef struct MemoryAddressRange {
    uint64_t start;
    uint64_t end;
} MemoryAddressRange;

typedef struct MemoryPlatformBacking {
    int descriptor;
    void *source;
    uint64_t anchor;
    void *reservation;
    bool needs_cleanup;
} MemoryPlatformBacking;

struct GuestMemoryContext {
    RuntimeMemoryState *state;
    GuestMemoryContext *next;
    GuestProcess *process;
    HandleTable *handles;
    uint64_t id;
    uint64_t wow64_address_limit;
    uint32_t guest_pid;
    bool exiting;
    MemoryMappedView *mapped_views;
};

struct MemoryAllocationRegion {
    MemoryAllocationRegion *previous;
    MemoryAllocationRegion *next;
    GuestMemoryContext *owner;
    MemoryView view;
    uint64_t allocation_id;
    MemoryProtection protection;
    SectionObject *section;
    void *alias;
    void *reservation;
    MemoryCodeBacking *code_backing;
    bool section_view;
    bool alias_mapped;
    bool backing_charged;
    bool source_mapped;
    MemoryMappedSection *shared_mapping;
#ifdef __SWITCH__
    MemorySwitchAnchor *shared_anchor;
    MemoryAllocationRegion *shared_next;
    MemoryCodeBacking *shared_copy;
    uint64_t shared_offset;
    bool shared_aliased;
    bool shared_writable;
#endif
};

struct SectionObject {
    RuntimeMemoryState *state;
    size_t references;
    size_t size;
    MemoryProtection maximum_protection;
    bool file_backed;
    bool backing_ready;
    void *file;
    MemoryPlatformBacking anonymous;
};

struct RuntimeMemoryState {
    RuntimeMemoryState *next;
    RuntimeContext *runtime;
    GuestMemoryContext root;
    GuestMemoryContext *children;
    uint64_t next_context_id;
    uint64_t next_allocation_id;
    uint64_t native_minimum_address;
    MemoryAddressRange address_range;
    MemoryAddressRange excluded_ranges[MEMORY_KERNEL_RANGE_COUNT];
    void *low_window_reservation;
    MemoryAllocationRegion regions;
    MemoryNativeHeapStats heap;
    MemorySectionBackingOps file_operations;
    void *file_context;
    size_t sections;
    MemoryMappedSection *mappings;
};

void memory_lock(void);
void memory_unlock(void);
RuntimeMemoryState *memory_find_state_locked(RuntimeContext *runtime);
RuntimeStatus memory_start(RuntimeContext *runtime);
void memory_stop(RuntimeContext *runtime);
void memory_report_cleanup(RuntimeStatus status);
void memory_mapping_clear_locked(GuestMemoryContext *context);
RuntimeStatus memory_mapping_retain_locked(MemoryMappedSection *mapping);
void memory_mapping_release_locked(MemoryMappedSection *mapping);
#ifdef __SWITCH__
int memory_switch_mapping_descriptor(uint64_t size);
void *memory_switch_anonymous_lock_source(int descriptor);
void memory_switch_anonymous_unlock_source(int descriptor, uint64_t anchor);
bool memory_switch_is_anonymous(int descriptor);
bool memory_switch_same_descriptor(int first, int second);
RuntimeStatus memory_switch_section_create(int descriptor, uint64_t size, MemorySwitchSection **out_section);
RuntimeStatus memory_switch_section_server_view(RuntimeMemoryState *, MemorySwitchSection *, void **);
void memory_switch_section_destroy(RuntimeMemoryState *state, MemorySwitchSection *section);
size_t memory_switch_section_slice(const MemorySwitchSection *section, uint64_t offset, size_t size);
RuntimeStatus memory_switch_shared_attach(MemoryAllocationRegion *region, MemorySwitchSection *section,
                                          uint64_t offset, MemoryProtection protection);
RuntimeStatus memory_switch_shared_detach(MemoryAllocationRegion *region, bool flush);
RuntimeStatus memory_switch_suspend_private_backing(MemoryAllocationRegion *region);
RuntimeStatus memory_switch_restore_private_backing(MemoryAllocationRegion *region);
void memory_switch_discard_private_backing(MemoryAllocationRegion *region);
#else
RuntimeStatus memory_platform_map_shared(MemoryAllocationRegion *region, int descriptor, uint64_t offset,
                                        size_t size, MemoryProtection protection);
RuntimeStatus memory_platform_discard_shared(MemoryAllocationRegion *region);
#endif
RuntimeStatus memory_allocate_native(RuntimeContext *runtime, size_t size, size_t alignment, void **out_address);
RuntimeStatus memory_release_native(RuntimeContext *runtime, void *address, size_t size);

bool memory_round_size(size_t size, size_t *rounded);
bool memory_valid_protection(MemoryProtection protection);
RuntimeStatus memory_claim_region(GuestMemoryContext *context, const MemoryPlacement *placement,
                                  uint64_t minimum_address, size_t size, MemoryAllocationRegion **out_region);
RuntimeStatus memory_drop_region(MemoryAllocationRegion *region);
MemoryAllocationRegion *memory_find_region(GuestMemoryContext *context, uint64_t address);
MemoryAllocationRegion *memory_find_containing_region(GuestMemoryContext *context, uint64_t address);
uint64_t memory_region_end(const MemoryAllocationRegion *region);
RuntimeStatus memory_split_region(MemoryAllocationRegion *region, uint64_t address,
                                  MemoryAllocationRegion **out_right);
bool memory_same_allocation(const MemoryAllocationRegion *left, const MemoryAllocationRegion *right);
void memory_coalesce_regions(MemoryAllocationRegion *before, uint64_t end);
RuntimeStatus memory_section_release_locked(SectionObject *section);
RuntimeStatus memory_section_detach(MemoryAllocationRegion *region);

bool memory_heap_can_charge(const RuntimeMemoryState *state, size_t size);
void memory_heap_charge(RuntimeMemoryState *state, size_t size);
void memory_heap_uncharge(RuntimeMemoryState *state, size_t size);
RuntimeStatus memory_low_window_open(RuntimeMemoryState *state);
void memory_low_window_close(RuntimeMemoryState *state);
#ifdef __SWITCH__
bool memory_compact_guest_overlaps(uint64_t address, size_t size);
#endif

RuntimeStatus memory_platform_reserve(MemoryAllocationRegion *region, bool top_down, uint64_t *out_resume);
RuntimeStatus memory_platform_release(MemoryAllocationRegion *region);
RuntimeStatus memory_platform_flush(MemoryAllocationRegion *region, MemoryView range);
RuntimeStatus memory_platform_protect(MemoryAllocationRegion *region, MemoryProtection protection);
RuntimeStatus memory_platform_prepare_protection(MemoryAllocationRegion *region, uint64_t start, uint64_t end,
                                                 MemoryProtection protection);
RuntimeStatus memory_platform_advise(MemoryAllocationRegion *region, uint32_t advice);
RuntimeStatus memory_platform_split(MemoryAllocationRegion *left, MemoryAllocationRegion *right);
bool memory_platform_merge(MemoryAllocationRegion *left, MemoryAllocationRegion *right);
RuntimeStatus memory_platform_backing_create(SectionObject *section);
RuntimeStatus memory_platform_backing_destroy(SectionObject *section);
RuntimeStatus memory_platform_alias_map(MemoryAllocationRegion *region, size_t offset, MemoryProtection protection);
RuntimeStatus memory_platform_alias_unmap(MemoryAllocationRegion *region);

RuntimeStatus memory_register_server(ServerBus *bus);
typedef struct MemoryImageSharedSlice {
    uint64_t shared_offset;
    uint64_t file_offset;
    size_t file_size;
} MemoryImageSharedSlice;

typedef struct MemoryImageSharedSections {
    uint64_t total_size;
    size_t count;
    MemoryImageSharedSlice *slices;
} MemoryImageSharedSections;

RuntimeStatus memory_image_read_version(int descriptor, MemoryImageInfo *image, uint8_t **version,
                                        uint32_t *version_size, MemoryImageSharedSections *shared);

#endif
