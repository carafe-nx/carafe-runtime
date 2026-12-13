#ifndef CARAFE_WINE_PROTOCOL_INTERNAL_H
#define CARAFE_WINE_PROTOCOL_INTERNAL_H

#include "protocol_963_layout.h"
#include "protocol_963_ports.h"
#include "wine_bridge_internal.h"
#include "memory.h"

enum {
    WIRE_SET_REGISTRY_NOTIFICATION = 98,
    WIRE_RENAME_KEY = 99,
    WIRE_SET_ASYNC_DIRECT_RESULT = 135,
    WIRE_SET_WINDOW_OWNER = 145,
    WIRE_UPDATE_WINDOW_ZORDER = 165,
    WIRE_GET_WINDOW_PROPERTIES = 170,
    WIRE_ENUM_WINSTATION = 177,
    WIRE_OPEN_INPUT_DESKTOP = 180,
    WIRE_SET_INPUT_DESKTOP = 181,
    WIRE_GET_CLIPBOARD_FORMATS = 213,
    WIRE_ENUM_CLIPBOARD_FORMATS = 214,
    WIRE_RELEASE_CLIPBOARD = 215,
    WIRE_SET_CLIPBOARD_VIEWER = 217,
    WIRE_ADD_CLIPBOARD_LISTENER = 218,
    WIRE_REMOVE_CLIPBOARD_LISTENER = 219,
    WIRE_INIT_THREAD = 6,
    WIRE_GET_THREAD_TIMES = 15,
    WIRE_SET_THREAD_INFO = 16,
    WIRE_QUEUE_APC = 19,
    WIRE_SET_HANDLE_INFO = 22,
    WIRE_ALLOCATE_RESERVE_OBJECT = 24,
    WIRE_SET_OBJECT_PERMANENCE = 26,
    WIRE_LOCK_FILE = 53,
    WIRE_UNLOCK_FILE = 54,
    WIRE_CREATE_MAPPING = 63,
    WIRE_OPEN_MAPPING = 64,
    WIRE_GET_MAPPING_INFO = 65,
    WIRE_GET_IMAGE_MAP_ADDRESS = 66,
    WIRE_MAP_VIEW = 67,
    WIRE_MAP_IMAGE_VIEW = 68,
    WIRE_MAP_BUILTIN_VIEW = 69,
    WIRE_GET_IMAGE_VIEW_INFO = 70,
    WIRE_UNMAP_VIEW = 71,
    WIRE_GET_MAPPING_COMMITTED_RANGE = 72,
    WIRE_ADD_MAPPING_COMMITTED_RANGE = 73,
    WIRE_IS_SAME_MAPPING = 74,
    WIRE_GET_MAPPING_FILENAME = 75,
    WIRE_CREATE_DIRECTORY = 240,
    WIRE_OPEN_DIRECTORY = 241,
    WIRE_OPEN_COMPLETION = 265,
    WIRE_SET_FD_EOF_INFO = 275,
    WIRE_GET_NEXT_THREAD = 295
};

typedef struct WireFileRangeRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint64_t offset;
    uint64_t count;
} WireFileRangeRequest;

typedef struct WireLockFileRequest {
    WireFileRangeRequest range;
    int32_t shared;
    int32_t wait;
} WireLockFileRequest;

typedef struct WireLockFileReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    int32_t overlapped;
} WireLockFileReply;

typedef struct WireFileEofRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint64_t eof;
} WireFileEofRequest;

typedef struct WireThreadTimesReply {
    WineBridgeReplyHeader header;
    int64_t creation_time;
    int64_t exit_time;
    int32_t unix_pid;
    int32_t unix_tid;
} WireThreadTimesReply;

typedef struct WireQueueApcRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint32_t reserve_handle;
    uint32_t padding;
} WireQueueApcRequest;

typedef struct WireQueueApcReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    int32_t self;
} WireQueueApcReply;

typedef struct WireInitThreadRequest {
    WineBridgeRequestHeader header;
    int32_t unix_tid;
    int32_t reply_fd;
    int32_t wait_fd;
    uint64_t teb;
    uint64_t entry;
} WireInitThreadRequest;
_Static_assert(sizeof(WireInitThreadRequest) == 40, "init_thread_request wire size");

typedef struct WireInitThreadReply {
    WineBridgeReplyHeader header;
    int32_t suspend;
    uint32_t padding;
} WireInitThreadReply;
_Static_assert(sizeof(WireInitThreadReply) == 16, "init_thread_reply wire size");

