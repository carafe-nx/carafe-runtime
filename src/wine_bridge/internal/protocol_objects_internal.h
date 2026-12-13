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
typedef struct WireGetThreadContextRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint32_t context;
    uint32_t flags;
    uint32_t native_flags;
    uint16_t machine;
    uint16_t padding;
} WireGetThreadContextRequest;

typedef struct WireSetThreadContextRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint32_t native_flags;
    uint32_t padding;
} WireSetThreadContextRequest;

typedef struct WireGetThreadContextReply {
    WineBridgeReplyHeader header;
    int32_t self;
    uint32_t handle;
} WireGetThreadContextReply;

typedef struct WireSetThreadContextReply {
    WineBridgeReplyHeader header;
    int32_t self;
    uint32_t padding;
} WireSetThreadContextReply;

enum { WIRE_GET_THREAD_CONTEXT = 105, WIRE_SET_THREAD_CONTEXT = 106, WIRE_MAX_THREAD_CONTEXTS = 2 };

typedef struct WireThreadContext {
    uint32_t machine;
    uint32_t flags;
    uint64_t control[4];
    uint64_t integer[30];
    uint32_t segments[4];
    uint64_t floating_point[65];
    uint64_t debug[15];
    uint8_t extended[512];
    uint64_t execution_space;
    uint64_t ymm[32];
    uint64_t thread_pointer;
} WireThreadContext;

typedef struct WireStoppedContext {
    WireThreadContext *records;
    size_t count;
    bool writable;
    bool changed;
} WireStoppedContext;

#if CARAFE_SWITCH_WINE_FRONTEND
RuntimeStatus carafe_wine_wait_at_checkpoint(WineBridgeConnection *connection, uint32_t *exit_code);
#endif

_Static_assert(sizeof(WireThreadContext) == WIRE_THREAD_CONTEXT_SIZE, "thread context wire size");
_Static_assert(sizeof(WireGetThreadContextRequest) == 32, "get_thread_context request wire size");
_Static_assert(sizeof(WireSetThreadContextRequest) == 24, "set_thread_context request wire size");
_Static_assert(sizeof(WireGetThreadContextReply) == 16, "get_thread_context reply wire size");
_Static_assert(sizeof(WireSetThreadContextReply) == 16, "set_thread_context reply wire size");

__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_get_thread_context(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_set_thread_context(WireFrame *frame);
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
RuntimeStatus wire_object_reference_waitable_handle(WireFrame *frame, const WireHandle *handle, uint32_t access,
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
WineBridgeNtStatus wire_object_open_token(WireFrame *frame);
WineBridgeNtStatus wire_object_local_user_token_sid(WireFrame *frame);
__attribute__((visibility("hidden")))
WineBridgeNtStatus wire_object_allocate_locally_unique_id(WireFrame *frame);

#endif
