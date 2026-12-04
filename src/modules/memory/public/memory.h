#ifndef CARAFE_MEMORY_H
#define CARAFE_MEMORY_H

#include "server_bus.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MEMORY_PAGE_SIZE UINT64_C(0x1000)
#define MEMORY_LARGE_ALIGNMENT UINT64_C(0x200000)
#define MEMORY_WIDE_BASE UINT64_C(0x100000000)

typedef struct GuestMemoryContext GuestMemoryContext;
typedef struct SectionObject SectionObject;
typedef uint32_t MemoryProtection;

enum {
    MEMORY_PROTECTION_NONE = 0,
    MEMORY_PROTECTION_READ = 1u << 0,
    MEMORY_PROTECTION_WRITE = 1u << 1,
    MEMORY_PROTECTION_EXECUTE = 1u << 2,
    MEMORY_PLACEMENT_TOP_DOWN = 1u << 0,
    MEMORY_PLACEMENT_WOW64 = 1u << 1,
    MEMORY_ENGINE_COMMIT = 1u << 0,
    MEMORY_ENGINE_WIDE = 1u << 1
};

enum {
    MEMORY_ADVICE_WILLNEED = 3,
    MEMORY_ADVICE_DONTNEED = 4,
    MEMORY_ADVICE_NOHUGEPAGE = 15
};

typedef struct MemoryPlacement {
    uint64_t address;
    uint64_t address_limit;
    uint64_t alignment;
    uint32_t flags;
} MemoryPlacement;

typedef struct MemoryAllocationRequest {
    MemoryPlacement placement;
    size_t size;
    MemoryProtection protection;
} MemoryAllocationRequest;

typedef struct MemoryView {
    uint64_t address;
    size_t size;
} MemoryView;

typedef struct MemoryNativeHeapStats {
    size_t backing_bytes;
    size_t peak_backing_bytes;
} MemoryNativeHeapStats;

/* Callbacks run under the memory lock and must not reenter memory. The adapter context
 * must outlive the runtime. Acquire returns one owned backing reference, which memory
 * holds until the section and its last view are released. Map and unmap are atomic on
 * failure. Map replaces the supplied inaccessible reservation. Unmap restores it. */
typedef struct MemorySectionBackingOps {
    RuntimeStatus (*acquire)(void *context, GuestProcess *process, ServerHandle file,
                             size_t size, MemoryProtection maximum_protection, void **out_backing);
    void (*release)(void *context, void *backing);
    RuntimeStatus (*map)(void *context, void *backing, uint64_t address, size_t offset,
                         size_t size, MemoryProtection protection, void **out_alias);
    RuntimeStatus (*unmap)(void *context, void *backing, void *alias, uint64_t address, size_t size);
} MemorySectionBackingOps;

extern const RuntimeModule carafe_module_memory;

/* NULL process selects context 0. Returned contexts are borrowed. Quiesce their
 * users before exit or destruction. Child contexts borrow the process identity
 * and take the exclusive WoW64 limit used by that guest's TEB. */
RuntimeStatus memory_context_get(RuntimeContext *runtime, GuestProcess *process,
                                 GuestMemoryContext **out_context);
RuntimeStatus memory_context_create(RuntimeContext *runtime, GuestProcess *process,
                                    uint64_t wow64_address_limit, GuestMemoryContext **out_context);
/* Creates a child context and registers its unique nonzero guest PID.
 * Subrange operations require this form for child contexts. */
RuntimeStatus memory_context_create_for_pid(RuntimeContext *runtime, GuestProcess *process, uint32_t guest_pid,
                                            uint64_t wow64_address_limit, GuestMemoryContext **out_context);
RuntimeStatus memory_context_destroy(RuntimeContext *runtime, GuestProcess *process);
uint64_t memory_context_id(const GuestMemoryContext *context);

/* Returns the context's borrowed section handle table. Serialize its operations. */
HandleTable *memory_context_handles(GuestMemoryContext *context);

/* Address zero chooses a free range. Limits are exclusive, with zero meaning the
 * platform limit. WOW64 applies the context limit or falls back to 4 GiB.
 * Size rounds up to whole pages. Nonzero alignment must be a power of two.
 * Unhinted large views prefer 2 MiB alignment when alignment is unspecified. */
RuntimeStatus memory_allocate(GuestMemoryContext *context, const MemoryAllocationRequest *request,
                              MemoryView *out_view);

/* Protects or releases a complete anonymous allocation or one survivor of a
 * partial release. Mixed page protections do not change its view bounds. */
RuntimeStatus memory_protect(GuestMemoryContext *context, MemoryView view, MemoryProtection protection);
RuntimeStatus memory_release(GuestMemoryContext *context, MemoryView view);

