#ifndef CARAFE_PROTOCOL_CODEC_INTERNAL_H
#define CARAFE_PROTOCOL_CODEC_INTERNAL_H

#include "protocol_internal.h"

enum { WIRE_OBJECT_NAME_LIMIT = 65534 };

typedef struct WireDirectoryEntry WireDirectoryEntry;

__attribute__((visibility("hidden")))
void wire_lock_handles(void);
__attribute__((visibility("hidden")))
void wire_unlock_handles(void);
__attribute__((visibility("hidden")))
const WireHandle *wire_lookup_handle_locked(WireFrame *frame, uint32_t cookie);
__attribute__((visibility("hidden")))
RuntimeStatus wire_publish_handle_locked(WireFrame *frame, WireHandle handle, uint32_t *out_cookie);
__attribute__((visibility("hidden")))
void wire_retain_object_directory_locked(WireObjectDirectory *directory);
__attribute__((visibility("hidden")))
void wire_release_object_directory_locked(WireObjectDirectory *directory);
__attribute__((visibility("hidden")))
void wire_expire_mapping_fd(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_load_directory_entry(WireFrame *frame, ServerHandle handle,
                                              WireDirectoryEntry **entry, const uint16_t *mask, size_t length);
__attribute__((visibility("hidden")))
AsyncDeliveryOps wire_async_callbacks(RuntimeContext *runtime, uint32_t process_id, void **out_context);
__attribute__((visibility("hidden")))
WirePipeWrite *wire_take_process_pipe_write(RuntimeContext *runtime, uint32_t process_id, AsyncOperationId id);

#endif
