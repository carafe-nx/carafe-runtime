#include <stdlib.h>
#include <string.h>

#include "translation_internal.h"
#include "unixlib.h"

#define FEX_STATUS_SUCCESS INT32_C(0)
#define FEX_STATUS_UNSUCCESSFUL (-INT32_C(1073741823))
#define FEX_STATUS_INVALID_PARAMETER (-INT32_C(1073741811))
#define FEX_STATUS_NO_MEMORY (-INT32_C(1073741801))
#define FEX_STATUS_ACCESS_DENIED (-INT32_C(1073741790))
#define FEX_STATUS_REVISION_MISMATCH (-INT32_C(1073741735))
#define FEX_STATUS_NOT_SUPPORTED (-INT32_C(1073741637))
#define FEX_STATUS_INTERNAL_ERROR (-INT32_C(1073741595))

_Static_assert(TRANSLATION_FEX_ABI_VERSION == WINE_NX_FEX_ABI_VERSION, "FEX ABI version");
_Static_assert(TRANSLATION_FEX_QUERY == WINE_NX_FEX_QUERY, "query slot");
_Static_assert(TRANSLATION_FEX_ALLOCATE == WINE_NX_FEX_ALLOC, "allocate slot");
_Static_assert(TRANSLATION_FEX_RELEASE == WINE_NX_FEX_FREE, "release slot");
_Static_assert(TRANSLATION_FEX_FLUSH == WINE_NX_FEX_FLUSH, "flush slot");
_Static_assert(TRANSLATION_FEX_ATTACH_THREAD == WINE_NX_FEX_ATTACH_THREAD, "attach slot");
_Static_assert(TRANSLATION_FEX_HEAP_ALLOCATE == WINE_NX_FEX_HEAP_ALLOC, "heap allocate slot");
_Static_assert(TRANSLATION_FEX_HEAP_REALLOCATE == WINE_NX_FEX_HEAP_REALLOC, "heap reallocate slot");
_Static_assert(TRANSLATION_FEX_HEAP_FREE == WINE_NX_FEX_HEAP_FREE, "heap free slot");
_Static_assert(TRANSLATION_FEX_PROTECT_CODE == WINE_NX_FEX_PROTECT_CODE, "protect code slot");
_Static_assert(TRANSLATION_FEX_ALLOCATE_ENGINE_VIEW == 16, "engine view slot");
_Static_assert(TRANSLATION_FEX_UNIX_CALL_COUNT == 17, "FEX ABI table length");

_Static_assert(sizeof(TranslationFexQuery) == sizeof(struct wine_nx_fex_query), "query ABI");
_Static_assert(sizeof(TranslationFexMemory) == sizeof(struct wine_nx_fex_memory), "JIT memory ABI");
_Static_assert(sizeof(TranslationFexHeap) == sizeof(struct wine_nx_fex_heap), "heap ABI");
_Static_assert(sizeof(TranslationFexProtection) == sizeof(struct wine_nx_fex_protection), "protection ABI");
_Static_assert(offsetof(TranslationFexQuery, size) == 4, "query size offset");
_Static_assert(offsetof(TranslationFexMemory, rx) == 8, "JIT executable offset");
_Static_assert(offsetof(TranslationFexMemory, rw) == 16, "JIT writable offset");
_Static_assert(offsetof(TranslationFexHeap, pointer) == 8, "heap pointer offset");
_Static_assert(offsetof(TranslationFexHeap, zero) == 16, "heap zero offset");
_Static_assert(offsetof(TranslationFexProtection, enable) == 8, "protection enable offset");
_Static_assert(sizeof(TranslationFexStatsArea) == 16, "stats ABI");
_Static_assert(offsetof(TranslationFexStatsArea, map_size) == 8, "stats map size offset");
_Static_assert(offsetof(TranslationFexStatsArea, max_size) == 12, "stats maximum size offset");
_Static_assert(sizeof(TranslationFexEngineView) == 32, "engine view ABI");
_Static_assert(offsetof(TranslationFexEngineView, address) == 0, "engine view address offset");
_Static_assert(offsetof(TranslationFexEngineView, size) == 8, "engine view size offset");
_Static_assert(offsetof(TranslationFexEngineView, commit) == 16, "engine view commit offset");
_Static_assert(offsetof(TranslationFexEngineView, wide) == 24, "engine view wide offset");

