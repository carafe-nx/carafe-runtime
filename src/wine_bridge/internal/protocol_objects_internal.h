#ifndef CARAFE_PROTOCOL_OBJECTS_INTERNAL_H
#define CARAFE_PROTOCOL_OBJECTS_INTERNAL_H

#include "protocol_internal.h"

__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_close_wire_handle(WireFrame *frame, uint32_t cookie);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_duplicate_wire_handle(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_compare_wire_objects(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_object_directory(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_publish_process_handle(WireFrame *frame, WireHandleKind kind, ServerHandle native,
                                          uint32_t id, uint32_t attributes, uint32_t *out_handle);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_open_process_object(WireFrame *frame, bool thread);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_new_thread(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_init_thread(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_set_thread_info(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_process_operation(WireFrame *frame, uint32_t opcode);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_list_processes(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_thread_handle_info(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_thread_operation(WireFrame *frame, uint32_t opcode, uint32_t cookie);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_get_next_thread(WireFrame *frame);
__attribute__((visibility("hidden")))
RuntimeStatus wire_object_current_sync_thread(WireFrame *frame, SynchronizationThread **out_thread);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_create_waitable(WireFrame *frame, uint32_t opcode, uint32_t access,
                                          SynchronizationCreateRequest request, uint32_t *out_handle);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_open_waitable(WireFrame *frame, uint32_t opcode, uint32_t access,
                                          uint32_t attributes, uint32_t root, uint32_t *out_handle);
__attribute__((visibility("hidden")))
RuntimeStatus wire_object_reference_waitable(WireFrame *frame, uint32_t cookie, uint32_t access,
                                          ServerObject **out_object);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_run_event(WireFrame *frame, ServerObject *object);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_run_mutex(WireFrame *frame, ServerObject *object);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_run_semaphore(WireFrame *frame, ServerObject *object);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_run_timer(WireFrame *frame, ServerObject *object);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_operate_waitable(WireFrame *frame, uint32_t handle, uint32_t access,
                                          WineBridgeNtStatus (*run)(WireFrame *, ServerObject *));
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_select_wait(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_registry_request(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_local_user_token_sid(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_allocate_locally_unique_id(WireFrame *frame);

#endif
