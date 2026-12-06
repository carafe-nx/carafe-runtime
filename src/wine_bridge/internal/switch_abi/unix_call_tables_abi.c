#include "unix_call_abi_internal.h"

#include "translation.h"

NTSTATUS wine_bridge_unix_not_implemented(void *arguments)
{
    (void)arguments;
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS wine_bridge_unix_not_supported(void *arguments)
{
    (void)arguments;
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS wine_bridge_unix_success(void *arguments)
{
    (void)arguments;
    return STATUS_SUCCESS;
}

#define FEX_ENTRY(name, slot) \
    static NTSTATUS name(void *arguments) \
    { \
        return translation_fex_unix_table[slot](arguments); \
    }

FEX_ENTRY(fex_stats_area, TRANSLATION_FEX_STATS_AREA)
FEX_ENTRY(fex_stats_delete, TRANSLATION_FEX_STATS_DELETE)
FEX_ENTRY(fex_query, TRANSLATION_FEX_QUERY)
FEX_ENTRY(fex_allocate, TRANSLATION_FEX_ALLOCATE)
FEX_ENTRY(fex_release, TRANSLATION_FEX_RELEASE)
FEX_ENTRY(fex_flush, TRANSLATION_FEX_FLUSH)
FEX_ENTRY(fex_attach_thread, TRANSLATION_FEX_ATTACH_THREAD)
FEX_ENTRY(fex_heap_allocate, TRANSLATION_FEX_HEAP_ALLOCATE)
FEX_ENTRY(fex_heap_reallocate, TRANSLATION_FEX_HEAP_REALLOCATE)
FEX_ENTRY(fex_heap_free, TRANSLATION_FEX_HEAP_FREE)
FEX_ENTRY(fex_protect_code, TRANSLATION_FEX_PROTECT_CODE)
FEX_ENTRY(fex_allocate_engine_view, TRANSLATION_FEX_ALLOCATE_ENGINE_VIEW)

#undef FEX_ENTRY

const unixlib_entry_t wine_nx_fex_unix_funcs[] = {
    wine_bridge_unix_not_supported, wine_bridge_unix_not_supported, wine_bridge_unix_not_supported, wine_bridge_unix_not_supported,
    fex_stats_area, fex_stats_delete, wine_bridge_unix_not_supported,
    fex_query, fex_allocate, fex_release, fex_flush, fex_attach_thread,
    fex_heap_allocate, fex_heap_reallocate, fex_heap_free, fex_protect_code, fex_allocate_engine_view
};

_Static_assert(TRANSLATION_FEX_ABI_VERSION == 3 && TRANSLATION_FEX_ALLOCATE_ENGINE_VIEW == 16 &&
               ENTRY_COUNT(wine_nx_fex_unix_funcs) == 17, "Pinned FEX v3 slot layout");
_Static_assert(sizeof(TranslationFexEngineView) == 32 && offsetof(TranslationFexEngineView, wide) == 24,
               "Pinned FEX engine view arguments");
