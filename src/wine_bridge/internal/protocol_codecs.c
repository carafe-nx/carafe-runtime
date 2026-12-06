#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "logging.h"
#include "named_pipes.h"
#include "protocol_internal.h"

#if CARAFE_SWITCH_WINE_FRONTEND
#define __WINESRC__
#include <windef.h>
#include <wine/server_protocol.h>
#undef __WINESRC__

#define CHECK_THREAD_WIRE_LAYOUT(operation, request_type, reply_type, opcode) \
    _Static_assert((unsigned)REQ_##operation == (unsigned)(opcode) && \
                   sizeof(struct operation##_request) == sizeof(request_type) && \
                   sizeof(struct operation##_reply) == sizeof(reply_type), #operation " protocol layout")

CHECK_THREAD_WIRE_LAYOUT(new_thread, WireNewThreadRequest, WireNewThreadReply, WIRE_NEW_THREAD);
CHECK_THREAD_WIRE_LAYOUT(init_thread, WireInitThreadRequest, WireInitThreadReply, WIRE_INIT_THREAD);
CHECK_THREAD_WIRE_LAYOUT(terminate_thread, WireTerminateThreadRequest, WireTerminateThreadReply, WIRE_TERMINATE_THREAD);
CHECK_THREAD_WIRE_LAYOUT(get_thread_info, WireGetThreadInfoRequest, WireGetThreadInfoReply, WIRE_GET_THREAD_INFO);
CHECK_THREAD_WIRE_LAYOUT(set_thread_info, WireSetThreadInfoRequest, WineBridgeReplyHeader, WIRE_SET_THREAD_INFO);
CHECK_THREAD_WIRE_LAYOUT(suspend_thread, WireSuspendThreadRequest, WireSuspendThreadReply, WIRE_SUSPEND_THREAD);
CHECK_THREAD_WIRE_LAYOUT(resume_thread, WireResumeThreadRequest, WireResumeThreadReply, WIRE_RESUME_THREAD);
CHECK_THREAD_WIRE_LAYOUT(send_hardware_message, WireSendHardwareMessageRequest, WireSendHardwareMessageReply,
                         WIRE_SEND_HARDWARE_MESSAGE);
CHECK_THREAD_WIRE_LAYOUT(accept_hardware_message, WireAcceptHardwareMessageRequest, WineBridgeReplyHeader,
                         WIRE_ACCEPT_HARDWARE_MESSAGE);
CHECK_THREAD_WIRE_LAYOUT(set_parent, WireSetParentRequest, WireSetParentReply, WIRE_SET_PARENT);
CHECK_THREAD_WIRE_LAYOUT(get_window_parents, WireGetWindowParentsRequest, WireUserHandleListReply, WIRE_GET_WINDOW_PARENTS);
CHECK_THREAD_WIRE_LAYOUT(get_class_windows, WireGetClassWindowsRequest, WireUserHandleListReply, WIRE_GET_CLASS_WINDOWS);
CHECK_THREAD_WIRE_LAYOUT(get_windows_offset, WireGetWindowsOffsetRequest, WireGetWindowsOffsetReply, WIRE_GET_WINDOWS_OFFSET);
CHECK_THREAD_WIRE_LAYOUT(get_window_rectangles, WireGetWindowRectanglesRequest, WireGetWindowRectanglesReply,
                         WIRE_GET_WINDOW_RECTANGLES);
CHECK_THREAD_WIRE_LAYOUT(get_clipboard_info, WireGetClipboardInfoRequest, WireGetClipboardInfoReply, WIRE_GET_CLIPBOARD_INFO);
CHECK_THREAD_WIRE_LAYOUT(get_directory_entries, WireGetDirectoryEntriesRequest, WireGetDirectoryEntriesReply,
                         WIRE_GET_DIRECTORY_ENTRIES);
CHECK_THREAD_WIRE_LAYOUT(set_cursor, WireSetCursorRequest, WireSetCursorReply, WIRE_SET_CURSOR);

#undef CHECK_THREAD_WIRE_LAYOUT

_Static_assert(sizeof(struct context_data) == WIRE_THREAD_CONTEXT_SIZE, "thread context wire size");
_Static_assert(sizeof(struct hardware_msg_data) == sizeof(WireHardwareMessageData), "hardware message data wire size");
#endif

enum {
    WIRE_INLINE_DATA_SIZE = 512,
    WIRE_FIRST_HANDLE = 0x20,
    WIRE_HANDLE_STEP = 4,
    WIRE_INDEX_MASK = 0xffff,
    WIRE_GENERATION_SHIFT = 16,
    WIRE_GENERATION_MAXIMUM = 0x7fff,
    WIRE_GENERATION_RETIRED = WIRE_GENERATION_MAXIMUM + 1,
    WIRE_INITIAL_HANDLE_CAPACITY = 16,
    WIRE_MAXIMUM_HANDLES = (0xffef - WIRE_FIRST_HANDLE) / WIRE_HANDLE_STEP + 1,
    WIRE_OBJECT_NAME_LIMIT = 65534,
    WIRE_TICKS_PER_SECOND = 10000000,
    WIRE_NANOSECONDS_PER_TICK = 100
};

#define WIRE_UNIX_EPOCH_OFFSET_SECONDS UINT64_C(11644473600)

typedef struct WireDirectoryEntry {
    FileSystemDirectoryEntry entry;
    size_t mask_length;
    uint16_t mask[];
} WireDirectoryEntry;

struct WireObjectDirectory {
    WireObjectDirectory *next;
    WireObjectDirectory *parent;
    RuntimeContext *runtime;
    size_t references;
    const uint16_t *path;
    size_t units;
    bool named_objects_root;
};

#define OBJECT_DIRECTORY(path, named_objects_root) {NULL, NULL, NULL, 0, path, sizeof(path) / sizeof(uint16_t) - 1, named_objects_root}

static WireObjectDirectory builtin_object_directories[] = {
    OBJECT_DIRECTORY(u"\\", false),
    OBJECT_DIRECTORY(u"\\??", false),
    OBJECT_DIRECTORY(u"\\DosDevices", false),
    OBJECT_DIRECTORY(u"\\GLOBAL??", false),
    OBJECT_DIRECTORY(u"\\Device", false),
    OBJECT_DIRECTORY(u"\\Device\\NamedPipe", false),
    OBJECT_DIRECTORY(u"\\BaseNamedObjects", true),
    OBJECT_DIRECTORY(u"\\Sessions", false),
    OBJECT_DIRECTORY(u"\\Sessions\\0", false),
    OBJECT_DIRECTORY(u"\\Sessions\\0\\BaseNamedObjects", true),
    OBJECT_DIRECTORY(u"\\Sessions\\1", false),
    OBJECT_DIRECTORY(u"\\Sessions\\1\\BaseNamedObjects", true),
    OBJECT_DIRECTORY(u"\\KnownDlls", false),
    OBJECT_DIRECTORY(u"\\KnownDlls32", false),
    OBJECT_DIRECTORY(u"\\KnownDllsArm32", false),
    OBJECT_DIRECTORY(u"\\KernelObjects", false),
    OBJECT_DIRECTORY(u"\\NLS", false),
};

#undef OBJECT_DIRECTORY

typedef struct WireSlot {
    WireHandle handle;
    WireDirectoryEntry *directory_entry;
    uint16_t generation;
    uint16_t next_free;
} WireSlot;

typedef struct WireStagedMappingFd {
    struct WireStagedMappingFd *next;
    WineBridgeConnection *connection;
    uint32_t handle;
} WireStagedMappingFd;

typedef struct WireProcess {
    struct WireProcess *next;
    RuntimeContext *runtime;
    GuestProcess *process;
    uint32_t process_id;
    WireSlot *slots;
    size_t count;
    size_t capacity;
    uint16_t free_slot;
    AsyncDeliveryOps delivery;
    void *delivery_context;
    WirePipeWrite *pipe_writes;
    WireStagedMappingFd *mapping_descriptors;
} WireProcess;

typedef struct WireLayout {
    size_t request_size;
    size_t reply_size;
    WineBridgeNtStatus (*dispatch)(WireFrame *frame);
} WireLayout;

static const WireLayout wire_layouts[] = {
    [WIRE_NEW_THREAD] = {sizeof(WireNewThreadRequest), sizeof(WireNewThreadReply), wine_wire_objects},
    [WIRE_INIT_THREAD] = {sizeof(WireInitThreadRequest), sizeof(WireInitThreadReply), wine_wire_objects},
    [WIRE_TERMINATE_PROCESS] = {sizeof(WireTerminateProcessRequest), sizeof(WireTerminateProcessReply), wine_wire_objects},
    [WIRE_TERMINATE_THREAD] = {sizeof(WireTerminateThreadRequest), sizeof(WireTerminateThreadReply), wine_wire_objects},
    [WIRE_GET_PROCESS_INFO] = {sizeof(WireGetProcessInfoRequest), sizeof(WireGetProcessInfoReply), wine_wire_objects},
    [WIRE_LIST_PROCESSES] = {sizeof(WireListProcessesRequest), sizeof(WireListProcessesReply), wine_wire_objects},
    [WIRE_GET_PROCESS_DEBUG_INFO] = {sizeof(WireGetProcessInfoRequest), sizeof(WireGetProcessDebugInfoReply),
                                     wine_wire_objects},
    [WIRE_GET_OBJECT_INFO] = {sizeof(WireGetProcessInfoRequest), sizeof(WireGetObjectInfoReply), wine_wire_objects},
    [WIRE_GET_THREAD_INFO] = {sizeof(WireGetThreadInfoRequest), sizeof(WireGetThreadInfoReply), wine_wire_objects},
    [WIRE_SET_THREAD_INFO] = {sizeof(WireSetThreadInfoRequest), sizeof(WineBridgeReplyHeader), wine_wire_objects},
    [WIRE_SUSPEND_THREAD] = {sizeof(WireSuspendThreadRequest), sizeof(WireSuspendThreadReply), wine_wire_objects},
    [WIRE_RESUME_THREAD] = {sizeof(WireResumeThreadRequest), sizeof(WireResumeThreadReply), wine_wire_objects},
    [WIRE_CLOSE_HANDLE] = {sizeof(WireCloseHandleRequest), sizeof(WireCloseHandleReply), wine_wire_objects},
    [WIRE_DUPLICATE_HANDLE] = {sizeof(WireDuplicateHandleRequest), sizeof(WireDuplicateHandleReply),
                               wine_wire_objects},
    [WIRE_COMPARE_OBJECTS] = {sizeof(WireCompareObjectsRequest), sizeof(WineBridgeReplyHeader), wine_wire_objects},
    [WIRE_SET_HANDLE_INFO] = {sizeof(WireSetHandleInfoRequest), sizeof(WireSetHandleInfoReply), wine_wire_objects},
    [WIRE_OPEN_PROCESS] = {sizeof(WireOpenProcessRequest), sizeof(WireOpenProcessReply), wine_wire_objects},
    [WIRE_OPEN_THREAD] = {sizeof(WireOpenThreadRequest), sizeof(WireOpenThreadReply), wine_wire_objects},
    [WIRE_SELECT] = {sizeof(WireSelectRequest), sizeof(WireSelectReply), wine_wire_objects},
    [WIRE_CREATE_EVENT] = {sizeof(WireCreateEventRequest), sizeof(WireCreateEventReply), wine_wire_objects},
    [WIRE_EVENT_OP] = {sizeof(WireEventOpRequest), sizeof(WireEventOpReply), wine_wire_objects},
    [WIRE_QUERY_EVENT] = {sizeof(WireQueryEventRequest), sizeof(WireQueryEventReply), wine_wire_objects},
    [WIRE_OPEN_EVENT] = {sizeof(WireOpenEventRequest), sizeof(WireOpenEventReply), wine_wire_objects},
    [WIRE_CREATE_KEYED_EVENT] = {sizeof(WireCreateKeyedEventRequest), sizeof(WireCreateKeyedEventReply), wine_wire_objects},
    [WIRE_OPEN_KEYED_EVENT] = {sizeof(WireOpenKeyedEventRequest), sizeof(WireOpenKeyedEventReply), wine_wire_objects},
    [WIRE_CREATE_MUTEX] = {sizeof(WireCreateMutexRequest), sizeof(WireCreateMutexReply), wine_wire_objects},
    [WIRE_RELEASE_MUTEX] = {sizeof(WireReleaseMutexRequest), sizeof(WireReleaseMutexReply), wine_wire_objects},
    [WIRE_OPEN_MUTEX] = {sizeof(WireOpenMutexRequest), sizeof(WireOpenMutexReply), wine_wire_objects},
    [WIRE_QUERY_MUTEX] = {sizeof(WireQueryMutexRequest), sizeof(WireQueryMutexReply), wine_wire_objects},
    [WIRE_CREATE_SEMAPHORE] = {sizeof(WireCreateSemaphoreRequest), sizeof(WireCreateSemaphoreReply), wine_wire_objects},
    [WIRE_RELEASE_SEMAPHORE] = {sizeof(WireReleaseSemaphoreRequest), sizeof(WireReleaseSemaphoreReply), wine_wire_objects},
    [WIRE_QUERY_SEMAPHORE] = {sizeof(WireQuerySemaphoreRequest), sizeof(WireQuerySemaphoreReply), wine_wire_objects},
    [WIRE_OPEN_SEMAPHORE] = {sizeof(WireOpenSemaphoreRequest), sizeof(WireOpenSemaphoreReply), wine_wire_objects},
    [WIRE_CREATE_KEY] = {sizeof(WireCreateKeyRequest), sizeof(WireCreateKeyReply), wine_wire_objects},
    [WIRE_OPEN_KEY] = {sizeof(WireOpenKeyRequest), sizeof(WireOpenKeyReply), wine_wire_objects},
    [WIRE_DELETE_KEY] = {sizeof(WireDeleteKeyRequest), sizeof(WireDeleteKeyReply), wine_wire_objects},
    [WIRE_ENUM_KEY] = {sizeof(WireEnumKeyRequest), sizeof(WireEnumKeyReply), wine_wire_objects},
    [WIRE_SET_KEY_VALUE] = {sizeof(WireSetKeyValueRequest), sizeof(WireSetKeyValueReply), wine_wire_objects},
    [WIRE_GET_KEY_VALUE] = {sizeof(WireGetKeyValueRequest), sizeof(WireGetKeyValueReply), wine_wire_objects},
    [WIRE_ENUM_KEY_VALUE] = {sizeof(WireEnumKeyValueRequest), sizeof(WireEnumKeyValueReply), wine_wire_objects},
    [WIRE_DELETE_KEY_VALUE] = {sizeof(WireDeleteKeyValueRequest), sizeof(WireDeleteKeyValueReply), wine_wire_objects},
    [WIRE_GET_TOKEN_SID] = {sizeof(WireGetTokenSidRequest), sizeof(WireGetTokenSidReply), wine_wire_objects},
    [WIRE_ALLOCATE_LOCALLY_UNIQUE_ID] = {sizeof(WireAllocateLuidRequest), sizeof(WireAllocateLuidReply),
                                         wine_wire_objects},
    [WIRE_CREATE_DIRECTORY] = {sizeof(WireCreateDirectoryRequest), sizeof(WireDirectoryHandleReply), wine_wire_objects},
    [WIRE_OPEN_DIRECTORY] = {sizeof(WireOpenDirectoryRequest), sizeof(WireDirectoryHandleReply), wine_wire_objects},
    [WIRE_GET_DIRECTORY_ENTRIES] = {sizeof(WireGetDirectoryEntriesRequest), sizeof(WireGetDirectoryEntriesReply), wine_wire_objects},
    [WIRE_GET_NEXT_THREAD] = {sizeof(WireGetNextThreadRequest), sizeof(WireOpenThreadReply), wine_wire_objects},
    [WIRE_CREATE_TIMER] = {sizeof(WireCreateTimerRequest), sizeof(WireCreateTimerReply), wine_wire_objects},
    [WIRE_OPEN_TIMER] = {sizeof(WireOpenTimerRequest), sizeof(WireOpenTimerReply), wine_wire_objects},
    [WIRE_SET_TIMER] = {sizeof(WireSetTimerRequest), sizeof(WireSetTimerReply), wine_wire_objects},
    [WIRE_CANCEL_TIMER] = {sizeof(WireCancelTimerRequest), sizeof(WireCancelTimerReply), wine_wire_objects},
    [WIRE_GET_TIMER_INFO] = {sizeof(WireGetTimerInfoRequest), sizeof(WireGetTimerInfoReply), wine_wire_objects},
    [WIRE_ADD_ATOM] = {sizeof(WireAtomNameRequest), sizeof(WireAtomHandleReply), wine_wire_user},
    [WIRE_DELETE_ATOM] = {sizeof(WireAtomHandleRequest), sizeof(WineBridgeReplyHeader), wine_wire_user},
    [WIRE_FIND_ATOM] = {sizeof(WireAtomNameRequest), sizeof(WireAtomHandleReply), wine_wire_user},
    [WIRE_GET_ATOM_INFORMATION] = {sizeof(WireAtomHandleRequest), sizeof(WireAtomInformationReply), wine_wire_user},
    [WIRE_ADD_USER_ATOM] = {sizeof(WireAtomNameRequest), sizeof(WireAtomHandleReply), wine_wire_user},
    [WIRE_GET_USER_ATOM_NAME] = {sizeof(WireAtomHandleRequest), sizeof(WireUserAtomNameReply), wine_wire_user},
    [WIRE_CREATE_FILE] = {sizeof(WireCreateFileRequest), sizeof(WireCreateFileReply), wine_wire_io},
    [WIRE_OPEN_FILE_OBJECT] = {sizeof(WireOpenFileObjectRequest), sizeof(WireOpenFileObjectReply), wine_wire_io},
    [WIRE_GET_HANDLE_UNIX_NAME] = {sizeof(WireGetHandleUnixNameRequest), sizeof(WireGetHandleUnixNameReply),
                                  wine_wire_io},
    [WIRE_GET_HANDLE_FD] = {sizeof(WireGetHandleFdRequest), sizeof(WireGetHandleFdReply), wine_wire_descriptor},
    [WIRE_CREATE_MAPPING] = {sizeof(WireCreateMappingRequest), sizeof(WireMappingHandleReply), wine_wire_mapping},
    [WIRE_OPEN_MAPPING] = {sizeof(WireOpenMappingRequest), sizeof(WireMappingHandleReply), wine_wire_mapping},
    [WIRE_GET_MAPPING_INFO] = {sizeof(WireGetMappingInfoRequest), sizeof(WireGetMappingInfoReply), wine_wire_mapping},
    [WIRE_GET_IMAGE_MAP_ADDRESS] = {sizeof(WireGetImageMapAddressRequest), sizeof(WireGetImageMapAddressReply),
                                    wine_wire_mapping},
    [WIRE_MAP_VIEW] = {sizeof(WireMapViewRequest), sizeof(WineBridgeReplyHeader), wine_wire_mapping},
    [WIRE_MAP_IMAGE_VIEW] = {sizeof(WireMapImageViewRequest), sizeof(WineBridgeReplyHeader), wine_wire_mapping},
    [WIRE_MAP_BUILTIN_VIEW] = {sizeof(WireGetImageMapAddressRequest), sizeof(WineBridgeReplyHeader), wine_wire_mapping},
    [WIRE_GET_IMAGE_VIEW_INFO] = {sizeof(WireMappingAddressRequest), sizeof(WireGetImageViewInfoReply),
                                 wine_wire_mapping},
    [WIRE_UNMAP_VIEW] = {sizeof(WireMappingAddressRequest), sizeof(WineBridgeReplyHeader), wine_wire_mapping},
    [WIRE_GET_MAPPING_COMMITTED_RANGE] = {offsetof(WireMappingRangeRequest, size),
                                          sizeof(WireGetMappingCommittedRangeReply), wine_wire_mapping},
    [WIRE_ADD_MAPPING_COMMITTED_RANGE] = {sizeof(WireMappingRangeRequest), sizeof(WineBridgeReplyHeader),
                                          wine_wire_mapping},
    [WIRE_IS_SAME_MAPPING] = {offsetof(WireMappingRangeRequest, size), sizeof(WineBridgeReplyHeader), wine_wire_mapping},
    [WIRE_GET_MAPPING_FILENAME] = {sizeof(WireMappingAddressRequest), sizeof(WireGetMappingFilenameReply),
                                    wine_wire_mapping},
    [WIRE_RECV_SOCKET] = {sizeof(WireRecvSocketRequest), sizeof(WireRecvSocketReply), wine_wire_io},
    [WIRE_SEND_SOCKET] = {sizeof(WireSendSocketRequest), sizeof(WireSendSocketReply), wine_wire_io},
    [WIRE_SOCKET_GET_EVENTS] = {sizeof(WireSocketGetEventsRequest), sizeof(WireSocketGetEventsReply), wine_wire_io},
    [WIRE_REGISTER_ASYNC] = {sizeof(WireRegisterAsyncRequest), sizeof(WireRegisterAsyncReply), wine_wire_io},
    [WIRE_CANCEL_ASYNC] = {sizeof(WireCancelAsyncRequest), sizeof(WireCancelAsyncReply), wine_wire_io},
    [WIRE_READ] = {sizeof(WireReadRequest), sizeof(WireReadReply), wine_wire_io},
    [WIRE_GET_ASYNC_RESULT] = {sizeof(WireGetAsyncResultRequest), sizeof(WineBridgeReplyHeader), wine_wire_io},
    [WIRE_WRITE] = {sizeof(WireWriteRequest), sizeof(WireWriteReply), wine_wire_io},
    [WIRE_IOCTL] = {sizeof(WireIoctlRequest), sizeof(WireIoctlReply), wine_wire_io},
    [WIRE_SET_FD_DISPOSITION] = {sizeof(WireSetFdDispositionRequest), sizeof(WineBridgeReplyHeader), wine_wire_io},
    [WIRE_SET_FD_NAME] = {sizeof(WireSetFdNameRequest), sizeof(WineBridgeReplyHeader), wine_wire_io},
    [WIRE_CREATE_NAMED_PIPE] = {sizeof(WireCreateNamedPipeRequest), sizeof(WireCreateNamedPipeReply), wine_wire_io},
    [WIRE_SET_NAMED_PIPE_INFO] = {sizeof(WireSetNamedPipeInfoRequest), sizeof(WireSetNamedPipeInfoReply), wine_wire_io},
    [WIRE_CREATE_COMPLETION] = {sizeof(WireCreateCompletionRequest), sizeof(WireCreateCompletionReply), wine_wire_io},
    [WIRE_ADD_COMPLETION] = {sizeof(WireAddCompletionRequest), sizeof(WireAddCompletionReply), wine_wire_io},
    [WIRE_REMOVE_COMPLETION] = {sizeof(WireRemoveCompletionRequest), sizeof(WireRemoveCompletionReply), wine_wire_io},
    [WIRE_GET_THREAD_COMPLETION] = {sizeof(WireGetThreadCompletionRequest), sizeof(WireGetThreadCompletionReply),
                                    wine_wire_io},
    [WIRE_QUERY_COMPLETION] = {sizeof(WireQueryCompletionRequest), sizeof(WireQueryCompletionReply), wine_wire_io},
    [WIRE_SET_COMPLETION_INFO] = {sizeof(WireSetCompletionInfoRequest), sizeof(WireSetCompletionInfoReply), wine_wire_io},
    [WIRE_ADD_FD_COMPLETION] = {sizeof(WireAddFdCompletionRequest), sizeof(WireAddFdCompletionReply), wine_wire_io},
    [WIRE_SET_FD_COMPLETION_MODE] = {sizeof(WireSetFdCompletionModeRequest), sizeof(WireSetFdCompletionModeReply), wine_wire_io},
    [WIRE_QUERY_DIRECTORY_FILE] = {sizeof(WireQueryDirectoryFileRequest), sizeof(WireQueryDirectoryFileReply), wine_wire_io},
    [WIRE_GET_MSG_QUEUE_HANDLE] = {sizeof(WireGetMsgQueueHandleRequest), sizeof(WireGetMsgQueueHandleReply), wine_wire_user},
    [WIRE_GET_MSG_QUEUE] = {sizeof(WireGetMsgQueueRequest), sizeof(WireGetMsgQueueReply), wine_wire_user},
    [WIRE_GET_DESKTOP_WINDOW] = {sizeof(WireGetDesktopWindowRequest), sizeof(WireGetDesktopWindowReply), wine_wire_user},
    [WIRE_GET_WINDOW_INFO] = {sizeof(WireGetWindowInfoRequest), sizeof(WireGetWindowInfoReply), wine_wire_user},
    [WIRE_INIT_WINDOW_INFO] = {sizeof(WireInitWindowInfoRequest), sizeof(WireInitWindowInfoReply), wine_wire_user},
    [WIRE_SET_WINDOW_INFO] = {sizeof(WireSetWindowInfoRequest), sizeof(WireSetWindowInfoReply), wine_wire_user},
    [WIRE_SET_USER_OBJECT_INFO] = {sizeof(WireSetUserObjectInfoRequest), sizeof(WireSetUserObjectInfoReply), wine_wire_user},
    [WIRE_GET_THREAD_INPUT] = {sizeof(WireGetThreadInputRequest), sizeof(WireGetThreadInputReply), wine_wire_user},
    [WIRE_CREATE_CLASS] = {sizeof(WireCreateClassRequest), sizeof(WireCreateClassReply), wine_wire_user},
    [WIRE_DESTROY_CLASS] = {sizeof(WireDestroyClassRequest), sizeof(WireDestroyClassReply), wine_wire_user},
    [WIRE_SET_CLASS_INFO] = {sizeof(WireSetClassInfoRequest), sizeof(WireSetClassInfoReply), wine_wire_user},
    [WIRE_GET_CLASS_INFO] = {sizeof(WireGetClassInfoRequest), sizeof(WireGetClassInfoReply), wine_wire_user},
    [WIRE_SET_QUEUE_MASK] = {sizeof(WireSetQueueMaskRequest), sizeof(WireSetQueueMaskReply), wine_wire_user},
    [WIRE_GET_QUEUE_STATUS] = {sizeof(WireGetQueueStatusRequest), sizeof(WireGetQueueStatusReply), wine_wire_user},
    [WIRE_SEND_MESSAGE] = {sizeof(WireSendMessageRequest), sizeof(WireSendMessageReply), wine_wire_user},
    [WIRE_GET_MESSAGE] = {sizeof(WireGetMessageRequest), sizeof(WireGetMessageReply), wine_wire_user},
    [WIRE_POST_QUIT_MESSAGE] = {sizeof(WirePostQuitMessageRequest), sizeof(WirePostQuitMessageReply), wine_wire_user},
    [WIRE_CREATE_WINDOW] = {sizeof(WireCreateWindowRequest), sizeof(WireCreateWindowReply), wine_wire_user},
    [WIRE_DESTROY_WINDOW] = {sizeof(WireDestroyWindowRequest), sizeof(WireDestroyWindowReply), wine_wire_user},
    [WIRE_GET_WINDOWS_AT_POINT] = {sizeof(WireGetWindowsAtPointRequest), sizeof(WireGetWindowsAtPointReply),
                                  wine_wire_user},
    [WIRE_GET_WINDOW_TREE] = {sizeof(WireGetWindowTreeRequest), sizeof(WireGetWindowTreeReply), wine_wire_user},
    [WIRE_GET_WINDOW_LIST] = {sizeof(WireGetWindowListRequest), sizeof(WireGetWindowListReply), wine_wire_user},
    [WIRE_SET_PARENT] = {sizeof(WireSetParentRequest), sizeof(WireSetParentReply), wine_wire_user},
    [WIRE_GET_WINDOW_PARENTS] = {sizeof(WireGetWindowParentsRequest), sizeof(WireUserHandleListReply), wine_wire_user},
    [WIRE_GET_CLASS_WINDOWS] = {sizeof(WireGetClassWindowsRequest), sizeof(WireUserHandleListReply), wine_wire_user},
    [WIRE_GET_WINDOWS_OFFSET] = {sizeof(WireGetWindowsOffsetRequest), sizeof(WireGetWindowsOffsetReply), wine_wire_user},
    [WIRE_GET_WINDOW_RECTANGLES] = {sizeof(WireGetWindowRectanglesRequest), sizeof(WireGetWindowRectanglesReply), wine_wire_user},
    [WIRE_SEND_HARDWARE_MESSAGE] = {sizeof(WireSendHardwareMessageRequest), sizeof(WireSendHardwareMessageReply), wine_wire_user},
    [WIRE_GET_RAWINPUT_BUFFER] = {sizeof(WireGetRawInputBufferRequest), sizeof(WireGetRawInputBufferReply), wine_wire_user},
    [WIRE_UPDATE_RAWINPUT_DEVICES] = {sizeof(WireUpdateRawInputDevicesRequest), sizeof(WineBridgeReplyHeader), wine_wire_user},
    [WIRE_ACCEPT_HARDWARE_MESSAGE] = {sizeof(WireAcceptHardwareMessageRequest), sizeof(WineBridgeReplyHeader), wine_wire_user},
    [WIRE_SET_CURSOR] = {sizeof(WireSetCursorRequest), sizeof(WireSetCursorReply), wine_wire_user},
    [WIRE_SET_CARET_WINDOW] = {sizeof(WireSetCaretWindowRequest), sizeof(WireCaretReply), wine_wire_user},
    [WIRE_SET_CARET_INFO] = {sizeof(WireSetCaretInfoRequest), sizeof(WireCaretReply), wine_wire_user},
    [WIRE_SET_FOREGROUND_WINDOW] = {sizeof(WireSetForegroundWindowRequest), sizeof(WireSetForegroundWindowReply),
                                     wine_wire_user},
    [WIRE_SET_FOCUS_WINDOW] = {sizeof(WireSetInputWindowRequest), sizeof(WireSetInputWindowReply), wine_wire_user},
    [WIRE_SET_ACTIVE_WINDOW] = {sizeof(WireSetInputWindowRequest), sizeof(WireSetInputWindowReply), wine_wire_user},
    [WIRE_SET_CAPTURE_WINDOW] = {sizeof(WireSetCaptureWindowRequest), sizeof(WireSetCaptureWindowReply), wine_wire_user},
    [WIRE_GET_WINDOW_LAYERED_INFO] = {sizeof(WireGetWindowLayeredInfoRequest), sizeof(WireGetWindowLayeredInfoReply),
                                      wine_wire_user},
    [WIRE_SET_WINDOW_LAYERED_INFO] = {sizeof(WireSetWindowLayeredInfoRequest), sizeof(WineBridgeReplyHeader),
                                      wine_wire_user},
    [WIRE_SET_WINDOW_POS] = {sizeof(WireSetWindowPosRequest), sizeof(WireSetWindowPosReply), wine_wire_user},
    [WIRE_GET_VISIBLE_REGION] = {sizeof(WireGetVisibleRegionRequest), sizeof(WireGetVisibleRegionReply), wine_wire_user},
    [WIRE_GET_WINDOW_TEXT] = {sizeof(WireGetWindowTextRequest), sizeof(WireGetWindowTextReply), wine_wire_user},
    [WIRE_SET_WINDOW_TEXT] = {sizeof(WireSetWindowTextRequest), sizeof(WireSetWindowTextReply), wine_wire_user},
    [WIRE_GET_WINDOW_REGION] = {sizeof(WireGetWindowRegionRequest), sizeof(WireGetWindowRegionReply), wine_wire_user},
    [WIRE_SET_WINDOW_REGION] = {sizeof(WireSetWindowRegionRequest), sizeof(WireSetWindowRegionReply), wine_wire_user},
    [WIRE_GET_UPDATE_REGION] = {sizeof(WireGetUpdateRegionRequest), sizeof(WireGetUpdateRegionReply), wine_wire_user},
    [WIRE_REDRAW_WINDOW] = {sizeof(WireRedrawWindowRequest), sizeof(WireRedrawWindowReply), wine_wire_user},
    [WIRE_SET_WINDOW_PROPERTY] = {sizeof(WireSetWindowPropertyRequest), sizeof(WireSetWindowPropertyReply), wine_wire_user},
    [WIRE_REMOVE_WINDOW_PROPERTY] = {sizeof(WireRemoveWindowPropertyRequest), sizeof(WireRemoveWindowPropertyReply), wine_wire_user},
    [WIRE_GET_WINDOW_PROPERTY] = {sizeof(WireGetWindowPropertyRequest), sizeof(WireGetWindowPropertyReply), wine_wire_user},
    [WIRE_CREATE_WINSTATION] = {sizeof(WireCreateWinstationRequest), sizeof(WireCreateWinstationReply), wine_wire_user},
    [WIRE_OPEN_WINSTATION] = {sizeof(WireOpenWinstationRequest), sizeof(WireOpenWinstationReply), wine_wire_user},
    [WIRE_CLOSE_WINSTATION] = {sizeof(WireCloseWinstationRequest), sizeof(WireCloseWinstationReply), wine_wire_user},
    [WIRE_SET_WINSTATION_MONITORS] = {sizeof(WireSetWinstationMonitorsRequest), sizeof(WireSetWinstationMonitorsReply),
                                     wine_wire_user},
    [WIRE_GET_PROCESS_WINSTATION] = {sizeof(WireGetProcessWinstationRequest), sizeof(WireGetProcessWinstationReply), wine_wire_user},
    [WIRE_SET_PROCESS_WINSTATION] = {sizeof(WireSetProcessWinstationRequest), sizeof(WireSetProcessWinstationReply), wine_wire_user},
    [WIRE_CREATE_DESKTOP] = {sizeof(WireCreateDesktopRequest), sizeof(WireCreateDesktopReply), wine_wire_user},
    [WIRE_OPEN_DESKTOP] = {sizeof(WireOpenDesktopRequest), sizeof(WireOpenDesktopReply), wine_wire_user},
    [WIRE_CLOSE_DESKTOP] = {sizeof(WireCloseDesktopRequest), sizeof(WireCloseDesktopReply), wine_wire_user},
    [WIRE_GET_THREAD_DESKTOP] = {sizeof(WireGetThreadDesktopRequest), sizeof(WireGetThreadDesktopReply), wine_wire_user},
    [WIRE_SET_THREAD_DESKTOP] = {sizeof(WireSetThreadDesktopRequest), sizeof(WireSetThreadDesktopReply), wine_wire_user},
    [WIRE_OPEN_CLIPBOARD] = {sizeof(WireOpenClipboardRequest), sizeof(WireOpenClipboardReply), wine_wire_user},
    [WIRE_CLOSE_CLIPBOARD] = {sizeof(WireCloseClipboardRequest), sizeof(WireCloseClipboardReply), wine_wire_user},
    [WIRE_EMPTY_CLIPBOARD] = {sizeof(WireEmptyClipboardRequest), sizeof(WireEmptyClipboardReply), wine_wire_user},
    [WIRE_SET_CLIPBOARD_DATA] = {sizeof(WireSetClipboardDataRequest), sizeof(WireSetClipboardDataReply), wine_wire_user},
    [WIRE_GET_CLIPBOARD_DATA] = {sizeof(WireGetClipboardDataRequest), sizeof(WireGetClipboardDataReply), wine_wire_user},
    [WIRE_GET_CLIPBOARD_INFO] = {sizeof(WireGetClipboardInfoRequest), sizeof(WireGetClipboardInfoReply), wine_wire_user},
    [WIRE_ALLOC_USER_HANDLE] = {sizeof(WireAllocateUserHandleRequest), sizeof(WireAllocateUserHandleReply), wine_wire_user},
    [WIRE_FREE_USER_HANDLE] = {sizeof(WireFreeUserHandleRequest), sizeof(WireFreeUserHandleReply), wine_wire_user},
};

static pthread_mutex_t handle_lock = PTHREAD_MUTEX_INITIALIZER;
static WireProcess *wire_processes;
static WireObjectDirectory *object_directories;
static atomic_size_t staged_mapping_fds;

size_t wine_bridge_protocol_request_size(uint32_t opcode)
{
    return opcode < sizeof(wire_layouts) / sizeof(*wire_layouts) ? wire_layouts[opcode].request_size : 0;
}

static void lock_handles(void)
{
    if (pthread_mutex_lock(&handle_lock) != 0)
        abort();
}

static void unlock_handles(void)
{
    if (pthread_mutex_unlock(&handle_lock) != 0)
        abort();
}

static WireProcess **process_slot(GuestProcess *process)
{
    WireProcess **slot = &wire_processes;
    while (*slot && (*slot)->process != process)
        slot = &(*slot)->next;
    return slot;
}

static void release_object_directory(WireObjectDirectory *directory)
{
    while (directory && directory->runtime && !--directory->references) {
        WireObjectDirectory **slot = &object_directories;
        while (*slot != directory)
            slot = &(*slot)->next;
        *slot = directory->next;
        WireObjectDirectory *parent = directory->parent;
        free(directory);
        directory = parent;
    }
}

static void release_wire_handle(WireHandle *handle)
{
    if (handle->kind == WIRE_HANDLE_MAPPING)
        memory_mapping_release(handle->mapping);
    else if (handle->kind == WIRE_HANDLE_OBJECT_DIRECTORY)
        release_object_directory(handle->object_directory);
}

static void release_wire_process(WireProcess *state)
{
    while (state->pipe_writes) {
        WirePipeWrite *write = state->pipe_writes;
        state->pipe_writes = write->next;
        free(write);
    }
    while (state->mapping_descriptors) {
        WireStagedMappingFd *staged = state->mapping_descriptors;
        state->mapping_descriptors = staged->next;
        atomic_fetch_sub_explicit(&staged_mapping_fds, 1, memory_order_relaxed);
        free(staged);
    }
    for (size_t index = 0; index < state->count; ++index) {
        free(state->slots[index].directory_entry);
        release_wire_handle(&state->slots[index].handle);
    }
    free(state->slots);
    free(state);
}

void wine_bridge_protocol_process_exit(GuestProcess *process)
{
    lock_handles();
    WireProcess **slot = process_slot(process);
    WireProcess *state = *slot;
    if (state)
        *slot = state->next;
    if (state)
        release_wire_process(state);
    unlock_handles();
}

void wine_bridge_protocol_shutdown(RuntimeContext *runtime)
{
    lock_handles();
    WireProcess **slot = &wire_processes;
    while (*slot) {
        WireProcess *state = *slot;
        if (state->runtime == runtime) {
            *slot = state->next;
            release_wire_process(state);
        } else {
            slot = &state->next;
        }
    }
    unlock_handles();
}

static WireProcess *ensure_wire_process(RuntimeContext *runtime, GuestProcess *process)
{
    WireProcess **slot = process_slot(process);
    if (!*slot) {
        *slot = calloc(1, sizeof(**slot));
        if (*slot) {
            (*slot)->runtime = runtime;
            (*slot)->process = process;
            (*slot)->process_id = processes_guest_process_id(process);
        }
    }
    return *slot;
}

RuntimeStatus wine_bridge_protocol_bind_delivery(RuntimeContext *runtime, GuestProcess *process,
                                                 const AsyncDeliveryOps *delivery,
                                                 void *context)
{
    if (!delivery)
        return RUNTIME_STATUS_OK;
    lock_handles();
    WireProcess *state = ensure_wire_process(runtime, process);
    if (state) {
        state->delivery = *delivery;
        state->delivery_context = context;
    }
    unlock_handles();
    return state ? RUNTIME_STATUS_OK : RUNTIME_STATUS_OUT_OF_MEMORY;
}

static uint32_t wire_handle_value(size_t index, const WireSlot *slot)
{
    return ((uint32_t)slot->generation << WIRE_GENERATION_SHIFT) |
           (WIRE_FIRST_HANDLE + (uint32_t)index * WIRE_HANDLE_STEP);
}

static uint32_t find_handle(const WireProcess *state, WireHandleKind kind, ServerHandle native)
{
    for (size_t index = 0; index < state->count; ++index)
        if (state->slots[index].handle.kind == kind && state->slots[index].handle.native == native)
            return wire_handle_value(index, &state->slots[index]);
    return 0;
}

static RuntimeStatus allocate_wire_slot(WireProcess *state, WireHandle handle, uint32_t *out_handle)
{
    size_t index;
    if (state->free_slot) {
        index = state->free_slot - 1;
        state->free_slot = state->slots[index].next_free;
    } else {
        if (state->count == WIRE_MAXIMUM_HANDLES)
            return RUNTIME_STATUS_LIMIT_REACHED;
        if (state->count == state->capacity) {
            size_t capacity = state->capacity ? state->capacity * 2 : WIRE_INITIAL_HANDLE_CAPACITY;
            if (capacity > WIRE_MAXIMUM_HANDLES)
                capacity = WIRE_MAXIMUM_HANDLES;
            WireSlot *slots = realloc(state->slots, capacity * sizeof(*slots));
            if (!slots)
                return RUNTIME_STATUS_OUT_OF_MEMORY;
            state->capacity = capacity;
            state->slots = slots;
        }
        index = state->count++;
        state->slots[index] = (WireSlot){.generation = 1};
    }
    state->slots[index].handle = handle;
    *out_handle = wire_handle_value(index, &state->slots[index]);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wire_publish(WireFrame *frame, WireHandle handle, bool canonical, uint32_t *out_handle)
{
    lock_handles();
    WireProcess *state = ensure_wire_process(frame->connection->runtime, frame->connection->process);
    if (!state) {
        unlock_handles();
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    *out_handle = canonical ? find_handle(state, handle.kind, handle.native) : 0;
    RuntimeStatus status = *out_handle ? RUNTIME_STATUS_OK : allocate_wire_slot(state, handle, out_handle);
    unlock_handles();
    return status;
}

static WireSlot *find_wire_slot(WireProcess *state, uint32_t handle, WireHandleKind kind)
{
    uint32_t low = handle & WIRE_INDEX_MASK;
    if (low < WIRE_FIRST_HANDLE || low % WIRE_HANDLE_STEP)
        return NULL;
    size_t index = (low - WIRE_FIRST_HANDLE) / WIRE_HANDLE_STEP;
    WireSlot *slot = state && index < state->count ? &state->slots[index] : NULL;
    if (!slot || slot->generation != handle >> WIRE_GENERATION_SHIFT || slot->handle.kind == WIRE_HANDLE_NONE ||
        (kind != WIRE_HANDLE_ANY && slot->handle.kind != kind))
        return NULL;
    return slot;
}

static WireSlot *lookup_wire_slot(WireFrame *frame, uint32_t handle, WireHandleKind kind)
{
    return find_wire_slot(*process_slot(frame->connection->process), handle, kind);
}

static bool uses_process_handle(WireHandleKind kind)
{
    return kind == WIRE_HANDLE_PROCESS || kind == WIRE_HANDLE_THREAD || kind == WIRE_HANDLE_WAITABLE;
}

static bool inheritable_wire_kind(WireHandleKind kind)
{
    return uses_process_handle(kind) || kind == WIRE_HANDLE_MAPPING || kind == WIRE_HANDLE_OBJECT_DIRECTORY ||
           kind == WIRE_HANDLE_PIPE;
}

static RuntimeStatus retain_wire_handle(const WireHandle *handle)
{
    if (handle->kind == WIRE_HANDLE_MAPPING)
        return memory_mapping_retain(handle->mapping);
    if (handle->kind == WIRE_HANDLE_OBJECT_DIRECTORY && handle->object_directory->runtime)
        ++handle->object_directory->references;
    return RUNTIME_STATUS_OK;
}

static bool same_wire_handle(const WireHandle *first, const WireHandle *second)
{
    if (first->kind != second->kind || first->native != second->native || first->access != second->access ||
        first->options != second->options || first->flags != second->flags)
        return false;
    if (first->kind == WIRE_HANDLE_MAPPING)
        return first->mapping == second->mapping;
    if (first->kind == WIRE_HANDLE_OBJECT_DIRECTORY)
        return first->object_directory == second->object_directory;
    return true;
}

static RuntimeStatus copy_inherited_wire_handle(const WireProcess *parent, const WireProcess *child,
                                                 const WireHandle *source, WireHandle *destination)
{
    *destination = *source;
    if (source->kind == WIRE_HANDLE_PIPE)
        return named_pipes_inherit(parent->runtime, parent->process, source->native, child->process,
                                   &destination->native);
    return retain_wire_handle(source);
}

static RuntimeStatus stage_inherited_slots(WireProcess *parent, const WireProcess *child, const uint32_t *cookies,
                                            size_t cookie_count, WireSlot *slots, size_t *count, ServerHandle *native,
                                            size_t *native_count)
{
    size_t requested_count = cookies ? cookie_count : parent->count;
    for (size_t cookie_index = 0; cookie_index < requested_count; ++cookie_index) {
        WireSlot *source = cookies ? find_wire_slot(parent, cookies[cookie_index], WIRE_HANDLE_ANY) :
                                    &parent->slots[cookie_index];
        if (!source || !inheritable_wire_kind(source->handle.kind))
            continue;
        if (!cookies && !(source->handle.flags & WIRE_HANDLE_INHERIT))
            continue;
        size_t index = (size_t)(source - parent->slots);
        WireSlot *destination = &slots[index];
        if (destination->handle.kind != WIRE_HANDLE_NONE) {
            if (index >= child->count || child->slots[index].handle.kind == WIRE_HANDLE_NONE)
                continue;
            if (destination->generation != source->generation || !same_wire_handle(&destination->handle, &source->handle))
                return RUNTIME_STATUS_ALREADY_EXISTS;
            continue;
        }
        if (index < child->count && destination->generation > source->generation)
            return RUNTIME_STATUS_ALREADY_EXISTS;
        WireHandle handle;
        RuntimeStatus status = copy_inherited_wire_handle(parent, child, &source->handle, &handle);
        if (status != RUNTIME_STATUS_OK)
            return status;
        *destination = (WireSlot){.handle = handle, .generation = source->generation};
        if (*count <= index)
            *count = index + 1;
        if (uses_process_handle(source->handle.kind))
            native[(*native_count)++] = source->handle.native;
    }
    return RUNTIME_STATUS_OK;
}

static void publish_inherited_slots(WireProcess *child, WireSlot *slots, size_t capacity, size_t count)
{
    uint16_t free_slot = 0;
    for (size_t index = count; index-- > 0;) {
        WireSlot *slot = &slots[index];
        if (!slot->generation)
            slot->generation = 1;
        if (slot->handle.kind == WIRE_HANDLE_NONE && slot->generation != WIRE_GENERATION_RETIRED) {
            slot->next_free = free_slot;
            free_slot = (uint16_t)(index + 1);
        }
    }
    free(child->slots);
    child->slots = slots;
    child->capacity = capacity;
    child->count = count;
    child->free_slot = free_slot;
}

static RuntimeStatus inherit_wire_slots(WireProcess *parent, WireProcess *child, const uint32_t *cookies,
                                         size_t cookie_count)
{
    size_t capacity = parent->count > child->capacity ? parent->count : child->capacity;
    size_t native_capacity = !cookies || parent->count < cookie_count ? parent->count : cookie_count;
    WireSlot *slots = calloc(capacity, sizeof(*slots));
    ServerHandle *native = malloc(native_capacity * sizeof(*native));
    if (!slots || !native) {
        free(native);
        free(slots);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    size_t count = child->count, native_count = 0;
    if (count)
        memcpy(slots, child->slots, count * sizeof(*slots));
    RuntimeStatus status = stage_inherited_slots(parent, child, cookies, cookie_count, slots, &count,
                                                  native, &native_count);
    if (status == RUNTIME_STATUS_OK && native_count) {
        const GuestInheritedHandles handles = {.process_flags = GUEST_PROCESS_INHERIT_HANDLES,
                                                .handles = native, .handle_count = native_count};
        status = processes_guest_process_inherit_handles(parent->runtime, parent->process_id, child->process_id, &handles);
    }
    if (status == RUNTIME_STATUS_OK) {
        publish_inherited_slots(child, slots, capacity, count);
    } else {
        for (size_t index = 0; index < count; ++index) {
            if (index < child->count && child->slots[index].handle.kind != WIRE_HANDLE_NONE)
                continue;
            WireHandle *handle = &slots[index].handle;
            if (handle->kind == WIRE_HANDLE_PIPE &&
                named_pipes_close(child->runtime, child->process, handle->native) != RUNTIME_STATUS_OK)
                (void)logging_write(child->runtime, "wine_bridge: inherited pipe rollback failed");
            release_wire_handle(handle);
        }
        free(slots);
    }
    free(native);
    return status;
}

RuntimeStatus wine_bridge_protocol_inherit_handles(GuestProcess *parent, GuestProcess *child,
                                                   const uint32_t *cookies, size_t cookie_count)
{
    if (!parent || !child || parent == child || (cookie_count && !cookies))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (cookies && !cookie_count)
        return RUNTIME_STATUS_OK;
    lock_handles();
    WireProcess *source = *process_slot(parent);
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (source && source->count) {
        WireProcess *destination = ensure_wire_process(source->runtime, child);
        status = destination && destination->runtime == source->runtime ?
            inherit_wire_slots(source, destination, cookies, cookie_count) :
            destination ? RUNTIME_STATUS_INVALID_ARGUMENT : RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    unlock_handles();
    return status;
}

static uint16_t fold_object_character(uint16_t character, uint32_t attributes)
{
    return (attributes & WIRE_OBJ_CASE_INSENSITIVE) && character >= 'a' && character <= 'z' ?
           (uint16_t)(character - 'a' + 'A') : character;
}

static bool matches_directory(const WireObjectDirectory *directory, const uint16_t *path, size_t units,
                              uint32_t attributes)
{
    if (directory->units != units)
        return false;
    for (size_t index = 0; index < units; ++index)
        if (fold_object_character(path[index], attributes) != fold_object_character(directory->path[index], attributes))
            return false;
    return true;
}

static WireObjectDirectory *find_object_directory(RuntimeContext *runtime, const uint16_t *path, size_t units,
                                                  uint32_t attributes)
{
    for (size_t index = 0; index < sizeof(builtin_object_directories) / sizeof(*builtin_object_directories); ++index)
        if (matches_directory(&builtin_object_directories[index], path, units, attributes))
            return &builtin_object_directories[index];
    for (WireObjectDirectory *directory = object_directories; directory; directory = directory->next)
        if (directory->runtime == runtime && directory->units && matches_directory(directory, path, units, attributes))
            return directory;
    return NULL;
}

static WineBridgeNtStatus root_object_directory(WireFrame *frame, uint32_t cookie, WireObjectDirectory **out_directory)
{
    *out_directory = NULL;
    if (!cookie)
        return WINE_BRIDGE_STATUS_SUCCESS;
    WireSlot *slot = lookup_wire_slot(frame, cookie, WIRE_HANDLE_ANY);
    if (!slot)
        return WINE_BRIDGE_STATUS_INVALID_HANDLE;
    if (slot->handle.kind != WIRE_HANDLE_OBJECT_DIRECTORY)
        return WIRE_STATUS_OBJECT_TYPE_MISMATCH;
    *out_directory = slot->handle.object_directory;
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static bool valid_object_path(const uint16_t *path, size_t units)
{
    for (size_t index = 0; index < units; ++index)
        if (!path[index] || (path[index] == '\\' && index && (index + 1 == units || path[index - 1] == '\\')))
            return false;
    return true;
}

static WineBridgeNtStatus prepend_directory(const WireObjectDirectory *directory, uint16_t **path, size_t *units)
{
    if (!directory->units || *units >= WIRE_OBJECT_NAME_LIMIT / sizeof(**path) - directory->units)
        return WIRE_STATUS_OBJECT_PATH_SYNTAX_BAD;
    const size_t prefix = directory->units + (directory->units > 1);
    uint16_t *qualified = malloc((prefix + *units) * sizeof(*qualified));
    if (!qualified)
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    memcpy(qualified, directory->path, directory->units * sizeof(*qualified));
    qualified[prefix - 1] = '\\';
    memcpy(qualified + prefix, *path, *units * sizeof(*qualified));
    free(*path);
    *path = qualified;
    *units += prefix;
    return WINE_BRIDGE_STATUS_SUCCESS;
}

static size_t object_parent_units(const uint16_t *path, size_t units)
{
    while (units > 1 && path[--units] != '\\')
        ;
    return units ? units : 1;
}

typedef struct WireObjectDirectoryListing {
    WireFrame *frame;
    uint32_t skip, remaining;
    WineBridgeNtStatus status;
} WireObjectDirectoryListing;

static void append_object_directory_entry(WireObjectDirectoryListing *listing, const uint16_t *name,
                                          size_t name_units, const uint16_t *type, size_t type_units)
{
    if (!listing->remaining || listing->status == WIRE_STATUS_MORE_ENTRIES)
        return;
    if (listing->skip) {
        --listing->skip;
        return;
    }
    WireFrame *frame = listing->frame;
    WireGetDirectoryEntriesReply *output = &frame->output.get_directory_entries;
    uint32_t lengths[] = {(uint32_t)(name_units * sizeof(*name)), (uint32_t)(type_units * sizeof(*type))};
    uint32_t string_bytes = lengths[0] + lengths[1];
    enum { ENTRY_ALIGNMENT = 4 };
    size_t entry_size = (sizeof(lengths) + string_bytes + ENTRY_ALIGNMENT - 1) & ~(size_t)(ENTRY_ALIGNMENT - 1);
    output->total_length += string_bytes;
    if (entry_size > frame->reply->capacity - frame->reply->size) {
        listing->status = WIRE_STATUS_MORE_ENTRIES;
        return;
    }
    unsigned char *destination = (unsigned char *)frame->reply->data + frame->reply->size;
    memcpy(destination, lengths, sizeof(lengths));
    memcpy(destination + sizeof(lengths), name, lengths[0]);
    memcpy(destination + sizeof(lengths) + lengths[0], type, lengths[1]);
    memset(destination + sizeof(lengths) + string_bytes, 0, entry_size - sizeof(lengths) - string_bytes);
    frame->reply->size += entry_size;
    ++output->count;
    --listing->remaining;
    listing->status = WINE_BRIDGE_STATUS_SUCCESS;
}

static void append_subdirectory(WireObjectDirectoryListing *listing, const WireObjectDirectory *parent,
                                const WireObjectDirectory *child)
{
    static const uint16_t directory_type[] = u"Directory";
    if (child == parent || child->units <= parent->units ||
        object_parent_units(child->path, child->units) != parent->units ||
        (child->parent != parent && memcmp(parent->path, child->path, parent->units * sizeof(uint16_t))))
        return;
    size_t start = parent->units + (parent->units > 1);
    append_object_directory_entry(listing, child->path + start, child->units - start,
                                  directory_type, sizeof(directory_type) / sizeof(*directory_type) - 1);
}

static void append_dos_devices(WireObjectDirectoryListing *listing, const WireObjectDirectory *directory)
{
    enum { DRIVE_NAME_UNITS = 2 };
    static const uint16_t link_type[] = u"SymbolicLink";
    static const uint16_t drives[][DRIVE_NAME_UNITS] = {{'C', ':'}, {'Z', ':'}};
    static const uint16_t local_devices[] = u"\\??", dos_devices[] = u"\\DosDevices", global_devices[] = u"\\GLOBAL??";
    if (!matches_directory(directory, local_devices, sizeof(local_devices) / sizeof(*local_devices) - 1, 0) &&
        !matches_directory(directory, dos_devices, sizeof(dos_devices) / sizeof(*dos_devices) - 1, 0) &&
        !matches_directory(directory, global_devices, sizeof(global_devices) / sizeof(*global_devices) - 1, 0))
        return;
    for (size_t index = 0; index < sizeof(drives) / sizeof(*drives); ++index)
        append_object_directory_entry(listing, drives[index], DRIVE_NAME_UNITS, link_type,
                                      sizeof(link_type) / sizeof(*link_type) - 1);
}

WineBridgeNtStatus wire_list_object_directory(WireFrame *frame)
{
    enum { DIRECTORY_QUERY = 1 };
    const WireGetDirectoryEntriesRequest *request = &frame->input.get_directory_entries;
    if (frame->data.size)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    lock_handles();
    WireSlot *slot = lookup_wire_slot(frame, request->handle, WIRE_HANDLE_ANY);
    WineBridgeNtStatus status;
    if (!slot) {
        status = WINE_BRIDGE_STATUS_INVALID_HANDLE;
    } else if (slot->handle.kind != WIRE_HANDLE_OBJECT_DIRECTORY) {
        status = WIRE_STATUS_OBJECT_TYPE_MISMATCH;
    } else if (!(slot->handle.access & (DIRECTORY_QUERY | WIRE_GENERIC_READ | WIRE_GENERIC_ALL | WIRE_MAXIMUM_ALLOWED))) {
        status = WINE_BRIDGE_STATUS_ACCESS_DENIED;
    } else {
        const WireObjectDirectory *parent = slot->handle.object_directory;
        WireObjectDirectoryListing listing = {frame, request->index, request->max_count, WIRE_STATUS_NO_MORE_ENTRIES};
        if (parent->units) {
            append_dos_devices(&listing, parent);
            for (size_t index = 0; index < sizeof(builtin_object_directories) / sizeof(*builtin_object_directories); ++index)
                append_subdirectory(&listing, parent, &builtin_object_directories[index]);
            for (const WireObjectDirectory *child = object_directories; child; child = child->next)
                if (child->parent == parent && child->runtime == frame->connection->runtime)
                    append_subdirectory(&listing, parent, child);
        }
        status = listing.status;
    }
    unlock_handles();
    return status;
}

static WineBridgeNtStatus publish_directory(WireFrame *frame, WireObjectDirectory *directory, uint32_t access,
                                            uint32_t attributes, uint32_t *out_handle)
{
    WireProcess *state = ensure_wire_process(frame->connection->runtime, frame->connection->process);
    if (!state)
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    WireHandle handle = {.kind = WIRE_HANDLE_OBJECT_DIRECTORY, .access = access,
                         .flags = wire_flags_from_attributes(attributes),
                         .object_directory = directory};
    RuntimeStatus status = allocate_wire_slot(state, handle, out_handle);
    if (status == RUNTIME_STATUS_OK && directory->runtime)
        ++directory->references;
    return wire_status(status);
}

static WineBridgeNtStatus create_object_directory(WireFrame *frame, WireObjectDirectory *parent,
                                                  const uint16_t *path, size_t units, uint32_t access,
                                                  uint32_t attributes, uint32_t *out_handle)
{
    WireObjectDirectory *directory = malloc(sizeof(*directory) + units * sizeof(*path));
    if (!directory)
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    uint16_t *stored_path = (uint16_t *)(directory + 1);
    if (units)
        memcpy(stored_path, path, units * sizeof(*path));
    *directory = (WireObjectDirectory){.next = object_directories, .parent = parent, .path = stored_path,
                                       .units = units, .runtime = frame->connection->runtime};
    WineBridgeNtStatus status = publish_directory(frame, directory, access, attributes, out_handle);
    if (status != WINE_BRIDGE_STATUS_SUCCESS) {
        free(directory);
        return status;
    }
    object_directories = directory;
    if (parent && parent->runtime)
        ++parent->references;
    return status;
}

static WineBridgeNtStatus resolve_object_directory(WireFrame *frame, bool create, WireObjectDirectory *root,
                                                   uint16_t **path, size_t *units, uint32_t access,
                                                   uint32_t attributes, uint32_t *out_handle)
{
    if (!*units) {
        if (create && !root)
            return create_object_directory(frame, NULL, NULL, 0, access, attributes, out_handle);
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    }
    if (!valid_object_path(*path, *units) || (((*path)[0] == '\\') == (root != NULL)))
        return WIRE_STATUS_OBJECT_PATH_SYNTAX_BAD;
    WineBridgeNtStatus status = root ? prepend_directory(root, path, units) : WINE_BRIDGE_STATUS_SUCCESS;
    if (status != WINE_BRIDGE_STATUS_SUCCESS)
        return status;
    RuntimeContext *runtime = frame->connection->runtime;
    WireObjectDirectory *directory = find_object_directory(runtime, *path, *units, attributes);
    if (directory) {
        if (create && !(attributes & WIRE_OBJ_OPENIF))
            return WINE_BRIDGE_STATUS_NAME_COLLISION;
        status = publish_directory(frame, directory, access, attributes, out_handle);
        return create && status == WINE_BRIDGE_STATUS_SUCCESS ? WIRE_STATUS_OBJECT_NAME_EXISTS : status;
    }
    WireObjectDirectory *parent = find_object_directory(runtime, *path, object_parent_units(*path, *units), attributes);
    if (!parent)
        return WIRE_STATUS_OBJECT_PATH_NOT_FOUND;
    if (!create)
        return WIRE_STATUS_OBJECT_NAME_NOT_FOUND;
    return create_object_directory(frame, parent, *path, *units, access, attributes, out_handle);
}

WineBridgeNtStatus wire_object_directory(WireFrame *frame, bool create, uint32_t root, uint32_t access,
                                         uint32_t attributes, WineBridgeBytes name, uint32_t *out_handle)
{
    if (name.size >= WIRE_OBJECT_NAME_LIMIT)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    uint16_t *path;
    size_t units;
    RuntimeStatus parsed = wire_utf16(name, &path, &units);
    if (parsed != RUNTIME_STATUS_OK)
        return wire_status(parsed);
    lock_handles();
    WireObjectDirectory *root_directory;
    WineBridgeNtStatus status = root_object_directory(frame, root, &root_directory);
    if (status == WINE_BRIDGE_STATUS_SUCCESS)
        status = resolve_object_directory(frame, create, root_directory, &path, &units, access, attributes, out_handle);
    unlock_handles();
    free(path);
    return status;
}

WineBridgeNtStatus wire_scoped_name(WireFrame *frame, uint32_t root, uint32_t attributes, WineBridgeBytes name,
                                    uint16_t **out_name, size_t *out_units)
{
    if (name.size >= WIRE_OBJECT_NAME_LIMIT)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    RuntimeStatus parsed = wire_utf16(name, out_name, out_units);
    if (parsed != RUNTIME_STATUS_OK)
        return wire_status(parsed);
    lock_handles();
    WireObjectDirectory *directory;
    WineBridgeNtStatus status = root_object_directory(frame, root, &directory);
    uint16_t *path = *out_name;
    size_t units = *out_units;
    if (status == WINE_BRIDGE_STATUS_SUCCESS && directory) {
        if (!units || path[0] == '\\' || !valid_object_path(path, units))
            status = WIRE_STATUS_OBJECT_PATH_SYNTAX_BAD;
        else
            status = prepend_directory(directory, out_name, out_units);
    }
    path = *out_name;
    units = *out_units;
    if (status == WINE_BRIDGE_STATUS_SUCCESS && units > 1 && path[0] == '\\') {
        size_t parent_units = object_parent_units(path, units);
        directory = find_object_directory(frame->connection->runtime, path, parent_units, attributes);
        if (!directory) {
            status = WIRE_STATUS_OBJECT_PATH_NOT_FOUND;
        } else if (directory->named_objects_root) {
            *out_units -= parent_units + 1;
            memmove(path, path + parent_units + 1, *out_units * sizeof(*path));
        }
    }
    unlock_handles();
    if (status != WINE_BRIDGE_STATUS_SUCCESS) {
        free(*out_name);
        *out_name = NULL;
        *out_units = 0;
    }
    return status;
}

WineBridgeNtStatus wire_qualify_object_name(WireFrame *frame, uint32_t root, WineBridgeBytes name,
                                           uint16_t **out_name, size_t *out_units)
{
    if (name.size >= WIRE_OBJECT_NAME_LIMIT)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    RuntimeStatus parsed = wire_utf16(name, out_name, out_units);
    if (parsed != RUNTIME_STATUS_OK)
        return wire_status(parsed);
    lock_handles();
    WireObjectDirectory *directory;
    WineBridgeNtStatus status = root_object_directory(frame, root, &directory);
    if (status == WINE_BRIDGE_STATUS_SUCCESS && directory) {
        if (!*out_units || (*out_name)[0] == '\\' || !valid_object_path(*out_name, *out_units))
            status = WIRE_STATUS_OBJECT_PATH_SYNTAX_BAD;
        else
            status = prepend_directory(directory, out_name, out_units);
    }
    unlock_handles();
    if (status != WINE_BRIDGE_STATUS_SUCCESS) {
        free(*out_name);
        *out_name = NULL;
        *out_units = 0;
    }
    return status;
}

static RuntimeStatus resolve_wire_slot(WireFrame *frame, uint32_t handle, WireHandleKind kind,
                                       WireHandle *out_handle, bool remove)
{
    lock_handles();
    WireSlot *slot = lookup_wire_slot(frame, handle, kind);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (slot && remove && (slot->handle.flags & WIRE_HANDLE_PROTECT_FROM_CLOSE)) {
        status = RUNTIME_STATUS_PERMISSION_DENIED;
    } else if (slot) {
        *out_handle = slot->handle;
        status = RUNTIME_STATUS_OK;
        if (remove) {
            WireProcess *state = *process_slot(frame->connection->process);
            free(slot->directory_entry);
            slot->directory_entry = NULL;
            release_wire_handle(&slot->handle);
            out_handle->mapping = NULL;
            slot->handle = (WireHandle){0};
            if (slot->generation < WIRE_GENERATION_MAXIMUM) {
                ++slot->generation;
                slot->next_free = state->free_slot;
                state->free_slot = (uint16_t)(slot - state->slots + 1);
            } else {
                slot->generation = WIRE_GENERATION_RETIRED;
            }
        }
    }
    unlock_handles();
    return status;
}

RuntimeStatus wire_handle_flags(WireFrame *frame, uint32_t cookie, uint32_t flags, uint32_t mask, uint32_t *out_flags)
{
    const uint32_t supported = WIRE_HANDLE_INHERIT | WIRE_HANDLE_PROTECT_FROM_CLOSE;
    if (mask & ~supported)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    lock_handles();
    WireSlot *slot = lookup_wire_slot(frame, cookie, WIRE_HANDLE_ANY);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (slot) {
        uint32_t previous = slot->handle.flags;
        uint32_t updated = (previous & ~mask) | (flags & mask);
        status = RUNTIME_STATUS_OK;
        if (((previous ^ updated) & WIRE_HANDLE_INHERIT) && uses_process_handle(slot->handle.kind))
            status = processes_handle_set_inheritable(frame->connection->runtime, wire_pid(frame), slot->handle.native,
                                                      (updated & WIRE_HANDLE_INHERIT) != 0);
        if (status == RUNTIME_STATUS_OK) {
            *out_flags = previous;
            slot->handle.flags = updated;
        }
    }
    unlock_handles();
    return status;
}

RuntimeStatus wire_reference_mapping(WireFrame *frame, uint32_t handle, WireHandle *out_handle)
{
    lock_handles();
    WireSlot *slot = lookup_wire_slot(frame, handle, WIRE_HANDLE_MAPPING);
    RuntimeStatus status = slot ? memory_mapping_retain(slot->handle.mapping) : RUNTIME_STATUS_NOT_FOUND;
    if (status == RUNTIME_STATUS_OK)
        *out_handle = slot->handle;
    unlock_handles();
    return status;
}

RuntimeStatus wire_stage_mapping_fd(WireFrame *frame, uint32_t handle, int descriptor)
{
    WireStagedMappingFd *staged = malloc(sizeof(*staged));
    if (!staged)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    lock_handles();
    WireProcess *state = *process_slot(frame->connection->process);
    RuntimeStatus status = !state ? RUNTIME_STATUS_NOT_FOUND :
        wine_bridge_server_queue_fd(frame->connection, descriptor, handle);
    if (status == RUNTIME_STATUS_OK) {
        *staged = (WireStagedMappingFd){state->mapping_descriptors, frame->connection, handle};
        state->mapping_descriptors = staged;
        atomic_fetch_add_explicit(&staged_mapping_fds, 1, memory_order_relaxed);
    } else {
        free(staged);
    }
    unlock_handles();
    return status;
}

static void expire_mapping_fd(WireFrame *frame)
{
    if (!atomic_load_explicit(&staged_mapping_fds, memory_order_relaxed))
        return;
    lock_handles();
    WireProcess *state = *process_slot(frame->connection->process);
    if (state) {
        WireStagedMappingFd **slot = &state->mapping_descriptors;
        while (*slot && (*slot)->connection != frame->connection)
            slot = &(*slot)->next;
        if (*slot) {
            WireStagedMappingFd *staged = *slot;
            *slot = staged->next;
            atomic_fetch_sub_explicit(&staged_mapping_fds, 1, memory_order_relaxed);
            frame->mapping_fd_staged = frame->header->opcode == WIRE_GET_HANDLE_FD &&
                frame->input.get_handle_fd.handle == staged->handle;
            if (!frame->mapping_fd_staged) {
                int descriptor;
                RuntimeStatus status = wine_bridge_take_fd(frame->connection, staged->handle, &descriptor);
                if (status == RUNTIME_STATUS_OK && close(descriptor))
                    (void)logging_write(state->runtime, "wine_bridge: failed to close staged mapping descriptor");
            }
            free(staged);
        }
    }
    unlock_handles();
}

static WineBridgeNtStatus encode_directory_entry(WireFrame *frame, const FileSystemDirectoryEntry *entry)
{
    uint32_t name_size = entry->name_length * sizeof(*entry->name);
    size_t size = (sizeof(name_size) + name_size + 3u) & ~(size_t)3u;
    frame->output.query_directory_file.total_len = name_size;
    if (size > frame->reply->capacity)
        return WIRE_STATUS_INFO_LENGTH_MISMATCH;
    memset(frame->reply->data, 0, size);
    memcpy(frame->reply->data, &name_size, sizeof(name_size));
    memcpy((uint8_t *)frame->reply->data + sizeof(name_size), entry->name, name_size);
    frame->reply->size = size;
    return FILE_SYSTEM_SUCCESS;
}

static WineBridgeNtStatus load_directory_entry(WireFrame *frame, WireSlot *slot,
                                                const uint16_t *mask, size_t length)
{
    bool restart = frame->input.query_directory_file.restart_scan != 0;
    WireDirectoryEntry *staged = slot->directory_entry;
    if (staged && (restart || (length && (length != staged->mask_length ||
        memcmp(staged->mask, mask, length * sizeof(*mask)))))) {
        free(slot->directory_entry);
        slot->directory_entry = NULL;
    }
    if (slot->directory_entry) {
        WineBridgeNtStatus status = encode_directory_entry(frame, &slot->directory_entry->entry);
        if (status == FILE_SYSTEM_SUCCESS) {
            free(slot->directory_entry);
            slot->directory_entry = NULL;
        }
        return status;
    }
    FileSystemDirectoryEntry local;
    bool may_stage = frame->reply->capacity < sizeof(uint32_t) + sizeof(local.name);
    staged = may_stage ? malloc(sizeof(*staged) + length * sizeof(*mask)) : NULL;
    if (may_stage && !staged)
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    FileSystemDirectoryEntry *entry = staged ? &staged->entry : &local;
    FileSystemRequest request = {.handle = slot->handle.native,
        .arguments.enumerate = {.mask = mask, .mask_length = length, .entries = entry, .capacity = 1, .restart = restart}
    };
    FileSystemReply reply;
    WineBridgeNtStatus status = file_system_execute(frame->connection->runtime, frame->connection->process,
                                                     FILE_SYSTEM_OP_ENUMERATE, &request, &reply);
    if (status == FILE_SYSTEM_SUCCESS) {
        if (reply.io.information != 1 || entry->name_length > FILE_SYSTEM_NAME_CAPACITY)
            status = WINE_BRIDGE_STATUS_UNSUCCESSFUL;
        else
            status = encode_directory_entry(frame, entry);
    }
    if (may_stage) {
        if (status == WIRE_STATUS_INFO_LENGTH_MISMATCH) {
            staged->mask_length = length;
            if (length)
                memcpy(staged->mask, mask, length * sizeof(*mask));
            slot->directory_entry = staged;
        } else {
            free(staged);
        }
    }
    return status;
}

WineBridgeNtStatus wire_directory_entry(WireFrame *frame, uint32_t cookie, const uint16_t *mask, size_t length)
{
    if (length >= FILE_SYSTEM_NAME_CAPACITY)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    lock_handles();
    WireSlot *slot = lookup_wire_slot(frame, cookie, WIRE_HANDLE_FILE);
    WineBridgeNtStatus status = slot ? load_directory_entry(frame, slot, mask, length) :
                                       WINE_BRIDGE_STATUS_INVALID_HANDLE;
    unlock_handles();
    return status;
}

RuntimeStatus wire_lookup(WireFrame *frame, uint32_t handle, WireHandleKind kind, WireHandle *out_handle)
{
    if (handle == WIRE_CURRENT_PROCESS && kind == WIRE_HANDLE_PROCESS) {
        *out_handle = (WireHandle){.native = GUEST_CURRENT_PROCESS_HANDLE, .kind = kind};
        return RUNTIME_STATUS_OK;
    }
    if (handle == WIRE_CURRENT_THREAD && kind == WIRE_HANDLE_THREAD) {
        *out_handle = (WireHandle){.native = GUEST_CURRENT_THREAD_HANDLE, .kind = kind};
        return RUNTIME_STATUS_OK;
    }
    return resolve_wire_slot(frame, handle, kind, out_handle, false);
}

RuntimeStatus wire_remove(WireFrame *frame, uint32_t handle, WireHandleKind kind, WireHandle *out_handle)
{
    return resolve_wire_slot(frame, handle, kind, out_handle, true);
}

RuntimeStatus wire_attributes(WineBridgeBytes data, WireAttributes *out_attributes)
{
    *out_attributes = (WireAttributes){0};
    if (!data.size)
        return RUNTIME_STATUS_OK;
    if (data.size < sizeof(WireObjectAttributes))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WireObjectAttributes *attributes = &out_attributes->value;
    memcpy(attributes, data.data, sizeof(*attributes));
    size_t remaining = data.size - sizeof(*attributes);
    if (attributes->name_len >= WIRE_OBJECT_NAME_LIMIT || (attributes->name_len & 1u) ||
        attributes->sd_len > remaining || attributes->name_len > remaining - attributes->sd_len)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    const unsigned char *name = (const unsigned char *)data.data + sizeof(*attributes) + attributes->sd_len;
    out_attributes->name = (WineBridgeBytes){name, attributes->name_len};
    size_t trailing = remaining - attributes->sd_len - attributes->name_len;
    size_t padding = (4u - ((attributes->name_len + attributes->sd_len) & 3u)) & 3u;
    if (trailing > padding)
        out_attributes->remaining = (WineBridgeBytes){name + attributes->name_len + padding, trailing - padding};
    else if (trailing && trailing != padding)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wire_utf16(WineBridgeBytes input, uint16_t **out_name, size_t *out_units)
{
    *out_name = NULL;
    *out_units = 0;
    if (input.size % sizeof(uint16_t))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (!input.size)
        return RUNTIME_STATUS_OK;
    uint16_t *name = malloc(input.size);
    if (!name)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    memcpy(name, input.data, input.size);
    *out_name = name;
    *out_units = input.size / sizeof(uint16_t);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus next_codepoint(const uint8_t **cursor, size_t *remaining, uint32_t *codepoint)
{
    enum {
        HIGH_SURROGATE = 0xd800,
        LOW_SURROGATE = 0xdc00,
        SURROGATE_END = 0xe000,
        SUPPLEMENTARY_START = 0x10000,
        SURROGATE_SHIFT = 10
    };
    uint16_t character;
    memcpy(&character, *cursor, sizeof(character));
    *cursor += sizeof(character);
    *remaining -= sizeof(character);
    *codepoint = character;
    if (character >= HIGH_SURROGATE && character < LOW_SURROGATE && *remaining) {
        uint16_t trail;
        memcpy(&trail, *cursor, sizeof(trail));
        if (trail >= LOW_SURROGATE && trail < SURROGATE_END) {
            *cursor += sizeof(trail);
            *remaining -= sizeof(trail);
            *codepoint = SUPPLEMENTARY_START + ((character - HIGH_SURROGATE) << SURROGATE_SHIFT) +
                         (trail - LOW_SURROGATE);
            return RUNTIME_STATUS_OK;
        }
    }
    return !character || (character >= HIGH_SURROGATE && character < SURROGATE_END) ?
           RUNTIME_STATUS_INVALID_ARGUMENT : RUNTIME_STATUS_OK;
}

static size_t encode_utf8(char *output, uint32_t codepoint)
{
    enum { UTF8_PAYLOAD_MASK = 0x3f, UTF8_CONTINUATION = 0x80, UTF8_PAYLOAD_BITS = 6 };
    size_t length = codepoint < 0x80 ? 1 : codepoint < 0x800 ? 2 : codepoint < 0x10000 ? 3 : 4;
    for (size_t index = length; index > 1; --index) {
        output[index - 1] = (char)(UTF8_CONTINUATION | (codepoint & UTF8_PAYLOAD_MASK));
        codepoint >>= UTF8_PAYLOAD_BITS;
    }
    static const uint8_t prefixes[] = {0, 0, 0xc0, 0xe0, 0xf0};
    output[0] = (char)(prefixes[length] | codepoint);
    return length;
}

RuntimeStatus wire_utf8(WineBridgeBytes input, char **out_name)
{
    *out_name = NULL;
    if (input.size % sizeof(uint16_t))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (!input.size)
        return RUNTIME_STATUS_OK;
    size_t units = input.size / sizeof(uint16_t);
    if (units > (SIZE_MAX - 1) / 3)
        return RUNTIME_STATUS_LIMIT_REACHED;
    char *name = malloc(units * 3 + 1);
    if (!name)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    const uint8_t *cursor = input.data;
    size_t remaining = input.size;
    size_t written = 0;
    while (remaining) {
        uint32_t codepoint;
        RuntimeStatus status = next_codepoint(&cursor, &remaining, &codepoint);
        if (status != RUNTIME_STATUS_OK) {
            free(name);
            return status;
        }
        written += encode_utf8(name + written, codepoint);
    }
    name[written] = 0;
    *out_name = name;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wire_timeout(int64_t ticks, bool absolute, uint64_t *out_nanoseconds)
{
    if (ticks == WIRE_INFINITE) {
        *out_nanoseconds = UINT64_MAX;
        return RUNTIME_STATUS_OK;
    }
    uint64_t remaining = 0;
    if (!absolute && ticks <= 0) {
        remaining = UINT64_C(0) - (uint64_t)ticks;
    } else if (ticks < 0) {
#ifdef CARAFE_SWITCH_WINE_FRONTEND
        extern unsigned long long horizon_interrupt_time(void);
        uint64_t now = horizon_interrupt_time();
#else
        struct timespec monotonic;
        if (clock_gettime(CLOCK_MONOTONIC, &monotonic))
            return RUNTIME_STATUS_IO_ERROR;
        uint64_t now = (uint64_t)monotonic.tv_sec * WIRE_TICKS_PER_SECOND +
                       (uint64_t)monotonic.tv_nsec / WIRE_NANOSECONDS_PER_TICK;
#endif
        uint64_t deadline = UINT64_C(0) - (uint64_t)ticks;
        remaining = deadline > now ? deadline - now : 0;
    } else if (ticks > 0) {
        struct timespec realtime;
        if (clock_gettime(CLOCK_REALTIME, &realtime))
            return RUNTIME_STATUS_IO_ERROR;
        uint64_t now = ((uint64_t)realtime.tv_sec + WIRE_UNIX_EPOCH_OFFSET_SECONDS) * WIRE_TICKS_PER_SECOND +
                       (uint64_t)realtime.tv_nsec / WIRE_NANOSECONDS_PER_TICK;
        remaining = (uint64_t)ticks > now ? (uint64_t)ticks - now : 0;
    }
    *out_nanoseconds = remaining > (UINT64_MAX - 1) / WIRE_NANOSECONDS_PER_TICK ? UINT64_MAX - 1 :
                       remaining * WIRE_NANOSECONDS_PER_TICK;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wire_registration(WireFrame *frame, WireAsyncData data, WireHandleKind kind, AsyncRegistration *out)
{
    WireHandle handle;
    RuntimeStatus status = wire_lookup(frame, data.handle, kind, &handle);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (handle.kind != WIRE_HANDLE_FILE && handle.kind != WIRE_HANDLE_PIPE &&
        handle.kind != WIRE_HANDLE_AFD && handle.kind != WIRE_HANDLE_NSI)
        return RUNTIME_STATUS_NOT_FOUND;
    WireHandle event = {0};
    if (data.event) {
        status = wire_lookup(frame, data.event, WIRE_HANDLE_WAITABLE, &event);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    *out = (AsyncRegistration){
        .handle = handle.native, .event = event.native, .iosb = data.iosb, .user = data.user,
        .apc = data.apc, .apc_context = data.apc_context, .thread_id = frame->connection->thread_id
    };
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wire_deliver_iosb(WireFrame *frame, const AsyncRegistration *registration, AsyncResult result)
{
    if (!registration->iosb)
        return RUNTIME_STATUS_OK;
    lock_handles();
    WireProcess *state = *process_slot(frame->connection->process);
    void (*write_iosb)(void *, const AsyncOperation *, const AsyncResult *) = state ? state->delivery.write_iosb : NULL;
    void *context = state ? state->delivery_context : NULL;
    unlock_handles();
    if (!write_iosb)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    AsyncOperation operation = {.process_id = wire_pid(frame), .registration = *registration};
    write_iosb(context, &operation, &result);
    return RUNTIME_STATUS_OK;
}

static AsyncDeliveryOps wire_async_callbacks(RuntimeContext *runtime, uint32_t process_id, void **out_context)
{
    lock_handles();
    const WireProcess *state = wire_processes;
    while (state && (state->runtime != runtime || state->process_id != process_id))
        state = state->next;
    AsyncDeliveryOps callbacks = state ? state->delivery : (AsyncDeliveryOps){0};
    *out_context = state ? state->delivery_context : NULL;
    unlock_handles();
    return callbacks;
}

static WirePipeWrite *take_pipe_write(RuntimeContext *runtime, uint32_t process_id, AsyncOperationId id)
{
    WirePipeWrite *write = NULL;
    lock_handles();
    WireProcess *state = wire_processes;
    while (state && (state->runtime != runtime || state->process_id != process_id))
        state = state->next;
    if (state) {
        WirePipeWrite **slot = &state->pipe_writes;
        while (*slot && (*slot)->id != id)
            slot = &(*slot)->next;
        if (*slot) {
            write = *slot;
            *slot = write->next;
        }
    }
    unlock_handles();
    return write;
}

WirePipeWrite *wire_take_pipe_write(WireFrame *frame, AsyncOperationId id)
{
    return take_pipe_write(frame->connection->runtime, wire_pid(frame), id);
}

void wire_keep_pipe_write(WireFrame *frame, AsyncOperationId id, WirePipeWrite *write)
{
    RuntimeContext *runtime = frame->connection->runtime;
    uint32_t process_id = wire_pid(frame);
    lock_handles();
    WireProcess *state = *process_slot(frame->connection->process);
    if (state) {
        write->id = id;
        write->next = state->pipe_writes;
        state->pipe_writes = write;
    }
    unlock_handles();
    if (!state) {
        free(write);
        return;
    }
    AsyncResult result;
    if (async_queue_get_result(async_io_runtime_queue(runtime), process_id, id, &result) == RUNTIME_STATUS_NOT_FOUND)
        free(take_pipe_write(runtime, process_id, id));
}

static void write_async_iosb(void *runtime, const AsyncOperation *operation, const AsyncResult *result)
{
    free(take_pipe_write(runtime, operation->process_id, operation->id));
    void *context;
    AsyncDeliveryOps callbacks = wire_async_callbacks(runtime, operation->process_id, &context);
    if (callbacks.write_iosb)
        callbacks.write_iosb(context, operation, result);
}

static void reset_async_event(void *runtime, const AsyncOperation *operation)
{
    void *context;
    AsyncDeliveryOps callbacks = wire_async_callbacks(runtime, operation->process_id, &context);
    if (callbacks.reset_event)
        callbacks.reset_event(context, operation);
}

static void signal_async_event(void *runtime, const AsyncOperation *operation)
{
    void *context;
    AsyncDeliveryOps callbacks = wire_async_callbacks(runtime, operation->process_id, &context);
    if (callbacks.signal_event)
        callbacks.signal_event(context, operation);
}

static void queue_async_user_apc(void *runtime, const AsyncOperation *operation, const AsyncResult *result)
{
    void *context;
    AsyncDeliveryOps callbacks = wire_async_callbacks(runtime, operation->process_id, &context);
    if (callbacks.queue_user_apc)
        callbacks.queue_user_apc(context, operation, result);
}

static void wake_async_select(void *runtime, const AsyncOperation *operation)
{
    RuntimeStatus status = wine_bridge_fd_wake_async(runtime, operation);
    if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND && status != RUNTIME_STATUS_PERMISSION_DENIED)
        (void)logging_write(runtime, "wine_bridge: failed to queue wire async APC");
    void *context;
    AsyncDeliveryOps callbacks = wire_async_callbacks(runtime, operation->process_id, &context);
    if (callbacks.wake_system_apc)
        callbacks.wake_system_apc(context, operation);
}

static bool supports_wire_async(WireFrame *frame, const AsyncRegistration *registration)
{
    void *context;
    AsyncDeliveryOps callbacks = wire_async_callbacks(frame->connection->runtime, wire_pid(frame), &context);
    return (!registration->iosb || callbacks.write_iosb) &&
        (!registration->event || (callbacks.reset_event && callbacks.signal_event)) &&
        (!registration->apc || callbacks.queue_user_apc) && registration->thread_id && registration->user;
}

RuntimeStatus wire_submit_async(WireFrame *frame, const AsyncRegistration *registration, AsyncSubmission *out)
{
    static const AsyncDeliveryOps delivery = {
        .write_iosb = write_async_iosb,
        .reset_event = reset_async_event,
        .signal_event = signal_async_event,
        .queue_user_apc = queue_async_user_apc,
        .wake_system_apc = wake_async_select
    };
    if (!supports_wire_async(frame, registration))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RuntimeContext *runtime = frame->connection->runtime;
    return async_queue_register(async_io_runtime_queue(runtime), wire_pid(frame), registration, &delivery, runtime, out);
}

struct WirePipeWait {
    RuntimeContext *runtime;
    ServerObject *object;
    atomic_bool completed;
    WineBridgeNtStatus status;
    uint32_t thread_id;
};

static bool pipe_wait_ready(void *context, const SynchronizationThread *thread)
{
    (void)thread;
    const WirePipeWait *wait = context;
    return atomic_load_explicit(&wait->completed, memory_order_acquire);
}

static bool consume_pipe_wait(void *context, SynchronizationThread *thread)
{
    (void)context;
    (void)thread;
    return false;
}

static void publish_pipe_result(void *context, void *argument)
{
    WirePipeWait *wait = context;
    const AsyncResult *result = argument;
    wait->status = result->status;
    atomic_store_explicit(&wait->completed, true, memory_order_release);
}

static void write_pipe_wait_iosb(void *context, const AsyncOperation *operation, const AsyncResult *result)
{
    WirePipeWait *wait = context;
    write_async_iosb(wait->runtime, operation, result);
}

static void reset_pipe_wait_event(void *context, const AsyncOperation *operation)
{
    WirePipeWait *wait = context;
    reset_async_event(wait->runtime, operation);
}

static void signal_pipe_wait_event(void *context, const AsyncOperation *operation)
{
    WirePipeWait *wait = context;
    signal_async_event(wait->runtime, operation);
}

static void queue_pipe_wait_apc(void *context, const AsyncOperation *operation, const AsyncResult *result)
{
    WirePipeWait *wait = context;
    queue_async_user_apc(wait->runtime, operation, result);
}

static void wake_pipe_wait_apc(void *context, const AsyncOperation *operation)
{
    WirePipeWait *wait = context;
    wake_async_select(wait->runtime, operation);
}

static void complete_pipe_wait(void *context, const AsyncOperation *operation, const AsyncResult *result)
{
    (void)operation;
    WirePipeWait *wait = context;
    AsyncResult delivered = *result;
    RuntimeStatus status = synchronization_wait_queue_update(synchronization_wait_queue(wait->object),
                                                              publish_pipe_result, &delivered);
    if (status != RUNTIME_STATUS_OK) {
        publish_pipe_result(wait, &delivered);
        (void)logging_write(wait->runtime, "wine_bridge: failed to signal synchronous pipe completion");
    }
    server_object_release(wait->object);
}

static RuntimeStatus create_pipe_wait(WireFrame *frame, WirePipeWait **out_wait, uint32_t *out_cookie)
{
    static const WaitableOps operations = {pipe_wait_ready, consume_pipe_wait, free};
    WirePipeWait *wait = calloc(1, sizeof(*wait));
    if (!wait)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    RuntimeContext *runtime = frame->connection->runtime;
    wait->runtime = runtime;
    wait->thread_id = frame->connection->thread_id;
    atomic_init(&wait->completed, false);
    RuntimeStatus status = synchronization_waitable_create(synchronization_get_domain(runtime), &operations,
                                                            wait, &wait->object);
    if (status != RUNTIME_STATUS_OK) {
        free(wait);
        return status;
    }
    ServerHandle native;
    status = processes_handle_allocate(runtime, wire_pid(frame), wait->object, WIRE_SYNCHRONIZE, false, &native);
    if (status == RUNTIME_STATUS_OK) {
        WireHandle handle = {.native = native, .kind = WIRE_HANDLE_WAITABLE, .access = WIRE_SYNCHRONIZE,
                             .pipe_wait = wait};
        status = wire_publish(frame, handle, false, out_cookie);
        if (status != RUNTIME_STATUS_OK) {
            RuntimeStatus cleanup = processes_handle_close(runtime, wire_pid(frame), native);
            if (cleanup != RUNTIME_STATUS_OK)
                status = cleanup;
        }
    }
    if (status == RUNTIME_STATUS_OK)
        *out_wait = wait;
    else
        server_object_release(wait->object);
    return status;
}

static RuntimeStatus close_pipe_wait(WireFrame *frame, uint32_t cookie)
{
    WireHandle handle;
    RuntimeStatus status = wire_remove(frame, cookie, WIRE_HANDLE_WAITABLE, &handle);
    return status == RUNTIME_STATUS_OK ?
        processes_handle_close(frame->connection->runtime, wire_pid(frame), handle.native) : status;
}

RuntimeStatus wire_submit_pipe_io(WireFrame *frame, const AsyncRegistration *registration, bool synchronous,
                                   uint32_t *out_cookie, AsyncSubmission *out)
{
    if (!synchronous)
        return wire_submit_async(frame, registration, out);
    if (!supports_wire_async(frame, registration))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    static const AsyncDeliveryOps delivery = {
        .write_iosb = write_pipe_wait_iosb, .reset_event = reset_pipe_wait_event, .signal_event = signal_pipe_wait_event,
        .queue_user_apc = queue_pipe_wait_apc, .wake_system_apc = wake_pipe_wait_apc, .completed = complete_pipe_wait
    };
    WirePipeWait *wait;
    uint32_t cookie;
    RuntimeStatus status = create_pipe_wait(frame, &wait, &cookie);
    if (status != RUNTIME_STATUS_OK)
        return status;
    ServerObject *object = wait->object;
    status = server_object_retain(object);
    if (status == RUNTIME_STATUS_OK) {
        status = async_queue_register(async_io_runtime_queue(wait->runtime), wire_pid(frame), registration,
                                       &delivery, wait, out);
        if (status != RUNTIME_STATUS_OK && !atomic_load_explicit(&wait->completed, memory_order_acquire))
            server_object_release(object);
    }
    if (status == RUNTIME_STATUS_OK && out->result.status == WIRE_STATUS_PENDING) {
        *out_cookie = cookie;
    } else {
        RuntimeStatus cleanup = close_pipe_wait(frame, cookie);
        if (cleanup != RUNTIME_STATUS_OK)
            status = cleanup;
    }
    server_object_release(object);
    return status;
}

WineBridgeNtStatus wire_finish_pipe_wait(WireFrame *frame, uint32_t cookie)
{
    WireHandle handle;
    RuntimeStatus found = wire_lookup(frame, cookie, WIRE_HANDLE_WAITABLE, &handle);
    if (found != RUNTIME_STATUS_OK || !handle.pipe_wait || handle.pipe_wait->thread_id != frame->connection->thread_id)
        return WINE_BRIDGE_STATUS_SUCCESS;
    if (!atomic_load_explicit(&handle.pipe_wait->completed, memory_order_acquire))
        return WINE_BRIDGE_STATUS_UNSUCCESSFUL;
    WineBridgeNtStatus result = handle.pipe_wait->status;
    RuntimeStatus status = close_pipe_wait(frame, cookie);
    return status == RUNTIME_STATUS_OK ? result : wire_status(status);
}

WineBridgeNtStatus wire_status(RuntimeStatus status)
{
    return status == RUNTIME_STATUS_NOT_SUPPORTED ? WINE_BRIDGE_STATUS_NOT_IMPLEMENTED :
                                                   wine_bridge_runtime_to_ntstatus(status);
}

WineBridgeNtStatus wire_call(WireFrame *frame, bool direct, uint32_t opcode, const void *input, size_t input_size,
                             void *output, size_t output_capacity, size_t *out_size)
{
    ServerRequest request = {.opcode = opcode, .data = input, .size = input_size};
    ServerReply reply = {.data = output, .capacity = output_capacity};
    WineBridgeNtStatus status = direct ? wine_bridge_sync_call(frame->connection, &request, &reply) :
                                        wine_bridge_server_call(frame->connection, &request, &reply);
    if (out_size)
        *out_size = reply.size;
    else if (status == WINE_BRIDGE_STATUS_SUCCESS && reply.size != output_capacity)
        return WINE_BRIDGE_STATUS_UNSUCCESSFUL;
    return status == WINE_BRIDGE_STATUS_NOT_SUPPORTED || status == WINE_BRIDGE_STATUS_INVALID_SYSTEM_SERVICE ?
           WINE_BRIDGE_STATUS_NOT_IMPLEMENTED : status;
}

static const void *collect_segments(const WineBridgeBytes *segments, size_t count, size_t total, void *local,
                                    void **allocation)
{
    if (!total)
        return NULL;
    for (size_t index = 0; index < count; ++index)
        if (segments[index].size == total)
            return segments[index].data;
    uint8_t *joined = total <= WIRE_INLINE_DATA_SIZE ? local : (*allocation = malloc(total));
    if (!joined)
        return NULL;
    size_t offset = 0;
    for (size_t index = 0; index < count; ++index) {
        if (segments[index].size)
            memcpy(joined + offset, segments[index].data, segments[index].size);
        offset += segments[index].size;
    }
    return joined;
}

static WineBridgeNtStatus dispatch_wire(WineBridgeConnection *connection, const WineBridgeRequestHeader *header,
                                        WineBridgeBytes fixed, const WineBridgeBytes *segments, size_t segment_count,
                                        WineBridgeProtocolReply *reply, void *context)
{
    (void)context;
    if (header->opcode >= sizeof(wire_layouts) / sizeof(*wire_layouts) || !wire_layouts[header->opcode].dispatch)
        return WINE_BRIDGE_STATUS_NOT_IMPLEMENTED;
    const WireLayout *layout = &wire_layouts[header->opcode];
    size_t fixed_reply_size = layout->reply_size - sizeof(WineBridgeReplyHeader);
    if (fixed.size != layout->request_size - sizeof(WineBridgeRequestHeader))
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    if (reply->fixed_capacity < fixed_reply_size)
        return WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL;

    unsigned char local[WIRE_INLINE_DATA_SIZE];
    void *allocation = NULL;
    const void *data = collect_segments(segments, segment_count, header->request_size, local, &allocation);
    if (header->request_size && !data)
        return WINE_BRIDGE_STATUS_NO_MEMORY;
    WireFrame frame;
    memset(&frame, 0, sizeof(frame));
    frame.connection = connection;
    frame.header = header;
    frame.data = (WineBridgeBytes){data, header->request_size};
    frame.reply = reply;
    if (fixed.size)
        memcpy((unsigned char *)&frame.input + sizeof(*header), fixed.data, fixed.size);
    expire_mapping_fd(&frame);
    WineBridgeNtStatus status = layout->dispatch(&frame);
    if (fixed_reply_size)
        memcpy(reply->fixed, (const unsigned char *)&frame.output + sizeof(WineBridgeReplyHeader), fixed_reply_size);
    free(allocation);
    return status;
}

const WineBridgeProtocolCodec wine_bridge_protocol_963 = {.dispatch = dispatch_wire};