/* All subranges require nonzero page-aligned address and size within one live
 * anonymous allocation or survivor. PID 0 selects the root context. Invalid
 * arguments return INVALID_ARGUMENT, unowned ranges return NOT_FOUND.
 * On platform failure, earlier runs of pages may already have changed. */

/* Makes pages accessible with the requested non-NONE protection. Does not
 * discard data from pages that already have backing. */
RuntimeStatus memory_commit_subrange(RuntimeContext *context, uint32_t guest_pid, uint64_t address, uint64_t size,
                                     MemoryProtection protection);

/* Changes permissions, committing backing if needed. NONE keeps existing data
 * inaccessible. On success, optionally returns the first page's old protection. */
RuntimeStatus memory_protect_subrange(RuntimeContext *context, uint32_t guest_pid, uint64_t address, uint64_t size,
                                      MemoryProtection protection, MemoryProtection *previous_protection);

/* Unmaps only the requested pages. Surviving pages retain their data and protection. */
RuntimeStatus memory_release_subrange(RuntimeContext *context, uint32_t guest_pid, uint64_t address, uint64_t size);

/* DONTNEED discards data without changing permissions. WILLNEED and NOHUGEPAGE
 * are advisory hints. Unknown advice returns NOT_SUPPORTED. */
RuntimeStatus memory_advise_subrange(RuntimeContext *context, uint32_t guest_pid, uint64_t address, uint64_t size,
                                     uint32_t advice);

/* Places engine views top-down. Unhinted WIDE starts at 4 GiB. COMMIT makes the
 * view writable. Pass context 0 for shared WoW64 storage. */
RuntimeStatus memory_allocate_engine_view(GuestMemoryContext *context, const MemoryPlacement *placement,
                                          size_t size, uint32_t flags, MemoryView *out_view);

/* Reports current and peak bytes charged to module-owned native backing. */
RuntimeStatus memory_native_heap_stats(RuntimeContext *runtime, MemoryNativeHeapStats *out_stats);

/* Copies a single file adapter into the runtime. Register before issuing file requests. */
RuntimeStatus memory_register_section_backing(RuntimeContext *runtime,
                                              const MemorySectionBackingOps *operations, void *context);

/* Returns one owned section reference. Release caller references before shutdown.
 * A section belongs to its creating runtime and can be mapped by its contexts. */
RuntimeStatus memory_section_create(RuntimeContext *runtime, size_t size, MemoryProtection maximum_protection,
                                    SectionObject **out_section);
RuntimeStatus memory_section_create_file(RuntimeContext *runtime, GuestProcess *process, ServerHandle file,
                                         size_t size, MemoryProtection maximum_protection,
                                         SectionObject **out_section);
RuntimeStatus memory_section_retain(SectionObject *section);
RuntimeStatus memory_section_release(SectionObject *section);

/* Maps a page-aligned section slice and retains the backing for the view lifetime.
 * Size zero maps through the end. Failed unmap leaves the view owned by its context.
 * On Horizon, anonymous aliases support NONE and READ|WRITE. */
RuntimeStatus memory_section_map(GuestMemoryContext *context, SectionObject *section,
                                 const MemoryPlacement *placement, size_t offset, size_t size,
                                 MemoryProtection protection, MemoryView *out_view);
RuntimeStatus memory_section_unmap(GuestMemoryContext *context, uint64_t address);

/* Server requests use the following native payloads. VM clients on the hot path
 * call the memory port directly. */
enum {
    MEMORY_SERVER_CREATE_SECTION = 63,
    MEMORY_SERVER_SECTION_INFO = 65,
    MEMORY_SERVER_MAP_VIEW = 67,
    MEMORY_SERVER_UNMAP_VIEW = 71,
    MEMORY_SERVER_ALLOCATE = 0xe00,
    MEMORY_SERVER_PROTECT = 0xe01,
    MEMORY_SERVER_RELEASE = 0xe02
};

typedef struct MemoryServerSectionCreate {
    size_t size;
    MemoryProtection maximum_protection;
    ServerHandle file;
} MemoryServerSectionCreate;

typedef struct MemoryServerSectionInfo {
    size_t size;
    MemoryProtection maximum_protection;
} MemoryServerSectionInfo;

typedef struct MemoryServerMapView {
    ServerHandle section;
    MemoryPlacement placement;
    size_t offset;
    size_t size;
    MemoryProtection protection;
} MemoryServerMapView;

typedef struct MemoryServerProtect {
    MemoryView view;
    MemoryProtection protection;
} MemoryServerProtect;

#ifdef __cplusplus
}
#endif

#endif
