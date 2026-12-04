#ifndef CARAFE_CORE_HOT_PATH_H
#define CARAFE_CORE_HOT_PATH_H

#include <stddef.h>
#include <stdint.h>

#include "module.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct GraphicsHotPath {
    RuntimeStatus (*submit)(RuntimeContext *context, const void *commands, size_t command_size);
    RuntimeStatus (*present)(RuntimeContext *context, void *surface);
} GraphicsHotPath;

typedef struct TranslationHotPath {
    RuntimeStatus (*execute)(RuntimeContext *context, GuestProcess *process, uintptr_t entry_point);
    RuntimeStatus (*handle_exception)(RuntimeContext *context, GuestProcess *process, void *exception_context);
} TranslationHotPath;

typedef struct MemoryHotPath {
    RuntimeStatus (*allocate)(RuntimeContext *context, size_t size, size_t alignment, void **out_address);
    RuntimeStatus (*release)(RuntimeContext *context, void *address, size_t size);
} MemoryHotPath;

typedef struct SynchronizationHotPath {
    RuntimeStatus (*wait)(RuntimeContext *context, const uint32_t *address, uint32_t expected_value,
                          uint64_t timeout_nanoseconds);
    RuntimeStatus (*wake)(RuntimeContext *context, const uint32_t *address, uint32_t maximum_waiters);
} SynchronizationHotPath;

struct HotPath {
    GraphicsHotPath graphics;
    TranslationHotPath translation;
    MemoryHotPath memory;
    SynchronizationHotPath synchronization;
};

/* Clears every callback. Register groups before publishing to readers. */
void hot_path_initialize(HotPath *hot_path);

/* Copies a nonempty group. An occupied group returns ALREADY_EXISTS. */
RuntimeStatus hot_path_register_graphics(HotPath *hot_path, const GraphicsHotPath *graphics);
RuntimeStatus hot_path_register_translation(HotPath *hot_path, const TranslationHotPath *translation);
RuntimeStatus hot_path_register_memory(HotPath *hot_path, const MemoryHotPath *memory);
RuntimeStatus hot_path_register_synchronization(HotPath *hot_path,
                                                const SynchronizationHotPath *synchronization);

/* Returns a borrowed group, or NULL if no callbacks have been registered. */
const GraphicsHotPath *hot_path_get_graphics(const HotPath *hot_path);
const TranslationHotPath *hot_path_get_translation(const HotPath *hot_path);
const MemoryHotPath *hot_path_get_memory(const HotPath *hot_path);
const SynchronizationHotPath *hot_path_get_synchronization(const HotPath *hot_path);

#ifdef __cplusplus
}
#endif

#endif
