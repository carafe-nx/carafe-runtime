#include "unix_call_abi_internal.h"

#include "winerror.h"
#include "mferror.h"

typedef struct WmaCreateArguments {
    uint64_t input, output, handle;
    uint32_t input_size, output_size;
} WmaCreateArguments;

_Static_assert(offsetof(WmaCreateArguments, handle) == 16 && sizeof(WmaCreateArguments) == 32,
               "Native and WoW64 WMA creation layout");

static NTSTATUS wma_create_unavailable(void *arguments)
{
    WmaCreateArguments *request = arguments;
    if (!request)
        return E_INVALIDARG;
    request->handle = 0;
    return MF_E_TOPO_CODEC_NOT_FOUND;
}

enum {
    MEDIA_SLOT_COUNT = 37,
    WINEDMO_SLOT_COUNT = 9,
    WMA_SLOT_COUNT = 6
};

static NTSTATUS media_create_unavailable(void *arguments)
{
    if (!arguments)
        return STATUS_INVALID_PARAMETER;
    *(uint64_t *)arguments = 0;
    return STATUS_NOT_IMPLEMENTED;
}

#define MEDIA_UNIX_ENTRIES \
    wine_bridge_unix_success, \
    wine_bridge_unix_not_supported, wine_bridge_unix_not_supported, wine_bridge_unix_not_supported, wine_bridge_unix_not_supported, \
    wine_bridge_unix_not_supported, wine_bridge_unix_not_supported, wine_bridge_unix_not_supported, wine_bridge_unix_not_supported, \
    wine_bridge_unix_not_supported, wine_bridge_unix_not_supported, wine_bridge_unix_not_supported, wine_bridge_unix_not_supported, \
    wine_bridge_unix_not_supported, wine_bridge_unix_not_supported, wine_bridge_unix_not_supported, wine_bridge_unix_not_supported, \
    wine_bridge_unix_not_supported, wine_bridge_unix_not_supported, wine_bridge_unix_not_supported, \
    media_create_unavailable, wine_bridge_unix_not_implemented, wine_bridge_unix_not_implemented, wine_bridge_unix_not_implemented, \
    wine_bridge_unix_not_implemented, wine_bridge_unix_not_implemented, wine_bridge_unix_not_implemented, wine_bridge_unix_not_implemented, \
    wine_bridge_unix_not_implemented, wine_bridge_unix_success, \
    wine_bridge_unix_not_supported, wine_bridge_unix_not_supported, wine_bridge_unix_not_supported, wine_bridge_unix_not_supported, \
    wine_bridge_unix_not_supported, wine_bridge_unix_not_supported, wine_bridge_unix_not_supported

const unixlib_entry_t wine_nx_media_unix_funcs[] = { MEDIA_UNIX_ENTRIES };
const unixlib_entry_t wine_nx_media_wow64_unix_funcs[] = { MEDIA_UNIX_ENTRIES };

#undef MEDIA_UNIX_ENTRIES

#define WINEDMO_UNIX_ENTRIES \
    wine_bridge_unix_not_implemented, wine_bridge_unix_not_implemented, wine_bridge_unix_not_implemented, \
    wine_bridge_unix_not_implemented, wine_bridge_unix_not_implemented, wine_bridge_unix_not_implemented, \
    wine_bridge_unix_not_implemented, wine_bridge_unix_not_implemented, wine_bridge_unix_not_implemented

const unixlib_entry_t wine_nx_winedmo_unix_funcs[] = { WINEDMO_UNIX_ENTRIES };
const unixlib_entry_t wine_nx_winedmo_wow64_unix_funcs[] = { WINEDMO_UNIX_ENTRIES };

#undef WINEDMO_UNIX_ENTRIES

const unixlib_entry_t wine_nx_wma_unix_funcs[] = {
    wma_create_unavailable, wine_bridge_unix_not_implemented, wine_bridge_unix_not_implemented,
    wine_bridge_unix_not_implemented, wine_bridge_unix_not_implemented, wine_bridge_unix_not_implemented
};

_Static_assert(ENTRY_COUNT(wine_nx_media_unix_funcs) == MEDIA_SLOT_COUNT &&
               ENTRY_COUNT(wine_nx_media_wow64_unix_funcs) == MEDIA_SLOT_COUNT, "Pinned WineGStreamer slots");
_Static_assert(ENTRY_COUNT(wine_nx_winedmo_unix_funcs) == WINEDMO_SLOT_COUNT &&
               ENTRY_COUNT(wine_nx_winedmo_wow64_unix_funcs) == WINEDMO_SLOT_COUNT, "Pinned WineDMO slots");
_Static_assert(ENTRY_COUNT(wine_nx_wma_unix_funcs) == WMA_SLOT_COUNT, "Pinned WMA slots");
const unsigned int wine_nx_media_unix_count = ENTRY_COUNT(wine_nx_media_unix_funcs);
const unsigned int wine_nx_winedmo_unix_count = ENTRY_COUNT(wine_nx_winedmo_unix_funcs);
const unsigned int wine_nx_wma_unix_count = ENTRY_COUNT(wine_nx_wma_unix_funcs);
