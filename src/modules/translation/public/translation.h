#ifndef CARAFE_TRANSLATION_H
#define CARAFE_TRANSLATION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "module.h"

#ifdef __cplusplus
extern "C" {
#endif

extern const RuntimeModule carafe_module_translation;

typedef uint32_t TranslationMachine;
enum {
    TRANSLATION_MACHINE_WOW64 = 0x014c,
    TRANSLATION_MACHINE_ARM64EC = 0xa641
};

typedef struct TranslationGuest {
    GuestProcess *process;
    uint64_t pid;
    TranslationMachine machine;
} TranslationGuest;

typedef struct TranslationFexEngineView TranslationFexEngineView;

/* The Wine bridge supplies the resolved FEX entry points and thread-local guest identity.
 * The context switch returns the previous context ID. An adapter with no context switch
 * must identify the root process for shared initialization. The initializer may call the Unix table.
 * Code-range callbacks update ARM64EC's code map. Code protection traps guest writes without
 * changing guest permissions. JIT code-range callbacks cannot reenter the JIT registry.
 * An optional engine-view allocator owns non-JIT virtual views and writes the address on success. */

typedef struct TranslationFexBridge {
    RuntimeStatus (*identify_guest)(void *bridge, GuestProcess *process, TranslationGuest *out_guest);
    RuntimeStatus (*current_guest)(void *bridge, TranslationGuest *out_guest);
    uint64_t (*switch_memory_context)(void *bridge, uint64_t context_id);
    RuntimeStatus (*initialize_wow64_process)(void *bridge);
    RuntimeStatus (*enter)(void *bridge, const TranslationGuest *guest, uintptr_t entry_point);
    RuntimeStatus (*attach_thread)(void *bridge);
    RuntimeStatus (*handle_exception)(void *bridge, GuestProcess *process, void *exception_context);
    RuntimeStatus (*set_code_range)(void *bridge, const TranslationGuest *guest,
                                    uintptr_t address, size_t size, uint32_t enable);
    RuntimeStatus (*protect_code)(void *bridge, const TranslationGuest *guest,
                                   uintptr_t address, uint32_t enable);
    bool (*is_root_guest)(void *bridge, const GuestProcess *process);
    RuntimeStatus (*allocate_engine_view)(void *bridge, TranslationFexEngineView *view);
} TranslationFexBridge;

/* Copies callbacks into the active runtime. Call once before starting guest threads.
 * The bridge data remains borrowed until runtime shutdown. */
RuntimeStatus translation_register_fex_bridge(RuntimeContext *runtime,
                                               const TranslationFexBridge *operations, void *bridge);

typedef struct TranslationCodeRange {
    uintptr_t executable;
    uintptr_t writable;
    size_t size;
} TranslationCodeRange;

/* Allocate returns RX/RW aliases of one mapping. Release requires its exact size.
 * Flush and find accept interior executable addresses. Find returns a borrowed snapshot.
 * Protect toggles write trapping for one guest page, not for the JIT aliases.
 * The process owner quiesces calls and executable users before release or guest exit. */
typedef struct TranslationJitHotPath {
    RuntimeStatus (*allocate)(RuntimeContext *runtime, const TranslationGuest *guest, size_t size,
                              TranslationCodeRange *out_range);
    RuntimeStatus (*release)(RuntimeContext *runtime, const TranslationGuest *guest,
                             uintptr_t executable, size_t size);
    RuntimeStatus (*find_code_range)(RuntimeContext *runtime, const TranslationGuest *guest,
                                     uintptr_t executable, TranslationCodeRange *out_range);
    RuntimeStatus (*flush)(RuntimeContext *runtime, const TranslationGuest *guest,
                           uintptr_t executable, size_t size);
    RuntimeStatus (*protect_code)(RuntimeContext *runtime, const TranslationGuest *guest,
                                  uintptr_t address, uint32_t enable);
} TranslationJitHotPath;

/* Returns the direct JIT port or NULL if this runtime is inactive. */
const TranslationJitHotPath *translation_get_jit_hot_path(const RuntimeContext *runtime);

/* Releases an exiting guest's owned JIT ranges after its threads stop and before releasing its views.
 * The caller must bind the guest context. Shared WoW64 code is not released.
 * Failed releases can be retried while the guest views remain live. */
RuntimeStatus translation_release_guest_jit(RuntimeContext *runtime, GuestProcess *process);

enum {
    TRANSLATION_FEX_ABI_VERSION = 3,
    TRANSLATION_FEX_STATS_AREA = 4,
    TRANSLATION_FEX_STATS_DELETE = 5,
    TRANSLATION_FEX_QUERY = 7,
    TRANSLATION_FEX_ALLOCATE = 8,
    TRANSLATION_FEX_RELEASE = 9,
    TRANSLATION_FEX_FLUSH = 10,
    TRANSLATION_FEX_ATTACH_THREAD = 11,
    TRANSLATION_FEX_HEAP_ALLOCATE = 12,
    TRANSLATION_FEX_HEAP_REALLOCATE = 13,
    TRANSLATION_FEX_HEAP_FREE = 14,
    TRANSLATION_FEX_PROTECT_CODE = 15,
    TRANSLATION_FEX_ALLOCATE_ENGINE_VIEW = 16,
    TRANSLATION_FEX_UNIX_CALL_COUNT = 17
};

typedef struct TranslationFexQuery {
    uint32_t version;
    uint32_t size;
} TranslationFexQuery;

typedef struct TranslationFexMemory {
    uint64_t size;
    uint64_t rx;
    uint64_t rw;
} TranslationFexMemory;

typedef struct TranslationFexHeap {
    uint64_t size;
    uint64_t pointer;
    uint64_t zero;
} TranslationFexHeap;

typedef struct TranslationFexProtection {
    uint64_t address;
    uint64_t enable;
} TranslationFexProtection;

typedef struct TranslationFexStatsArea {
    uint64_t base;
    uint32_t map_size;
    uint32_t max_size;
} TranslationFexStatsArea;

/* The input address is zero for placement by memory. On success only address changes.
 * Commit and wide are either zero or one. Unhinted wide views start at 4 GiB. */
struct TranslationFexEngineView {
    uint64_t address;
    uint64_t size;
    uint64_t commit;
    uint64_t wide;
};

/* Wine-compatible NTSTATUS entries. Payloads are borrowed for the synchronous call. */
typedef int32_t TranslationNtStatus;
typedef TranslationNtStatus (*TranslationUnixEntry)(void *arguments);
extern const TranslationUnixEntry translation_fex_unix_table[TRANSLATION_FEX_UNIX_CALL_COUNT];
TranslationNtStatus translation_fex_unix_call(uint32_t slot, void *arguments);

typedef struct TranslationWow64Registers {
    uint32_t instruction_pointer;
    uint32_t stack_pointer;
    uint32_t frame_pointer;
    uint32_t from_fex;
} TranslationWow64Registers;

/* Read memory from a quiesced thread. In-JIT, dirty, or unreadable FEX state falls
 * back to Wine's saved stack registers with instruction_pointer and from_fex zero. */
typedef RuntimeStatus (*TranslationReadMemory)(void *reader, uint64_t address,
                                               void *destination, size_t size);
RuntimeStatus translation_read_wow64_registers(TranslationReadMemory read, void *reader,
                                               uint64_t teb, TranslationWow64Registers *out_registers);

/* Resolves a supported FEX environment option. NULL value requests its default.
 * Returned strings have static lifetime. Matching option values ignores ASCII case. */
RuntimeStatus translation_resolve_fex_option(const char *name, const char *value,
                                             const char **out_value);

#ifdef __cplusplus
}
#endif

#endif
