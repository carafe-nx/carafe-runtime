#include <stdatomic.h>
#include <string.h>

#include "protocol_objects_internal.h"
#include "registry.h"

#define WIRE_CURRENT_PROCESS_TOKEN (UINT32_MAX - UINT32_C(3))
#define WIRE_CURRENT_EFFECTIVE_TOKEN (UINT32_MAX - UINT32_C(5))

enum { WIRE_TOKEN_USER = 1 };

WineBridgeNtStatus wire_object_local_user_token_sid(WireFrame *frame)
{
    const WireGetTokenSidRequest *request = &frame->input.get_token_sid;
    if (frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    if (request->handle != WIRE_CURRENT_PROCESS_TOKEN && request->handle != WIRE_CURRENT_EFFECTIVE_TOKEN)
        return WINE_BRIDGE_STATUS_INVALID_HANDLE;
    if (request->which_sid != WIRE_TOKEN_USER)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    size_t size;
    const uint8_t *sid = registry_local_user_sid(&size);
    frame->output.get_token_sid.sid_length = (uint32_t)size;
    if (frame->reply->capacity < size)
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;
    memcpy(frame->reply->data, sid, size);
    frame->reply->size = size;
    return WINE_BRIDGE_STATUS_SUCCESS;
}

WineBridgeNtStatus wire_object_allocate_locally_unique_id(WireFrame *frame)
{
    static _Atomic uint64_t next_identifier = 1;
    if (frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    uint64_t identifier = atomic_fetch_add_explicit(&next_identifier, 1, memory_order_relaxed);
    frame->output.allocate_luid.low = (uint32_t)identifier;
    frame->output.allocate_luid.high = (int32_t)(identifier >> 32);
    return WINE_BRIDGE_STATUS_SUCCESS;
}