static TranslationNtStatus to_ntstatus(RuntimeStatus status)
{
    switch (status) {
    case RUNTIME_STATUS_OK:
        return FEX_STATUS_SUCCESS;
    case RUNTIME_STATUS_INVALID_ARGUMENT:
    case RUNTIME_STATUS_NOT_FOUND:
        return FEX_STATUS_INVALID_PARAMETER;
    case RUNTIME_STATUS_OUT_OF_MEMORY:
    case RUNTIME_STATUS_LIMIT_REACHED:
        return FEX_STATUS_NO_MEMORY;
    case RUNTIME_STATUS_NOT_SUPPORTED:
        return FEX_STATUS_NOT_SUPPORTED;
    case RUNTIME_STATUS_PERMISSION_DENIED:
        return FEX_STATUS_ACCESS_DENIED;
    case RUNTIME_STATUS_INTERNAL_ERROR:
        return FEX_STATUS_INTERNAL_ERROR;
    default:
        return FEX_STATUS_UNSUCCESSFUL;
    }
}

static TranslationNtStatus unsupported(void *arguments)
{
    (void)arguments;
    return FEX_STATUS_NOT_SUPPORTED;
}

static TranslationNtStatus attach_thread(void *arguments)
{
    (void)arguments;
    TranslationState *state = translation_unix_state();
    if (!state || !state->operations.attach_thread)
        return FEX_STATUS_NOT_SUPPORTED;
    RuntimeStatus status = state->operations.attach_thread(state->bridge);
    return status == RUNTIME_STATUS_OK ? FEX_STATUS_SUCCESS : FEX_STATUS_NO_MEMORY;
}

static TranslationNtStatus query(void *arguments)
{
    const TranslationFexQuery *request = arguments;
    if (!request || request->size != sizeof(*request) || request->version != TRANSLATION_FEX_ABI_VERSION)
        return FEX_STATUS_REVISION_MISMATCH;
    return attach_thread(NULL);
}

static TranslationNtStatus initialize_stats_area(TranslationState *state, TranslationFexStatsArea *request)
{
    if (state->stats_base)
        return FEX_STATUS_INTERNAL_ERROR;
    void *base = aligned_alloc(MEMORY_PAGE_SIZE, request->max_size);
    if (!base)
        return FEX_STATUS_NO_MEMORY;
    memset(base, 0, request->max_size);
    state->stats_base = base;
    state->stats_capacity = request->max_size;
    request->base = (uintptr_t)base;
    return FEX_STATUS_SUCCESS;
}

static TranslationNtStatus stats_area(void *arguments)
{
    TranslationFexStatsArea *request = arguments;
    if (!request || !request->max_size || request->max_size % MEMORY_PAGE_SIZE ||
        request->map_size > request->max_size)
        return FEX_STATUS_INVALID_PARAMETER;
    TranslationState *state = translation_unix_state();
    if (!state)
        return FEX_STATUS_NOT_SUPPORTED;
    translation_lock(&state->registry_mutex);
    TranslationNtStatus status = FEX_STATUS_SUCCESS;
    if (!request->base) {
        status = initialize_stats_area(state, request);
    } else if (request->base != (uintptr_t)state->stats_base || request->map_size > state->stats_capacity) {
        status = FEX_STATUS_INVALID_PARAMETER;
    }
    if (!status)
        state->stats_visible_size = request->map_size;
    translation_unlock(&state->registry_mutex);
    return status;
}

static TranslationNtStatus stats_delete(void *arguments)
{
    (void)arguments;
    return FEX_STATUS_SUCCESS;
}

static TranslationNtStatus allocate(void *arguments)
{
    TranslationFexMemory *request = arguments;
    if (!request || !request->size || request->size > SIZE_MAX || request->size % MEMORY_PAGE_SIZE)
        return FEX_STATUS_INVALID_PARAMETER;
    request->rx = request->rw = 0;
    TranslationState *state = translation_unix_state();
    TranslationGuest guest;
    RuntimeStatus status = translation_current_guest(state, &guest);
    if (status != RUNTIME_STATUS_OK)
        return to_ntstatus(status);
    TranslationCodeRange range;
    status = translation_jit_hot_path.allocate(state->runtime, &guest, (size_t)request->size, &range);
    if (status == RUNTIME_STATUS_OK) {
        request->rx = range.executable;
        request->rw = range.writable;
    }
    return to_ntstatus(status);
}

static TranslationNtStatus release(void *arguments)
{
    const TranslationFexMemory *request = arguments;
    if (!request || !request->size || request->size > SIZE_MAX || !request->rx || request->rx > UINTPTR_MAX)
        return FEX_STATUS_INVALID_PARAMETER;
    TranslationState *state = translation_unix_state();
    TranslationGuest guest;
    RuntimeStatus status = translation_current_guest(state, &guest);
    if (status == RUNTIME_STATUS_OK)
        status = translation_jit_hot_path.release(state->runtime, &guest, (uintptr_t)request->rx,
                                                 (size_t)request->size);
    return to_ntstatus(status);
}

