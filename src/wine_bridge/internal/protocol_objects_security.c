#include <stdatomic.h>
#include <string.h>

#include "protocol_objects_internal.h"
#include "registry.h"

#define WIRE_CURRENT_PROCESS_TOKEN (UINT32_MAX - UINT32_C(3))
#define WIRE_CURRENT_EFFECTIVE_TOKEN (UINT32_MAX - UINT32_C(5))

enum {
    WIRE_TOKEN_USER = 1,
    WIRE_OPEN_TOKEN_THREAD = 1
};

#define WIRE_STATUS_TYPE_MISMATCH UINT32_C(0xc0000024)
#define WIRE_STATUS_NO_TOKEN UINT32_C(0xc000007c)

WineBridgeNtStatus wire_object_open_token(WireFrame *frame)
{
    if (frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    const WireOpenTokenRequest *request = &frame->input.open_token;
    WireHandleKind expected = (request->flags & WIRE_OPEN_TOKEN_THREAD) ? WIRE_HANDLE_THREAD : WIRE_HANDLE_PROCESS;
    WireHandle target;
    RuntimeStatus status = wire_lookup(frame, request->handle, expected, &target);
    if (status != RUNTIME_STATUS_OK) {
        WireHandle other;
        if (status == RUNTIME_STATUS_NOT_FOUND &&
            wire_lookup(frame, request->handle, WIRE_HANDLE_ANY, &other) == RUNTIME_STATUS_OK)
            return WIRE_STATUS_TYPE_MISMATCH;
        return wire_status(status);
    }
    if (request->flags & WIRE_OPEN_TOKEN_THREAD)
        return WIRE_STATUS_NO_TOKEN;
    WireHandle token = {
        .kind = WIRE_HANDLE_TOKEN,
        .access = request->access,
        .identity = target.identity ? target.identity : wire_pid(frame),
        .flags = wire_flags_from_attributes(request->attributes)
    };
    return wire_status(wire_publish(frame, token, false, &frame->output.open_token.token));
}

WineBridgeNtStatus wire_object_local_user_token_sid(WireFrame *frame)
{
    const WireGetTokenSidRequest *request = &frame->input.get_token_sid;
    if (frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    if (request->handle != WIRE_CURRENT_PROCESS_TOKEN && request->handle != WIRE_CURRENT_EFFECTIVE_TOKEN) {
        WireHandle token;
        if (wire_lookup(frame, request->handle, WIRE_HANDLE_TOKEN, &token) != RUNTIME_STATUS_OK)
            return WINE_BRIDGE_STATUS_INVALID_HANDLE;
    }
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
