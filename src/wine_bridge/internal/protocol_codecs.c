#include <stdlib.h>
#include <string.h>

#include "protocol_codec_internal.h"
#include "protocol_objects_internal.h"

WineBridgeNtStatus wire_io_get_result(WireFrame *frame);

enum { WIRE_INLINE_DATA_SIZE = 512 };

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
CHECK_THREAD_WIRE_LAYOUT(lock_file, WireLockFileRequest, WireLockFileReply, WIRE_LOCK_FILE);
CHECK_THREAD_WIRE_LAYOUT(get_thread_times, WireGetProcessInfoRequest, WireThreadTimesReply, WIRE_GET_THREAD_TIMES);
CHECK_THREAD_WIRE_LAYOUT(queue_apc, WireQueueApcRequest, WireQueueApcReply, WIRE_QUEUE_APC);
CHECK_THREAD_WIRE_LAYOUT(open_completion, WireOpenDirectoryRequest, WireDirectoryHandleReply, WIRE_OPEN_COMPLETION);
CHECK_THREAD_WIRE_LAYOUT(allocate_reserve_object, WireCloseHandleRequest, WireDirectoryHandleReply, WIRE_ALLOCATE_RESERVE_OBJECT);
CHECK_THREAD_WIRE_LAYOUT(set_object_permanence, WireSetFdDispositionRequest, WineBridgeReplyHeader, WIRE_SET_OBJECT_PERMANENCE);
CHECK_THREAD_WIRE_LAYOUT(unlock_file, WireFileRangeRequest, WineBridgeReplyHeader, WIRE_UNLOCK_FILE);
CHECK_THREAD_WIRE_LAYOUT(set_fd_eof_info, WireFileEofRequest, WineBridgeReplyHeader, WIRE_SET_FD_EOF_INFO);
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
CHECK_THREAD_WIRE_LAYOUT(reply_message, WireReplyMessageRequest, WineBridgeReplyHeader, WIRE_REPLY_MESSAGE);
CHECK_THREAD_WIRE_LAYOUT(get_message_reply, WireGetMessageResultRequest, WireGetMessageResultReply,
                         WIRE_GET_MESSAGE_REPLY);
CHECK_THREAD_WIRE_LAYOUT(set_win_timer, WireSetWinTimerRequest, WireSetWinTimerReply, WIRE_SET_WIN_TIMER);
CHECK_THREAD_WIRE_LAYOUT(kill_win_timer, WireKillWinTimerRequest, WineBridgeReplyHeader, WIRE_KILL_WIN_TIMER);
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

CHECK_THREAD_WIRE_LAYOUT(set_registry_notification, WireRegistryNotification, WineBridgeReplyHeader, WIRE_SET_REGISTRY_NOTIFICATION);
CHECK_THREAD_WIRE_LAYOUT(rename_key, WireSingleArgument, WineBridgeReplyHeader, WIRE_RENAME_KEY);
CHECK_THREAD_WIRE_LAYOUT(set_async_direct_result, WireDirectResult, WireSingleResult, WIRE_SET_ASYNC_DIRECT_RESULT);
CHECK_THREAD_WIRE_LAYOUT(set_window_owner, WirePairArguments, WirePairResult, WIRE_SET_WINDOW_OWNER);
CHECK_THREAD_WIRE_LAYOUT(update_window_zorder, WireZorder, WineBridgeReplyHeader, WIRE_UPDATE_WINDOW_ZORDER);
CHECK_THREAD_WIRE_LAYOUT(get_window_properties, WireSingleArgument, WireSingleResult, WIRE_GET_WINDOW_PROPERTIES);
CHECK_THREAD_WIRE_LAYOUT(enum_winstation, WireSingleArgument, WirePairResult, WIRE_ENUM_WINSTATION);
CHECK_THREAD_WIRE_LAYOUT(open_input_desktop, WireOpenInputDesktop, WireSingleResult, WIRE_OPEN_INPUT_DESKTOP);
CHECK_THREAD_WIRE_LAYOUT(set_input_desktop, WireSingleArgument, WineBridgeReplyHeader, WIRE_SET_INPUT_DESKTOP);
CHECK_THREAD_WIRE_LAYOUT(get_clipboard_formats, WireSingleArgument, WireSingleResult, WIRE_GET_CLIPBOARD_FORMATS);
CHECK_THREAD_WIRE_LAYOUT(enum_clipboard_formats, WireSingleArgument, WireSingleResult, WIRE_ENUM_CLIPBOARD_FORMATS);
CHECK_THREAD_WIRE_LAYOUT(release_clipboard, WireSingleArgument, WirePairResult, WIRE_RELEASE_CLIPBOARD);
CHECK_THREAD_WIRE_LAYOUT(set_clipboard_viewer, WirePairArguments, WirePairResult, WIRE_SET_CLIPBOARD_VIEWER);
CHECK_THREAD_WIRE_LAYOUT(add_clipboard_listener, WireSingleArgument, WineBridgeReplyHeader, WIRE_ADD_CLIPBOARD_LISTENER);
CHECK_THREAD_WIRE_LAYOUT(remove_clipboard_listener, WireSingleArgument, WineBridgeReplyHeader, WIRE_REMOVE_CLIPBOARD_LISTENER);
#undef CHECK_THREAD_WIRE_LAYOUT