static TranslationNtStatus flush(void *arguments)
{
    const TranslationFexMemory *request = arguments;
    if (!request || !request->size || request->size > SIZE_MAX || !request->rx || request->rx > UINTPTR_MAX)
        return FEX_STATUS_INVALID_PARAMETER;
    TranslationState *state = translation_unix_state();
    TranslationGuest guest;
    RuntimeStatus status = translation_current_guest(state, &guest);
    if (status == RUNTIME_STATUS_OK)
        status = translation_jit_hot_path.flush(state->runtime, &guest, (uintptr_t)request->rx,
                                               (size_t)request->size);
    return to_ntstatus(status);
}

static TranslationNtStatus heap_allocate(void *arguments)
{
    TranslationFexHeap *request = arguments;
    if (!request || !request->size || request->size > SIZE_MAX || request->zero > 1)
        return FEX_STATUS_INVALID_PARAMETER;
    void *pointer = request->zero ? calloc(1, (size_t)request->size) : malloc((size_t)request->size);
    request->pointer = (uintptr_t)pointer;
    return pointer ? FEX_STATUS_SUCCESS : FEX_STATUS_NO_MEMORY;
}

static TranslationNtStatus heap_reallocate(void *arguments)
{
    TranslationFexHeap *request = arguments;
    if (!request || !request->size || request->size > SIZE_MAX || request->zero || request->pointer > UINTPTR_MAX)
        return FEX_STATUS_INVALID_PARAMETER;
    void *pointer = realloc((void *)(uintptr_t)request->pointer, (size_t)request->size);
    if (!pointer)
        return FEX_STATUS_NO_MEMORY;
    request->pointer = (uintptr_t)pointer;
    return FEX_STATUS_SUCCESS;
}

static TranslationNtStatus heap_free(void *arguments)
{
    TranslationFexHeap *request = arguments;
    if (!request || request->pointer > UINTPTR_MAX)
        return FEX_STATUS_INVALID_PARAMETER;
    free((void *)(uintptr_t)request->pointer);
    request->pointer = 0;
    return FEX_STATUS_SUCCESS;
}

static TranslationNtStatus protect_code(void *arguments)
{
    const TranslationFexProtection *request = arguments;
    if (!request || request->address > UINTPTR_MAX || request->enable > 1)
        return FEX_STATUS_INVALID_PARAMETER;
    TranslationState *state = translation_unix_state();
    TranslationGuest guest;
    RuntimeStatus status = translation_current_guest(state, &guest);
    if (status == RUNTIME_STATUS_OK)
        status = translation_jit_hot_path.protect_code(state->runtime, &guest, (uintptr_t)request->address,
                                                      (uint32_t)request->enable);
    return to_ntstatus(status);
}

static TranslationNtStatus allocate_engine_view(void *arguments)
{
    TranslationState *state = translation_unix_state();
    TranslationGuest guest;
    RuntimeStatus status = translation_current_guest(state, &guest);
    if (status == RUNTIME_STATUS_OK)
        status = translation_allocate_engine_view(state, &guest, arguments);
    return to_ntstatus(status);
}

const TranslationUnixEntry translation_fex_unix_table[TRANSLATION_FEX_UNIX_CALL_COUNT] = {
    [0] = unsupported,
    [1] = unsupported,
    [2] = unsupported,
    [3] = unsupported,
    [TRANSLATION_FEX_STATS_AREA] = stats_area,
    [TRANSLATION_FEX_STATS_DELETE] = stats_delete,
    [6] = unsupported,
    [TRANSLATION_FEX_QUERY] = query,
    [TRANSLATION_FEX_ALLOCATE] = allocate,
    [TRANSLATION_FEX_RELEASE] = release,
    [TRANSLATION_FEX_FLUSH] = flush,
    [TRANSLATION_FEX_ATTACH_THREAD] = attach_thread,
    [TRANSLATION_FEX_HEAP_ALLOCATE] = heap_allocate,
    [TRANSLATION_FEX_HEAP_REALLOCATE] = heap_reallocate,
    [TRANSLATION_FEX_HEAP_FREE] = heap_free,
    [TRANSLATION_FEX_PROTECT_CODE] = protect_code,
    [TRANSLATION_FEX_ALLOCATE_ENGINE_VIEW] = allocate_engine_view
};

TranslationNtStatus translation_fex_unix_call(uint32_t slot, void *arguments)
{
    if (slot >= TRANSLATION_FEX_UNIX_CALL_COUNT)
        return FEX_STATUS_NOT_SUPPORTED;
    return translation_fex_unix_table[slot](arguments);
}