typedef struct WireSetThreadInfoRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    int32_t priority;
    int32_t base_priority;
    uint64_t affinity;
    uint64_t entry_point;
    uint32_t token;
    int32_t disable_boost;
    uint32_t mask;
    uint32_t padding;
} WireSetThreadInfoRequest;
_Static_assert(sizeof(WireSetThreadInfoRequest) == 56, "set_thread_info_request wire size");

typedef struct WireSetHandleInfoRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint32_t flags;
    uint32_t mask;
} WireSetHandleInfoRequest;

typedef struct WireSetHandleInfoReply {
    WineBridgeReplyHeader header;
    uint32_t old_flags;
    uint32_t padding;
} WireSetHandleInfoReply;

typedef struct WireGetNextThreadRequest {
    WineBridgeRequestHeader header;
    uint32_t process;
    uint32_t last;
    uint32_t access;
    uint32_t attributes;
    uint32_t flags;
} WireGetNextThreadRequest;

typedef struct WireCreateDirectoryRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
} WireCreateDirectoryRequest;

typedef struct WireOpenDirectoryRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
    uint32_t attributes;
    uint32_t rootdir;
} WireOpenDirectoryRequest;

typedef struct WireDirectoryHandleReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    uint32_t padding;
} WireDirectoryHandleReply;

typedef struct WireCreateMappingRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
    uint32_t flags;
    uint32_t file_access;
    uint64_t size;
    uint32_t file_handle;
    uint32_t padding;
} WireCreateMappingRequest;

typedef struct WireOpenMappingRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
    uint32_t attributes;
    uint32_t rootdir;
} WireOpenMappingRequest;

typedef struct WireMappingHandleReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    uint32_t padding;
} WireMappingHandleReply;

typedef struct WireGetMappingInfoRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint32_t access;
    uint32_t padding;
} WireGetMappingInfoRequest;

typedef struct WireGetMappingInfoReply {
    WineBridgeReplyHeader header;
    uint64_t size;
    uint32_t flags;
    uint32_t shared_file;
    uint32_t name_length;
    uint32_t version_length;
    uint32_t total;
    uint32_t padding;
} WireGetMappingInfoReply;

typedef struct WireGetImageMapAddressRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireGetImageMapAddressRequest;

typedef struct WireGetImageMapAddressReply {
    WineBridgeReplyHeader header;
    uint64_t address;
} WireGetImageMapAddressReply;

typedef struct WireMapViewRequest {
    WineBridgeRequestHeader header;
    uint32_t mapping;
    uint32_t access;
    uint32_t padding;
    uint64_t base;
    uint64_t size;
    uint64_t start;
} WireMapViewRequest;

typedef struct WireMapImageViewRequest {
    WineBridgeRequestHeader header;
    uint32_t mapping;
    uint64_t base;
    uint64_t size;
    uint64_t offset;
    uint32_t entry;
    uint16_t machine;
    uint16_t padding;
} WireMapImageViewRequest;

typedef struct WireMappingAddressRequest {
    WineBridgeRequestHeader header;
    uint32_t process;
    uint64_t address;
} WireMappingAddressRequest;

typedef struct WireGetImageViewInfoReply {
    WineBridgeReplyHeader header;
    uint64_t base;
    uint64_t size;
} WireGetImageViewInfoReply;

typedef struct WireMappingRangeRequest {
    WineBridgeRequestHeader header;
    uint32_t padding;
    uint64_t base;
    uint64_t offset;
    uint64_t size;
} WireMappingRangeRequest;

typedef struct WireGetMappingCommittedRangeReply {
    WineBridgeReplyHeader header;
    uint64_t size;
    uint32_t committed;
    uint32_t padding;
} WireGetMappingCommittedRangeReply;

typedef struct WireGetMappingFilenameReply {
    WineBridgeReplyHeader header;
    uint32_t length;
    uint32_t padding;
} WireGetMappingFilenameReply;

typedef union WireMappingRequest {
    WireCreateMappingRequest create;
    WireOpenMappingRequest open;
    WireGetMappingInfoRequest info;
    WireGetImageMapAddressRequest image_address;
    WireMapViewRequest map;
    WireMapImageViewRequest image;
    WireMappingAddressRequest address;
    WireMappingRangeRequest range;
} WireMappingRequest;

typedef union WireMappingReply {
    WireMappingHandleReply handle;
    WireGetMappingInfoReply info;
    WireGetImageMapAddressReply image_address;
    WireGetMappingFilenameReply filename;
    WireGetImageViewInfoReply image_view;
    WireGetMappingCommittedRangeReply committed_range;
} WireMappingReply;

