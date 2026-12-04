#ifndef CARAFE_TRANSLATION_INTERNAL_H
#define CARAFE_TRANSLATION_INTERNAL_H

#include <pthread.h>

#include "memory.h"
#include "translation.h"

typedef struct TranslationJitArena TranslationJitArena;
typedef struct TranslationJitMapping TranslationJitMapping;

typedef struct TranslationJitBacking {
    MemoryView executable;
    MemoryView writable;
    SectionObject *section;
    void *native;
} TranslationJitBacking;

typedef struct TranslationState {
    RuntimeContext *runtime;
    GuestMemoryContext *root_memory;
    TranslationFexBridge operations;
    void *bridge;
    pthread_mutex_t registry_mutex;
    pthread_mutex_t initialize_mutex;
    TranslationJitArena *arenas;
    size_t next_arena_size;
    void *stats_base;
    size_t stats_capacity;
    size_t stats_visible_size;
    int wow64_initialized;
} TranslationState;

TranslationState *translation_active_state(const RuntimeContext *runtime);
TranslationState *translation_unix_state(void);
RuntimeStatus translation_current_guest(TranslationState *state, TranslationGuest *out_guest);
RuntimeStatus translation_guest_owner(const TranslationGuest *guest, TranslationGuest *out_owner);
RuntimeStatus translation_guest_memory(TranslationState *state, GuestProcess *process,
                                        GuestMemoryContext **out_context);
void translation_report_cleanup(RuntimeContext *runtime, RuntimeStatus status);
void translation_lock(pthread_mutex_t *mutex);
void translation_unlock(pthread_mutex_t *mutex);

extern const TranslationJitHotPath translation_jit_hot_path;
void translation_jit_release_guest(TranslationState *state, GuestProcess *process);
void translation_jit_release_all(TranslationState *state);

RuntimeStatus translation_jit_open_backing(GuestMemoryContext *root, RuntimeContext *runtime, size_t size,
                                           TranslationJitBacking *backing);
RuntimeStatus translation_jit_close_backing(GuestMemoryContext *root, TranslationJitBacking *backing);
void translation_jit_flush_backing(uintptr_t writable, uintptr_t executable, size_t size);

RuntimeStatus translation_allocate_engine_view(TranslationState *state, const TranslationGuest *guest,
                                               TranslationFexEngineView *request);
RuntimeStatus translation_handle_exception(RuntimeContext *runtime, GuestProcess *process,
                                           void *exception_context);

#endif