_Static_assert(sizeof(struct context_data) == WIRE_THREAD_CONTEXT_SIZE, "thread context wire size");
_Static_assert(sizeof(struct hardware_msg_data) == sizeof(WireHardwareMessageData), "hardware message data wire size");
#endif

typedef struct WireLayout {
    size_t request_size;
    size_t reply_size;
    WineBridgeNtStatus (*dispatch)(WireFrame *frame);
} WireLayout;

static const WireLayout wire_layouts[] = {
    [WIRE_OPEN_COMPLETION] = {sizeof(WireOpenDirectoryRequest), sizeof(WireDirectoryHandleReply), wire_io_open_completion},
    [WIRE_GET_THREAD_TIMES] = {sizeof(WireGetProcessInfoRequest), sizeof(WireThreadTimesReply), wire_object_get_thread_times},
    [WIRE_QUEUE_APC] = {sizeof(WireQueueApcRequest), sizeof(WireQueueApcReply), wire_object_queue_apc},
    [WIRE_ALLOCATE_RESERVE_OBJECT] = {sizeof(WireCloseHandleRequest), sizeof(WireDirectoryHandleReply), wire_object_allocate_reserve},
    [WIRE_SET_OBJECT_PERMANENCE] = {sizeof(WireSetFdDispositionRequest), sizeof(WineBridgeReplyHeader), wire_object_set_permanence},
    [WIRE_LOCK_FILE] = {sizeof(WireLockFileRequest), sizeof(WireLockFileReply), wire_io_file_range},
    [WIRE_UNLOCK_FILE] = {sizeof(WireFileRangeRequest), sizeof(WineBridgeReplyHeader), wire_io_file_range},
    [WIRE_SET_FD_EOF_INFO] = {sizeof(WireFileEofRequest), sizeof(WineBridgeReplyHeader), wire_io_set_file_eof},
    [WIRE_SET_REGISTRY_NOTIFICATION] = {sizeof(WireRegistryNotification), sizeof(WineBridgeReplyHeader), wire_object_registry_request},
    [WIRE_RENAME_KEY] = {sizeof(WireSingleArgument), sizeof(WineBridgeReplyHeader), wire_object_registry_request},
    [WIRE_SET_ASYNC_DIRECT_RESULT] = {sizeof(WireDirectResult), sizeof(WireSingleResult), wire_set_async_direct_result},
    [WIRE_SET_WINDOW_OWNER] = {sizeof(WirePairArguments), sizeof(WirePairResult), wine_wire_user},
    [WIRE_UPDATE_WINDOW_ZORDER] = {sizeof(WireZorder), sizeof(WineBridgeReplyHeader), wine_wire_user},
    [WIRE_GET_WINDOW_PROPERTIES] = {sizeof(WireSingleArgument), sizeof(WireSingleResult), wine_wire_user},
    [WIRE_ENUM_WINSTATION] = {sizeof(WireSingleArgument), sizeof(WirePairResult), wine_wire_user},
    [WIRE_OPEN_INPUT_DESKTOP] = {sizeof(WireOpenInputDesktop), sizeof(WireSingleResult), wine_wire_user},
    [WIRE_SET_INPUT_DESKTOP] = {sizeof(WireSingleArgument), sizeof(WineBridgeReplyHeader), wine_wire_user},
    [WIRE_GET_CLIPBOARD_FORMATS] = {sizeof(WireSingleArgument), sizeof(WireSingleResult), wine_wire_user},
    [WIRE_ENUM_CLIPBOARD_FORMATS] = {sizeof(WireSingleArgument), sizeof(WireSingleResult), wine_wire_user},
    [WIRE_RELEASE_CLIPBOARD] = {sizeof(WireSingleArgument), sizeof(WirePairResult), wine_wire_user},
    [WIRE_SET_CLIPBOARD_VIEWER] = {sizeof(WirePairArguments), sizeof(WirePairResult), wine_wire_user},
    [WIRE_ADD_CLIPBOARD_LISTENER] = {sizeof(WireSingleArgument), sizeof(WineBridgeReplyHeader), wine_wire_user},
    [WIRE_REMOVE_CLIPBOARD_LISTENER] = {sizeof(WireSingleArgument), sizeof(WineBridgeReplyHeader), wine_wire_user},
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
    [WIRE_GET_THREAD_CONTEXT] = {sizeof(WireGetThreadContextRequest), sizeof(WireGetThreadContextReply),
                                 wire_object_get_thread_context},
    [WIRE_SET_THREAD_CONTEXT] = {sizeof(WireSetThreadContextRequest), sizeof(WireSetThreadContextReply),
                                 wire_object_set_thread_context},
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
    [WIRE_OPEN_TOKEN] = {sizeof(WireOpenTokenRequest), sizeof(WireOpenTokenReply), wine_wire_objects},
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
    [WIRE_GET_ASYNC_RESULT] = {sizeof(WireGetAsyncResultRequest), sizeof(WineBridgeReplyHeader), wire_io_get_result},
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
    [WIRE_SET_WINDOW_FNID] = {sizeof(WireSetWindowFnidRequest), sizeof(WineBridgeReplyHeader), wine_wire_user},
    [WIRE_GET_KEY_STATE] = {sizeof(WireGetKeyStateRequest), sizeof(WireGetKeyStateReply), wine_wire_user},
    [WIRE_SET_KEY_STATE] = {sizeof(WireSetKeyStateRequest), sizeof(WineBridgeReplyHeader), wine_wire_user},
    [WIRE_REGISTER_HOTKEY] = {sizeof(WireRegisterHotkeyRequest), sizeof(WireRegisterHotkeyReply), wine_wire_user},
    [WIRE_UNREGISTER_HOTKEY] = {sizeof(WireUnregisterHotkeyRequest), sizeof(WireUnregisterHotkeyReply), wine_wire_user},
    [WIRE_SET_USER_OBJECT_INFO] = {sizeof(WireSetUserObjectInfoRequest), sizeof(WireSetUserObjectInfoReply), wine_wire_user},
    [WIRE_ATTACH_THREAD_INPUT] = {sizeof(WireAttachThreadInputRequest), sizeof(WineBridgeReplyHeader), wine_wire_user},
    [WIRE_GET_THREAD_INPUT] = {sizeof(WireGetThreadInputRequest), sizeof(WireGetThreadInputReply), wine_wire_user},
    [WIRE_CREATE_CLASS] = {sizeof(WireCreateClassRequest), sizeof(WireCreateClassReply), wine_wire_user},
    [WIRE_DESTROY_CLASS] = {sizeof(WireDestroyClassRequest), sizeof(WireDestroyClassReply), wine_wire_user},
    [WIRE_SET_CLASS_INFO] = {sizeof(WireSetClassInfoRequest), sizeof(WireSetClassInfoReply), wine_wire_user},
    [WIRE_GET_CLASS_INFO] = {sizeof(WireGetClassInfoRequest), sizeof(WireGetClassInfoReply), wine_wire_user},
    [WIRE_SET_QUEUE_MASK] = {sizeof(WireSetQueueMaskRequest), sizeof(WireSetQueueMaskReply), wine_wire_user},
    [WIRE_GET_QUEUE_STATUS] = {sizeof(WireGetQueueStatusRequest), sizeof(WireGetQueueStatusReply), wine_wire_user},
    [WIRE_SEND_MESSAGE] = {sizeof(WireSendMessageRequest), sizeof(WireSendMessageReply), wine_wire_user},
    [WIRE_GET_MESSAGE] = {sizeof(WireGetMessageRequest), sizeof(WireGetMessageReply), wine_wire_user},
    [WIRE_REPLY_MESSAGE] = {sizeof(WireReplyMessageRequest), sizeof(WineBridgeReplyHeader), wine_wire_user},
    [WIRE_GET_MESSAGE_REPLY] = {sizeof(WireGetMessageResultRequest), sizeof(WireGetMessageResultReply), wine_wire_user},
    [WIRE_SET_WIN_TIMER] = {sizeof(WireSetWinTimerRequest), sizeof(WireSetWinTimerReply), wine_wire_user},
    [WIRE_KILL_WIN_TIMER] = {sizeof(WireKillWinTimerRequest), sizeof(WineBridgeReplyHeader), wine_wire_user},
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
    [WIRE_SET_HOOK] = {sizeof(WireSetHookRequest), sizeof(WireSetHookReply), wine_wire_user},
    [WIRE_REMOVE_HOOK] = {sizeof(WireRemoveHookRequest), sizeof(WineBridgeReplyHeader), wine_wire_user},
    [WIRE_START_HOOK_CHAIN] = {sizeof(WireStartHookChainRequest), sizeof(WireStartHookChainReply), wine_wire_user},
    [WIRE_FINISH_HOOK_CHAIN] = {sizeof(WireFinishHookChainRequest), sizeof(WineBridgeReplyHeader), wine_wire_user},
    [WIRE_GET_HOOK_INFO] = {sizeof(WireGetHookInfoRequest), sizeof(WireGetHookInfoReply), wine_wire_user},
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

size_t wine_bridge_protocol_request_size(uint32_t opcode)
{
    return opcode < sizeof(wire_layouts) / sizeof(*wire_layouts) ? wire_layouts[opcode].request_size : 0;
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
    wire_expire_mapping_fd(&frame);
    WineBridgeNtStatus status = layout->dispatch(&frame);
    if (fixed_reply_size)
        memcpy(reply->fixed, (const unsigned char *)&frame.output + sizeof(WineBridgeReplyHeader), fixed_reply_size);
    free(allocation);
    return status;
}

const WineBridgeProtocolCodec wine_bridge_protocol_963 = {.dispatch = dispatch_wire};