typedef enum WireHandleKind {
    WIRE_HANDLE_NONE,
    WIRE_HANDLE_ANY,
    WIRE_HANDLE_PROCESS,
    WIRE_HANDLE_THREAD,
    WIRE_HANDLE_WAITABLE,
    WIRE_HANDLE_RESERVE,
    WIRE_HANDLE_FILE,
    WIRE_HANDLE_MAPPING,
    WIRE_HANDLE_AFD,
    WIRE_HANDLE_NSI,
    WIRE_HANDLE_DIRECT_ASYNC,
    WIRE_HANDLE_PIPE,
    WIRE_HANDLE_PORT,
    WIRE_HANDLE_KEY,
    WIRE_HANDLE_STATION,
    WIRE_HANDLE_DESKTOP,
    WIRE_HANDLE_OBJECT_DIRECTORY,
    WIRE_HANDLE_TOKEN
} WireHandleKind;

typedef struct WireObjectDirectory WireObjectDirectory;
typedef struct WirePipeWait WirePipeWait;

typedef struct WireHandle {
    ServerHandle native;
    WireHandleKind kind;
    uint32_t access;
    uint32_t options;
    uint32_t identity;
    uint32_t flags;
    bool hid;
    union {
        MemoryMappedSection *mapping;
        WireObjectDirectory *object_directory;
        WirePipeWait *pipe_wait;
    };
} WireHandle;

typedef struct WireSingleArgument {
    WineBridgeRequestHeader header;
    uint32_t value;
} WireSingleArgument;

typedef struct WirePairArguments {
    WineBridgeRequestHeader header;
    uint32_t first, second, padding;
} WirePairArguments;

typedef struct WireSingleResult {
    WineBridgeReplyHeader header;
    uint32_t value, padding;
} WireSingleResult;

typedef struct WirePairResult {
    WineBridgeReplyHeader header;
    uint32_t first, second;
} WirePairResult;

typedef struct WireZorder {
    WineBridgeRequestHeader header;
    uint32_t window;
    WireRectangle rectangle;
} WireZorder;

typedef struct WireOpenInputDesktop {
    WineBridgeRequestHeader header;
    uint32_t flags, access, attributes;
} WireOpenInputDesktop;

typedef struct WireDirectResult {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint64_t information;
    uint32_t status;
    int32_t mark_pending;
} WireDirectResult;

typedef struct WireRegistryNotification {
    WineBridgeRequestHeader header;
    uint32_t key, event, subtree, filter, padding;
} WireRegistryNotification;

typedef struct WireFrame {
    WineBridgeConnection *connection;
    const WineBridgeRequestHeader *header;
    union {
        WireFixedRequest input;
        WireLockFileRequest lock_file;
        WireFileRangeRequest unlock_file;
        WireFileEofRequest file_eof;
        WireQueueApcRequest queue_apc;
        WireSingleArgument argument;
        WirePairArguments arguments;
        WireRegistryNotification notification;
        WireZorder zorder;
        WireOpenInputDesktop open_input_desktop;
        WireDirectResult direct_result;
        WireInitThreadRequest init_thread;
        WireSetThreadInfoRequest set_thread_info;
        WireMappingRequest mapping_input;
        WireSetHandleInfoRequest set_handle_info;
        WireGetNextThreadRequest get_next_thread;
        WireCreateDirectoryRequest create_directory;
        WireOpenDirectoryRequest open_directory;
    };
    union {
        WireFixedReply output;
        WireThreadTimesReply thread_times;
        WireQueueApcReply apc_output;
        WireSingleResult result;
        WirePairResult results;
        WireMappingReply mapping_output;
        WireDirectoryHandleReply directory_output;
        WireSetHandleInfoReply handle_info_output;
    };
    WineBridgeBytes data;
    WineBridgeProtocolReply *reply;
    bool mapping_fd_staged;
} WireFrame;

typedef struct WireAttributes {
    WireObjectAttributes value;
    WineBridgeBytes name;
    WineBridgeBytes remaining;
} WireAttributes;

typedef struct WirePipeWrite {
    struct WirePipeWrite *next;
    AsyncOperationId id;
    size_t size;
    size_t transferred;
    unsigned char data[];
} WirePipeWrite;

WineBridgeNtStatus wine_wire_objects(WireFrame *frame);
WineBridgeNtStatus wine_wire_io(WireFrame *frame);
WineBridgeNtStatus wine_wire_user(WireFrame *frame);
WineBridgeNtStatus wire_set_async_direct_result(WireFrame *frame);
WineBridgeNtStatus wine_wire_mapping(WireFrame *frame);
WineBridgeNtStatus wine_wire_descriptor(WireFrame *frame);
WineBridgeNtStatus wire_io_file_range(WireFrame *frame);
WineBridgeNtStatus wire_io_set_file_eof(WireFrame *frame);
WineBridgeNtStatus wire_io_open_completion(WireFrame *frame);
WineBridgeNtStatus wire_object_get_thread_times(WireFrame *frame);
WineBridgeNtStatus wire_object_queue_apc(WireFrame *frame);
WineBridgeNtStatus wire_object_allocate_reserve(WireFrame *frame);
WineBridgeNtStatus wire_object_set_permanence(WireFrame *frame);
RuntimeStatus wine_bridge_take_client_descriptor(WineBridgeConnection *connection, int source, int *out_descriptor);
RuntimeStatus wine_bridge_stage_thread(WineBridgeConnection *connection, uint32_t thread_id, int request_fd);
RuntimeStatus wine_bridge_init_thread_descriptors(WineBridgeConnection *connection, int reply_fd, int wait_fd);
WineBridgeNtStatus wine_bridge_file_descriptor(WineBridgeConnection *connection, const WireHandle *handle,
                                                uint32_t cookie, WireGetHandleFdReply *reply);
WineBridgeNtStatus wire_status(RuntimeStatus status);
WineBridgeNtStatus wire_call(WireFrame *frame, bool direct, uint32_t opcode, const void *input, size_t input_size,
                             void *output, size_t output_capacity, size_t *out_size);
RuntimeStatus wire_publish(WireFrame *frame, WireHandle handle, bool canonical, uint32_t *out_handle);
RuntimeStatus wire_lookup(WireFrame *frame, uint32_t handle, WireHandleKind kind, WireHandle *out_handle);
RuntimeStatus wire_reference_mapping(WireFrame *frame, uint32_t handle, WireHandle *out_handle);
RuntimeStatus wire_stage_mapping_fd(WireFrame *frame, uint32_t handle, int descriptor);
RuntimeStatus wire_remove(WireFrame *frame, uint32_t handle, WireHandleKind kind, WireHandle *out_handle);
RuntimeStatus wire_handle_flags(WireFrame *frame, uint32_t cookie, uint32_t flags, uint32_t mask, uint32_t *out_flags);
WineBridgeNtStatus wire_duplicate_object_slot(WireFrame *, const WireDuplicateHandleRequest *, uint32_t *out_cookie);
void wire_clear_delete_on_close_locked(WireFrame *, ServerHandle native);
RuntimeStatus wire_attributes(WineBridgeBytes data, WireAttributes *out_attributes);
RuntimeStatus wire_utf16(WineBridgeBytes input, uint16_t **out_name, size_t *out_units);
RuntimeStatus wire_utf8(WineBridgeBytes input, char **out_name);
WineBridgeNtStatus wire_qualify_object_name(WireFrame *frame, uint32_t root, WineBridgeBytes name,
                                           uint16_t **out_name, size_t *out_units);
WineBridgeNtStatus wire_object_directory(WireFrame *frame, bool create, uint32_t root, uint32_t access,
                                           uint32_t attributes, WineBridgeBytes name, uint32_t *out_handle);
WineBridgeNtStatus wire_list_object_directory(WireFrame *);
WineBridgeNtStatus wire_scoped_name(WireFrame *frame, uint32_t root, uint32_t attributes, WineBridgeBytes name,
                                    uint16_t **out_name, size_t *out_units);
RuntimeStatus wire_timeout(int64_t ticks, bool absolute, uint64_t *out_nanoseconds);
RuntimeStatus wire_registration(WireFrame *frame, WireAsyncData data, WireHandleKind kind, AsyncRegistration *out);
RuntimeStatus wire_submit_async(WireFrame *frame, const AsyncRegistration *registration, AsyncSubmission *out);
RuntimeStatus wire_submit_pipe_io(WireFrame *frame, const AsyncRegistration *registration, bool synchronous,
                                   uint32_t *out_wait, AsyncSubmission *out);
WineBridgeNtStatus wire_finish_pipe_wait(WireFrame *frame, uint32_t cookie);
void wire_keep_pipe_write(WireFrame *frame, AsyncOperationId id, WirePipeWrite *write);
WirePipeWrite *wire_take_pipe_write(WireFrame *frame, AsyncOperationId id);
RuntimeStatus wire_deliver_iosb(WireFrame *frame, const AsyncRegistration *registration, AsyncResult result);
WineBridgeNtStatus wire_directory_entry(WireFrame *frame, uint32_t cookie, const uint16_t *mask, size_t length);

static inline uint32_t wire_pid(const WireFrame *frame)
{
    return processes_guest_process_id(frame->connection->process);
}

static inline uint32_t wire_flags_from_attributes(uint32_t attributes)
{
    return attributes & WIRE_OBJ_INHERIT ? WIRE_HANDLE_INHERIT : 0;
}

#endif
