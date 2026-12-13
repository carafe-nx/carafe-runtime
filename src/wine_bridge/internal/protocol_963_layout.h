#ifndef CARAFE_WINE_PROTOCOL_963_LAYOUT_H
#define CARAFE_WINE_PROTOCOL_963_LAYOUT_H

#include "wine_bridge.h"

enum {
    WIRE_OBJ_INHERIT = 0x02,
    WIRE_OBJ_CASE_INSENSITIVE = 0x40,
    WIRE_OBJ_OPENIF = 0x80,
    WIRE_HANDLE_INHERIT = 0x01,
    WIRE_HANDLE_PROTECT_FROM_CLOSE = 0x02,
    WIRE_MAXIMUM_ALLOWED = 0x02000000,
    WIRE_GENERIC_ALL = 0x10000000,
    WIRE_GENERIC_WRITE = 0x40000000,
    WIRE_SYNCHRONIZE = 0x00100000,
    WIRE_FILE_SYNCHRONOUS_IO = 0x30
};

enum { WIRE_ROOT_SESSION_ID = 1, WIRE_THREAD_CONTEXT_SIZE = 1720 };

#define WIRE_GENERIC_READ UINT32_C(0x80000000)
#define WIRE_CURRENT_PROCESS UINT32_MAX
#define WIRE_CURRENT_THREAD (UINT32_MAX - UINT32_C(1))
#define WIRE_INFINITE INT64_MAX
#define WIRE_STATUS_PENDING UINT32_C(0x00000103)
#define WIRE_STATUS_INFO_LENGTH_MISMATCH UINT32_C(0xc0000004)
#define WIRE_STATUS_TIMEOUT UINT32_C(0x00000102)
#define WIRE_STATUS_OBJECT_NAME_EXISTS UINT32_C(0x40000000)
#define WIRE_STATUS_OBJECT_TYPE_MISMATCH UINT32_C(0xc0000024)
#define WIRE_STATUS_BAD_DEVICE_TYPE UINT32_C(0xc00000cb)
#define WIRE_STATUS_OBJECT_NAME_NOT_FOUND UINT32_C(0xc0000034)
#define WIRE_STATUS_OBJECT_PATH_NOT_FOUND UINT32_C(0xc000003a)
#define WIRE_STATUS_OBJECT_PATH_SYNTAX_BAD UINT32_C(0xc000003b)
#define WIRE_STATUS_INVALID_DEVICE_REQUEST UINT32_C(0xc0000010)
#define WIRE_STATUS_HANDLE_NOT_CLOSABLE UINT32_C(0xc0000235)
#define WIRE_STATUS_NO_MORE_ENTRIES UINT32_C(0x8000001a)
#define WIRE_STATUS_MORE_ENTRIES UINT32_C(0x00000105)

enum {
    WIRE_NEW_THREAD = 2,
    WIRE_TERMINATE_PROCESS = 7,
    WIRE_TERMINATE_THREAD = 8,
    WIRE_GET_PROCESS_INFO = 9,
    WIRE_GET_PROCESS_DEBUG_INFO = 10,
    WIRE_LIST_PROCESSES = 76,
    WIRE_GET_THREAD_INFO = 14,
    WIRE_SUSPEND_THREAD = 17,
    WIRE_RESUME_THREAD = 18,
    WIRE_CLOSE_HANDLE = 21,
    WIRE_DUPLICATE_HANDLE = 23,
    WIRE_COMPARE_OBJECTS = 25,
    WIRE_OPEN_PROCESS = 27,
    WIRE_OPEN_THREAD = 28,
    WIRE_SELECT = 29,
    WIRE_CREATE_EVENT = 30,
    WIRE_EVENT_OP = 31,
    WIRE_QUERY_EVENT = 32,
    WIRE_OPEN_EVENT = 33,
    WIRE_CREATE_KEYED_EVENT = 34,
    WIRE_OPEN_KEYED_EVENT = 35,
    WIRE_CREATE_MUTEX = 36,
    WIRE_RELEASE_MUTEX = 37,
    WIRE_OPEN_MUTEX = 38,
    WIRE_QUERY_MUTEX = 39,
    WIRE_CREATE_SEMAPHORE = 40,
    WIRE_RELEASE_SEMAPHORE = 41,
    WIRE_QUERY_SEMAPHORE = 42,
    WIRE_OPEN_SEMAPHORE = 43,
    WIRE_CREATE_FILE = 44,
    WIRE_OPEN_FILE_OBJECT = 45,
    WIRE_GET_HANDLE_UNIX_NAME = 47,
    WIRE_GET_HANDLE_FD = 48,
    WIRE_RECV_SOCKET = 55,
    WIRE_SEND_SOCKET = 56,
    WIRE_SOCKET_GET_EVENTS = 57,
    WIRE_CREATE_KEY = 86,
    WIRE_OPEN_KEY = 87,
    WIRE_DELETE_KEY = 88,
    WIRE_ENUM_KEY = 90,
    WIRE_SET_KEY_VALUE = 91,
    WIRE_GET_KEY_VALUE = 92,
    WIRE_ENUM_KEY_VALUE = 93,
    WIRE_DELETE_KEY_VALUE = 94,
    WIRE_CREATE_TIMER = 100,
    WIRE_OPEN_TIMER = 101,
    WIRE_SET_TIMER = 102,
    WIRE_CANCEL_TIMER = 103,
    WIRE_GET_TIMER_INFO = 104,
    WIRE_ADD_ATOM = 107,
    WIRE_DELETE_ATOM = 108,
    WIRE_FIND_ATOM = 109,
    WIRE_GET_ATOM_INFORMATION = 110,
    WIRE_ADD_USER_ATOM = 111,
    WIRE_GET_USER_ATOM_NAME = 112,
    WIRE_GET_MSG_QUEUE_HANDLE = 113,
    WIRE_GET_MSG_QUEUE = 114,
    WIRE_SET_QUEUE_MASK = 116,
    WIRE_GET_QUEUE_STATUS = 117,
    WIRE_SEND_MESSAGE = 119,
    WIRE_POST_QUIT_MESSAGE = 120,
    WIRE_SEND_HARDWARE_MESSAGE = 121,
    WIRE_GET_MESSAGE = 122,
    WIRE_REPLY_MESSAGE = 123,
    WIRE_ACCEPT_HARDWARE_MESSAGE = 124,
    WIRE_GET_MESSAGE_REPLY = 125,
    WIRE_SET_WIN_TIMER = 126,
    WIRE_KILL_WIN_TIMER = 127,
    WIRE_REGISTER_ASYNC = 132,
    WIRE_CANCEL_ASYNC = 133,
    WIRE_GET_ASYNC_RESULT = 134,
    WIRE_READ = 136,
    WIRE_WRITE = 137,
    WIRE_IOCTL = 138,
    WIRE_CREATE_NAMED_PIPE = 140,
    WIRE_SET_NAMED_PIPE_INFO = 141,
    WIRE_CREATE_WINDOW = 142,
    WIRE_DESTROY_WINDOW = 143,
    WIRE_GET_DESKTOP_WINDOW = 144,
    WIRE_GET_WINDOW_INFO = 146,
    WIRE_INIT_WINDOW_INFO = 147,
    WIRE_SET_WINDOW_INFO = 148,
    WIRE_SET_WINDOW_FNID = 149,
    WIRE_SET_PARENT = 150,
    WIRE_GET_WINDOW_PARENTS = 151,
    WIRE_GET_WINDOW_LIST = 152,
    WIRE_GET_CLASS_WINDOWS = 153,
    WIRE_GET_WINDOWS_AT_POINT = 154,
    WIRE_GET_WINDOW_TREE = 155,
    WIRE_SET_WINDOW_POS = 156,
    WIRE_GET_WINDOW_RECTANGLES = 157,
    WIRE_GET_WINDOW_TEXT = 158,
    WIRE_SET_WINDOW_TEXT = 159,
    WIRE_GET_WINDOWS_OFFSET = 160,
    WIRE_GET_VISIBLE_REGION = 161,
    WIRE_GET_WINDOW_REGION = 162,
    WIRE_SET_WINDOW_REGION = 163,
    WIRE_GET_UPDATE_REGION = 164,
    WIRE_REDRAW_WINDOW = 166,
    WIRE_SET_WINDOW_PROPERTY = 167,
    WIRE_REMOVE_WINDOW_PROPERTY = 168,
    WIRE_GET_WINDOW_PROPERTY = 169,
    WIRE_CREATE_WINSTATION = 171,
    WIRE_OPEN_WINSTATION = 172,
    WIRE_CLOSE_WINSTATION = 173,
    WIRE_SET_WINSTATION_MONITORS = 174,
    WIRE_GET_PROCESS_WINSTATION = 175,
    WIRE_SET_PROCESS_WINSTATION = 176,
    WIRE_CREATE_DESKTOP = 178,
    WIRE_OPEN_DESKTOP = 179,
    WIRE_CLOSE_DESKTOP = 182,
    WIRE_GET_THREAD_DESKTOP = 183,
    WIRE_SET_THREAD_DESKTOP = 184,
    WIRE_SET_USER_OBJECT_INFO = 185,
    WIRE_REGISTER_HOTKEY = 186,
    WIRE_UNREGISTER_HOTKEY = 187,
    WIRE_ATTACH_THREAD_INPUT = 188,
    WIRE_GET_THREAD_INPUT = 189,
    WIRE_GET_KEY_STATE = 191,
    WIRE_SET_KEY_STATE = 192,
    WIRE_SET_FOREGROUND_WINDOW = 193,
    WIRE_SET_FOCUS_WINDOW = 194,
    WIRE_SET_ACTIVE_WINDOW = 195,
    WIRE_SET_CAPTURE_WINDOW = 196,
    WIRE_SET_CARET_WINDOW = 197,
    WIRE_SET_CARET_INFO = 198,
    WIRE_SET_HOOK = 199,
    WIRE_REMOVE_HOOK = 200,
    WIRE_START_HOOK_CHAIN = 201,
    WIRE_FINISH_HOOK_CHAIN = 202,
    WIRE_GET_HOOK_INFO = 203,
    WIRE_CREATE_CLASS = 204,
    WIRE_DESTROY_CLASS = 205,
    WIRE_SET_CLASS_INFO = 206,
    WIRE_GET_CLASS_INFO = 207,
    WIRE_OPEN_CLIPBOARD = 208,
    WIRE_CLOSE_CLIPBOARD = 209,
    WIRE_EMPTY_CLIPBOARD = 210,
    WIRE_SET_CLIPBOARD_DATA = 211,
    WIRE_GET_CLIPBOARD_DATA = 212,
    WIRE_GET_CLIPBOARD_INFO = 216,
    WIRE_OPEN_TOKEN = 221,
    WIRE_GET_TOKEN_SID = 229,
    WIRE_GET_DIRECTORY_ENTRIES = 242,
    WIRE_GET_OBJECT_INFO = 246,
    WIRE_ALLOCATE_LOCALLY_UNIQUE_ID = 250,
    WIRE_CREATE_COMPLETION = 264,
    WIRE_ADD_COMPLETION = 266,
    WIRE_REMOVE_COMPLETION = 267,
    WIRE_GET_THREAD_COMPLETION = 268,
    WIRE_SET_FD_DISPOSITION = 273,
    WIRE_SET_FD_NAME = 274,
    WIRE_GET_WINDOW_LAYERED_INFO = 276,
    WIRE_SET_WINDOW_LAYERED_INFO = 277,
    WIRE_QUERY_COMPLETION = 269,
    WIRE_SET_COMPLETION_INFO = 270,
    WIRE_ADD_FD_COMPLETION = 271,
    WIRE_SET_FD_COMPLETION_MODE = 272,
    WIRE_ALLOC_USER_HANDLE = 278,
    WIRE_FREE_USER_HANDLE = 279,
    WIRE_SET_CURSOR = 280,
    WIRE_GET_RAWINPUT_BUFFER = 282,
    WIRE_UPDATE_RAWINPUT_DEVICES = 283,
    WIRE_QUERY_DIRECTORY_FILE = 308
};

typedef struct WireRatio {
    uint16_t num;
    uint16_t den;
} WireRatio;

typedef struct WireSetParentRequest {
    WineBridgeRequestHeader header;
    uint32_t handle, parent, padding;
} WireSetParentRequest;

typedef struct WireSetParentReply {
    WineBridgeReplyHeader header;
    uint32_t old_parent, full_parent;
} WireSetParentReply;

typedef struct WireGetWindowParentsRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireGetWindowParentsRequest;

typedef struct WireGetClassWindowsRequest {
    WineBridgeRequestHeader header;
    uint32_t parent, child, atom;
} WireGetClassWindowsRequest;

typedef struct WireUserHandleListReply {
    WineBridgeReplyHeader header;
    uint32_t count, padding;
} WireUserHandleListReply;

typedef struct WireGetWindowsOffsetRequest {
    WineBridgeRequestHeader header;
    uint32_t from, to;
    WireRatio dpi;
} WireGetWindowsOffsetRequest;

typedef struct WireGetWindowsOffsetReply {
    WineBridgeReplyHeader header;
    int32_t x, y, mirror;
    uint32_t padding;
} WireGetWindowsOffsetReply;

typedef struct WireGetWindowRectanglesRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    int32_t relative;
    WireRatio dpi;
} WireGetWindowRectanglesRequest;

typedef struct WireGetWindowRectanglesReply {
    WineBridgeReplyHeader header;
    int32_t window[4], client[4], visible[4];
} WireGetWindowRectanglesReply;

typedef struct WireGetClipboardInfoRequest {
    WineBridgeRequestHeader header;
    uint32_t padding;
} WireGetClipboardInfoRequest;

typedef struct WireGetClipboardInfoReply {
    WineBridgeReplyHeader header;
    uint32_t window, owner, viewer, sequence;
} WireGetClipboardInfoReply;

typedef struct WireGetDirectoryEntriesRequest {
    WineBridgeRequestHeader header;
    uint32_t handle, index, max_count;
} WireGetDirectoryEntriesRequest;

typedef struct WireGetDirectoryEntriesReply {
    WineBridgeReplyHeader header;
    uint32_t total_length, count;
} WireGetDirectoryEntriesReply;

typedef struct WireSendHardwareMessageRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
    union {
        int32_t type;
        struct {
            int32_t type, x, y;
            uint32_t data, flags, time;
            uint64_t info;
            uint32_t raw_count;
        } mouse;
        struct {
            int32_t type;
            uint16_t virtual_key, scan;
            uint32_t flags, time;
            uint64_t info;
        } keyboard;
    } input;
    uint32_t flags, padding;
} WireSendHardwareMessageRequest;

typedef struct WireSendHardwareMessageReply {
    WineBridgeReplyHeader header;
    int32_t wait, previous_x, previous_y, x, y;
    uint32_t padding;
} WireSendHardwareMessageReply;

typedef struct WireAcceptHardwareMessageRequest {
    WineBridgeRequestHeader header;
    uint32_t id;
} WireAcceptHardwareMessageRequest;

typedef struct WireHardwareMessageData {
    uint64_t info;
    uint32_t size, padding, id, flags, device, origin, raw_input[4];
} WireHardwareMessageData;

typedef struct WireGetRawInputBufferRequest {
    WineBridgeRequestHeader header;
    uint32_t header_size;
    int32_t read_data;
    uint32_t padding;
} WireGetRawInputBufferRequest;

typedef struct WireGetRawInputBufferReply {
    WineBridgeReplyHeader header;
    uint32_t next_size, time, count, padding;
} WireGetRawInputBufferReply;

typedef struct WireUpdateRawInputDevicesRequest {
    WineBridgeRequestHeader header;
    uint32_t padding;
} WireUpdateRawInputDevicesRequest;

typedef struct WireRawInputRegistration {
    uint32_t usage, flags, target;
} WireRawInputRegistration;

_Static_assert(sizeof(WireGetRawInputBufferRequest) == 24 && sizeof(WireGetRawInputBufferReply) == 24 &&
               sizeof(WireUpdateRawInputDevicesRequest) == 16 && sizeof(WireRawInputRegistration) == 12,
               "raw input wire sizes");

typedef struct WireSetCursorRequest {
    WineBridgeRequestHeader header;
    uint32_t flags, handle;
    int32_t show_count, x, y, clip[4];
} WireSetCursorRequest;

typedef struct WireSetCursorReply {
    WineBridgeReplyHeader header;
    uint32_t previous_handle;
    int32_t previous_count, previous_x, previous_y, x, y, clip[4];
    uint32_t changed, padding;
} WireSetCursorReply;

_Static_assert(sizeof(WireSetParentRequest) == 24 && sizeof(WireSetParentReply) == 16, "set_parent wire size");
_Static_assert(sizeof(WireGetWindowParentsRequest) == 16 && sizeof(WireUserHandleListReply) == 16,
               "get_window_parents wire size");
_Static_assert(sizeof(WireGetClassWindowsRequest) == 24, "get_class_windows wire size");
_Static_assert(sizeof(WireGetWindowsOffsetRequest) == 24 && sizeof(WireGetWindowsOffsetReply) == 24,
               "get_windows_offset wire size");
_Static_assert(sizeof(WireGetWindowRectanglesRequest) == 24 && sizeof(WireGetWindowRectanglesReply) == 56,
               "get_window_rectangles wire size");
_Static_assert(sizeof(WireGetClipboardInfoRequest) == 16 && sizeof(WireGetClipboardInfoReply) == 24,
               "get_clipboard_info wire size");
_Static_assert(sizeof(WireGetDirectoryEntriesRequest) == 24 && sizeof(WireGetDirectoryEntriesReply) == 16,
               "get_directory_entries wire size");
_Static_assert(sizeof(WireSendHardwareMessageRequest) == 64 && sizeof(WireSendHardwareMessageReply) == 32 &&
               sizeof(WireAcceptHardwareMessageRequest) == 16 && sizeof(WireHardwareMessageData) == 48,
               "hardware message wire size");
_Static_assert(sizeof(WireSetCursorRequest) == 48 && sizeof(WireSetCursorReply) == 56, "set_cursor wire size");

typedef struct WireOpenTokenRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint32_t access;
    uint32_t attributes;
    uint32_t flags;
    uint32_t padding;
} WireOpenTokenRequest;
_Static_assert(sizeof(WireOpenTokenRequest) == 32, "open_token_request wire size");

typedef struct WireOpenTokenReply {
    WineBridgeReplyHeader header;
    uint32_t token;
    uint32_t padding;
} WireOpenTokenReply;
_Static_assert(sizeof(WireOpenTokenReply) == 16, "open_token_reply wire size");

typedef struct WireGetTokenSidRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint32_t which_sid;
    uint32_t padding;
} WireGetTokenSidRequest;
_Static_assert(sizeof(WireGetTokenSidRequest) == 24, "get_token_sid_request wire size");

typedef struct WireGetTokenSidReply {
    WineBridgeReplyHeader header;
    uint32_t sid_length;
    uint32_t padding;
} WireGetTokenSidReply;
_Static_assert(sizeof(WireGetTokenSidReply) == 16, "get_token_sid_reply wire size");

typedef struct WireRectangle {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
} WireRectangle;

typedef struct WireAllocateLuidRequest {
    WineBridgeRequestHeader header;
    uint32_t padding;
} WireAllocateLuidRequest;
_Static_assert(sizeof(WireAllocateLuidRequest) == 16, "allocate_locally_unique_id_request wire size");

typedef struct WireAllocateLuidReply {
    WineBridgeReplyHeader header;
    uint32_t low;
    int32_t high;
} WireAllocateLuidReply;
_Static_assert(sizeof(WireAllocateLuidReply) == 16, "allocate_locally_unique_id_reply wire size");

typedef struct WireGetWindowListRequest {
    WineBridgeRequestHeader header;
    uint32_t desktop;
    uint32_t window;
    uint32_t thread;
    int32_t children;
    uint32_t padding;
} WireGetWindowListRequest;

typedef struct WireSetWinstationMonitorsRequest {
    WineBridgeRequestHeader header;
    int32_t increment;
} WireSetWinstationMonitorsRequest;

typedef struct WireAtomNameRequest {
    WineBridgeRequestHeader header;
    uint32_t padding;
} WireAtomNameRequest;
_Static_assert(sizeof(WireAtomNameRequest) == 16, "atom name request wire size");

typedef struct WireAtomHandleRequest {
    WineBridgeRequestHeader header;
    uint32_t atom;
} WireAtomHandleRequest;
_Static_assert(sizeof(WireAtomHandleRequest) == 16, "atom handle request wire size");

typedef struct WireAtomHandleReply {
    WineBridgeReplyHeader header;
    uint32_t atom;
    uint32_t padding;
} WireAtomHandleReply;
_Static_assert(sizeof(WireAtomHandleReply) == 16, "atom handle reply wire size");

typedef struct WireAtomInformationReply {
    WineBridgeReplyHeader header;
    int32_t count;
    int32_t pinned;
    uint32_t total;
    uint32_t padding;
} WireAtomInformationReply;
_Static_assert(sizeof(WireAtomInformationReply) == 24, "get_atom_information_reply wire size");

typedef struct WireUserAtomNameReply {
    WineBridgeReplyHeader header;
    uint32_t total;
    uint32_t padding;
} WireUserAtomNameReply;
_Static_assert(sizeof(WireUserAtomNameReply) == 16, "get_user_atom_name_reply wire size");
_Static_assert(sizeof(WireSetWinstationMonitorsRequest) == 16, "set_winstation_monitors_request wire size");

typedef struct WireSetWinstationMonitorsReply {
    WineBridgeReplyHeader header;
    uint64_t serial;
} WireSetWinstationMonitorsReply;
_Static_assert(sizeof(WireSetWinstationMonitorsReply) == 16, "set_winstation_monitors_reply wire size");
_Static_assert(sizeof(WireGetWindowListRequest) == 32, "get_window_list_request wire size");

typedef struct WireGetWindowListReply {
    WineBridgeReplyHeader header;
    uint32_t count;
    uint32_t padding;
} WireGetWindowListReply;
_Static_assert(sizeof(WireGetWindowListReply) == 16, "get_window_list_reply wire size");

typedef struct WireSetCaretWindowRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
    int32_t width;
    int32_t height;
} WireSetCaretWindowRequest;

typedef struct WireSetForegroundWindowRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
    int32_t internal;
    uint32_t padding;
} WireSetForegroundWindowRequest;
_Static_assert(sizeof(WireSetForegroundWindowRequest) == 24, "set_foreground_window_request wire size");

typedef struct WireSetForegroundWindowReply {
    WineBridgeReplyHeader header;
    uint32_t previous;
    int32_t notify_previous;
    int32_t notify_new;
    uint32_t padding;
} WireSetForegroundWindowReply;

typedef struct WireSetInputWindowRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
} WireSetInputWindowRequest;
_Static_assert(sizeof(WireSetInputWindowRequest) == 16, "set_focus_window and set_active_window request wire size");

typedef struct WireSetInputWindowReply {
    WineBridgeReplyHeader header;
    uint32_t previous;
    uint32_t padding;
} WireSetInputWindowReply;
_Static_assert(sizeof(WireSetInputWindowReply) == 16, "set_focus_window and set_active_window reply wire size");
_Static_assert(sizeof(WireSetForegroundWindowReply) == 24, "set_foreground_window_reply wire size");

typedef struct WireSetCaptureWindowRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
    uint32_t flags;
    uint32_t padding;
} WireSetCaptureWindowRequest;
_Static_assert(sizeof(WireSetCaptureWindowRequest) == 24, "set_capture_window_request wire size");

typedef struct WireSetCaptureWindowReply {
    WineBridgeReplyHeader header;
    uint32_t previous;
    uint32_t window;
} WireSetCaptureWindowReply;

typedef struct WireGetWindowLayeredInfoRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
} WireGetWindowLayeredInfoRequest;
_Static_assert(sizeof(WireGetWindowLayeredInfoRequest) == 16, "get_window_layered_info_request wire size");

typedef struct WireSetWindowLayeredInfoRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
    uint32_t color_key;
    uint32_t alpha;
    uint32_t flags;
    uint32_t padding;
} WireSetWindowLayeredInfoRequest;
_Static_assert(sizeof(WireSetWindowLayeredInfoRequest) == 32, "set_window_layered_info_request wire size");

typedef struct WireGetWindowLayeredInfoReply {
    WineBridgeReplyHeader header;
    uint32_t color_key;
    uint32_t alpha;
    uint32_t flags;
    uint32_t padding;
} WireGetWindowLayeredInfoReply;
_Static_assert(sizeof(WireGetWindowLayeredInfoReply) == 24, "get_window_layered_info_reply wire size");
_Static_assert(sizeof(WireSetCaptureWindowReply) == 16, "set_capture_window_reply wire size");
_Static_assert(sizeof(WireSetCaretWindowRequest) == 24, "set_caret_window_request wire size");

typedef struct WireSetCaretInfoRequest {
    WineBridgeRequestHeader header;
    uint32_t flags;
    uint32_t window;
    int32_t x;
    int32_t y;
    int32_t hide;
    int32_t state;
    uint32_t padding;
} WireSetCaretInfoRequest;
_Static_assert(sizeof(WireSetCaretInfoRequest) == 40, "set_caret_info_request wire size");

typedef struct WireCaretReply {
    WineBridgeReplyHeader header;
    uint32_t window;
    WireRectangle bounds;
    int32_t hide;
    int32_t state;
    uint32_t padding;
} WireCaretReply;
_Static_assert(sizeof(WireCaretReply) == 40, "caret reply wire size");

typedef struct WireAsyncData {
    uint32_t handle;
    uint32_t event;
    uint64_t iosb;
    uint64_t user;
    uint64_t apc;
    uint64_t apc_context;
} WireAsyncData;

typedef struct WireObjectAttributes {
    uint32_t rootdir;
    uint32_t attributes;
    uint32_t sd_len;
    uint32_t name_len;
} WireObjectAttributes;

typedef struct WireObjLocator {
    uint64_t id;
    uint64_t offset;
} WireObjLocator;

typedef struct WireNewThreadRequest {
    WineBridgeRequestHeader header;
    uint32_t process;
    uint32_t access;
    uint32_t flags;
    int32_t request_fd;
    int32_t is_system;
} WireNewThreadRequest;
_Static_assert(sizeof(WireNewThreadRequest) == 32, "new_thread_request wire size");

typedef struct WireNewThreadReply {
    WineBridgeReplyHeader header;
    uint32_t tid;
    uint32_t handle;
} WireNewThreadReply;
_Static_assert(sizeof(WireNewThreadReply) == 16, "new_thread_reply wire size");

typedef struct WireTerminateProcessRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    int32_t exit_code;
    char pad_20[4];
} WireTerminateProcessRequest;
_Static_assert(sizeof(WireTerminateProcessRequest) == 24, "terminate_process_request wire size");

typedef struct WireTerminateProcessReply {
    WineBridgeReplyHeader header;
    int32_t self;
    char pad_12[4];
} WireTerminateProcessReply;
_Static_assert(sizeof(WireTerminateProcessReply) == 16, "terminate_process_reply wire size");

typedef struct WireTerminateThreadRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    int32_t exit_code;
    char pad_20[4];
} WireTerminateThreadRequest;
_Static_assert(sizeof(WireTerminateThreadRequest) == 24, "terminate_thread_request wire size");

typedef struct WireTerminateThreadReply {
    WineBridgeReplyHeader header;
    int32_t self;
    char pad_12[4];
} WireTerminateThreadReply;
_Static_assert(sizeof(WireTerminateThreadReply) == 16, "terminate_thread_reply wire size");

typedef struct WireGetProcessInfoRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireGetProcessInfoRequest;
_Static_assert(sizeof(WireGetProcessInfoRequest) == 16, "get_process_info_request wire size");

typedef struct WireGetProcessInfoReply {
    WineBridgeReplyHeader header;
    uint32_t pid;
    uint32_t ppid;
    uint64_t affinity;
    uint64_t peb;
    int64_t start_time;
    int64_t end_time;
    uint32_t session_id;
    int32_t exit_code;
    uint16_t priority;
    uint16_t base_priority;
    uint16_t disable_boost;
    uint16_t machine;
} WireGetProcessInfoReply;
_Static_assert(sizeof(WireGetProcessInfoReply) == 64, "get_process_info_reply wire size");

typedef struct WireListProcessesRequest {
    WineBridgeRequestHeader header;
    uint32_t padding;
} WireListProcessesRequest;
_Static_assert(sizeof(WireListProcessesRequest) == 16, "list_processes_request wire size");

typedef struct WireListProcessesReply {
    WineBridgeReplyHeader header;
    uint32_t info_size;
    int32_t process_count;
    int32_t total_thread_count;
    uint32_t total_name_len;
} WireListProcessesReply;
_Static_assert(sizeof(WireListProcessesReply) == 24, "list_processes_reply wire size");

typedef struct WireProcessInfo {
    int64_t start_time;
    uint32_t name_len;
    int32_t thread_count;
    int32_t priority;
    uint32_t pid;
    uint32_t parent_pid;
    uint32_t session_id;
    int32_t handle_count;
    int32_t unix_pid;
} WireProcessInfo;
_Static_assert(sizeof(WireProcessInfo) == 40, "process_info wire size");

typedef struct WireThreadInfo {
    int64_t start_time;
    uint32_t tid;
    int32_t base_priority;
    int32_t current_priority;
    int32_t unix_tid;
    uint64_t teb;
    uint64_t entry_point;
} WireThreadInfo;
_Static_assert(sizeof(WireThreadInfo) == 40, "thread_info wire size");

typedef struct WireGetProcessDebugInfoReply {
    WineBridgeReplyHeader header;
    uint32_t debug;
    int32_t debug_children;
} WireGetProcessDebugInfoReply;
_Static_assert(sizeof(WireGetProcessDebugInfoReply) == 16, "get_process_debug_info_reply wire size");

typedef struct WireGetObjectInfoReply {
    WineBridgeReplyHeader header;
    uint32_t access;
    uint32_t reference_count;
    uint32_t handle_count;
    uint32_t padding;
} WireGetObjectInfoReply;
_Static_assert(sizeof(WireGetObjectInfoReply) == 24, "get_object_info_reply wire size");

typedef struct WireDuplicateHandleRequest {
    WineBridgeRequestHeader header;
    uint32_t source_process;
    uint32_t source_handle;
    uint32_t destination_process;
    uint32_t access;
    uint32_t attributes;
    uint32_t options;
    uint32_t padding;
} WireDuplicateHandleRequest;
_Static_assert(sizeof(WireDuplicateHandleRequest) == 40, "dup_handle_request wire size");

typedef struct WireDuplicateHandleReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    uint32_t padding;
} WireDuplicateHandleReply;
_Static_assert(sizeof(WireDuplicateHandleReply) == 16, "dup_handle_reply wire size");

typedef struct WireCompareObjectsRequest {
    WineBridgeRequestHeader header;
    uint32_t first;
    uint32_t second;
    uint32_t padding;
} WireCompareObjectsRequest;
_Static_assert(sizeof(WireCompareObjectsRequest) == 24, "compare_objects_request wire size");

typedef struct WireGetThreadInfoRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint32_t access;
    char pad_20[4];
} WireGetThreadInfoRequest;
_Static_assert(sizeof(WireGetThreadInfoRequest) == 24, "get_thread_info_request wire size");

typedef struct WireGetThreadInfoReply {
    WineBridgeReplyHeader header;
    uint32_t pid;
    uint32_t tid;
    uint64_t teb;
    uint64_t entry_point;
    uint64_t affinity;
    int32_t exit_code;
    int32_t priority;
    int32_t base_priority;
    int32_t suspend_count;
    uint32_t flags;
    uint32_t desc_len;
} WireGetThreadInfoReply;
_Static_assert(sizeof(WireGetThreadInfoReply) == 64, "get_thread_info_reply wire size");

typedef struct WireSuspendThreadRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireSuspendThreadRequest;
_Static_assert(sizeof(WireSuspendThreadRequest) == 16, "suspend_thread_request wire size");

typedef struct WireSuspendThreadReply {
    WineBridgeReplyHeader header;
    int32_t count;
    char pad_12[4];
} WireSuspendThreadReply;
_Static_assert(sizeof(WireSuspendThreadReply) == 16, "suspend_thread_reply wire size");

typedef struct WireResumeThreadRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireResumeThreadRequest;
_Static_assert(sizeof(WireResumeThreadRequest) == 16, "resume_thread_request wire size");

typedef struct WireResumeThreadReply {
    WineBridgeReplyHeader header;
    int32_t count;
    char pad_12[4];
} WireResumeThreadReply;
_Static_assert(sizeof(WireResumeThreadReply) == 16, "resume_thread_reply wire size");

typedef struct WireCloseHandleRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireCloseHandleRequest;
_Static_assert(sizeof(WireCloseHandleRequest) == 16, "close_handle_request wire size");

typedef struct WireCloseHandleReply {
    WineBridgeReplyHeader header;
} WireCloseHandleReply;

typedef struct WireOpenProcessRequest {
    WineBridgeRequestHeader header;
    uint32_t pid;
    uint32_t access;
    uint32_t attributes;
} WireOpenProcessRequest;
_Static_assert(sizeof(WireOpenProcessRequest) == 24, "open_process_request wire size");

typedef struct WireOpenProcessReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    char pad_12[4];
} WireOpenProcessReply;
_Static_assert(sizeof(WireOpenProcessReply) == 16, "open_process_reply wire size");

typedef struct WireOpenThreadRequest {
    WineBridgeRequestHeader header;
    uint32_t tid;
    uint32_t access;
    uint32_t attributes;
} WireOpenThreadRequest;
_Static_assert(sizeof(WireOpenThreadRequest) == 24, "open_thread_request wire size");

typedef struct WireOpenThreadReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    char pad_12[4];
} WireOpenThreadReply;
_Static_assert(sizeof(WireOpenThreadReply) == 16, "open_thread_reply wire size");

typedef struct WireSelectRequest {
    WineBridgeRequestHeader header;
    int32_t flags;
    uint64_t cookie;
    int64_t timeout;
    uint32_t size;
    uint32_t prev_apc;
} WireSelectRequest;
_Static_assert(sizeof(WireSelectRequest) == 40, "select_request wire size");

typedef struct WireSelectReply {
    WineBridgeReplyHeader header;
    uint32_t apc_handle;
    int32_t signaled;
} WireSelectReply;
_Static_assert(sizeof(WireSelectReply) == 16, "select_reply wire size");

typedef struct WireCreateEventRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
    int32_t manual_reset;
    int32_t initial_state;
} WireCreateEventRequest;
_Static_assert(sizeof(WireCreateEventRequest) == 24, "create_event_request wire size");

typedef struct WireCreateEventReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    char pad_12[4];
} WireCreateEventReply;
_Static_assert(sizeof(WireCreateEventReply) == 16, "create_event_reply wire size");

typedef struct WireEventOpRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    int32_t op;
    char pad_20[4];
} WireEventOpRequest;
_Static_assert(sizeof(WireEventOpRequest) == 24, "event_op_request wire size");

typedef struct WireEventOpReply {
    WineBridgeReplyHeader header;
    int32_t state;
    char pad_12[4];
} WireEventOpReply;
_Static_assert(sizeof(WireEventOpReply) == 16, "event_op_reply wire size");

typedef struct WireQueryEventRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireQueryEventRequest;
_Static_assert(sizeof(WireQueryEventRequest) == 16, "query_event_request wire size");

typedef struct WireQueryEventReply {
    WineBridgeReplyHeader header;
    int32_t manual_reset;
    int32_t state;
} WireQueryEventReply;
_Static_assert(sizeof(WireQueryEventReply) == 16, "query_event_reply wire size");

typedef struct WireOpenEventRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
    uint32_t attributes;
    uint32_t rootdir;
} WireOpenEventRequest;
_Static_assert(sizeof(WireOpenEventRequest) == 24, "open_event_request wire size");

typedef struct WireOpenEventReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    char pad_12[4];
} WireOpenEventReply;
_Static_assert(sizeof(WireOpenEventReply) == 16, "open_event_reply wire size");

typedef struct WireCreateKeyedEventRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
} WireCreateKeyedEventRequest;
_Static_assert(sizeof(WireCreateKeyedEventRequest) == 16, "create_keyed_event_request wire size");

typedef struct WireCreateKeyedEventReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    char pad_12[4];
} WireCreateKeyedEventReply;
_Static_assert(sizeof(WireCreateKeyedEventReply) == 16, "create_keyed_event_reply wire size");

typedef struct WireOpenKeyedEventRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
    uint32_t attributes;
    uint32_t rootdir;
} WireOpenKeyedEventRequest;
_Static_assert(sizeof(WireOpenKeyedEventRequest) == 24, "open_keyed_event_request wire size");

typedef struct WireOpenKeyedEventReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    char pad_12[4];
} WireOpenKeyedEventReply;
_Static_assert(sizeof(WireOpenKeyedEventReply) == 16, "open_keyed_event_reply wire size");

typedef struct WireCreateMutexRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
    int32_t owned;
    char pad_20[4];
} WireCreateMutexRequest;
_Static_assert(sizeof(WireCreateMutexRequest) == 24, "create_mutex_request wire size");

typedef struct WireCreateMutexReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    char pad_12[4];
} WireCreateMutexReply;
_Static_assert(sizeof(WireCreateMutexReply) == 16, "create_mutex_reply wire size");

typedef struct WireReleaseMutexRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireReleaseMutexRequest;
_Static_assert(sizeof(WireReleaseMutexRequest) == 16, "release_mutex_request wire size");

typedef struct WireReleaseMutexReply {
    WineBridgeReplyHeader header;
    uint32_t prev_count;
    char pad_12[4];
} WireReleaseMutexReply;
_Static_assert(sizeof(WireReleaseMutexReply) == 16, "release_mutex_reply wire size");

typedef struct WireOpenMutexRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
    uint32_t attributes;
    uint32_t rootdir;
} WireOpenMutexRequest;
_Static_assert(sizeof(WireOpenMutexRequest) == 24, "open_mutex_request wire size");

typedef struct WireOpenMutexReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    char pad_12[4];
} WireOpenMutexReply;
_Static_assert(sizeof(WireOpenMutexReply) == 16, "open_mutex_reply wire size");

typedef struct WireQueryMutexRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireQueryMutexRequest;
_Static_assert(sizeof(WireQueryMutexRequest) == 16, "query_mutex_request wire size");

typedef struct WireQueryMutexReply {
    WineBridgeReplyHeader header;
    uint32_t count;
    int32_t owned;
    int32_t abandoned;
    char pad_20[4];
} WireQueryMutexReply;
_Static_assert(sizeof(WireQueryMutexReply) == 24, "query_mutex_reply wire size");

typedef struct WireCreateSemaphoreRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
    uint32_t initial;
    uint32_t max;
} WireCreateSemaphoreRequest;
_Static_assert(sizeof(WireCreateSemaphoreRequest) == 24, "create_semaphore_request wire size");

typedef struct WireCreateSemaphoreReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    char pad_12[4];
} WireCreateSemaphoreReply;
_Static_assert(sizeof(WireCreateSemaphoreReply) == 16, "create_semaphore_reply wire size");

typedef struct WireReleaseSemaphoreRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint32_t count;
    char pad_20[4];
} WireReleaseSemaphoreRequest;
_Static_assert(sizeof(WireReleaseSemaphoreRequest) == 24, "release_semaphore_request wire size");

typedef struct WireReleaseSemaphoreReply {
    WineBridgeReplyHeader header;
    uint32_t prev_count;
    char pad_12[4];
} WireReleaseSemaphoreReply;
_Static_assert(sizeof(WireReleaseSemaphoreReply) == 16, "release_semaphore_reply wire size");

typedef struct WireQuerySemaphoreRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireQuerySemaphoreRequest;
_Static_assert(sizeof(WireQuerySemaphoreRequest) == 16, "query_semaphore_request wire size");

typedef struct WireQuerySemaphoreReply {
    WineBridgeReplyHeader header;
    uint32_t current;
    uint32_t max;
} WireQuerySemaphoreReply;
_Static_assert(sizeof(WireQuerySemaphoreReply) == 16, "query_semaphore_reply wire size");

typedef struct WireOpenSemaphoreRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
    uint32_t attributes;
    uint32_t rootdir;
} WireOpenSemaphoreRequest;
_Static_assert(sizeof(WireOpenSemaphoreRequest) == 24, "open_semaphore_request wire size");

typedef struct WireOpenSemaphoreReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    char pad_12[4];
} WireOpenSemaphoreReply;
_Static_assert(sizeof(WireOpenSemaphoreReply) == 16, "open_semaphore_reply wire size");

typedef struct WireCreateFileRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
    uint32_t sharing;
    int32_t create;
    uint32_t options;
    uint32_t attrs;
} WireCreateFileRequest;
_Static_assert(sizeof(WireCreateFileRequest) == 32, "create_file_request wire size");

typedef struct WireCreateFileReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    char pad_12[4];
} WireCreateFileReply;
_Static_assert(sizeof(WireCreateFileReply) == 16, "create_file_reply wire size");

typedef struct WireOpenFileObjectRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
    uint32_t attributes;
    uint32_t rootdir;
    uint32_t sharing;
    uint32_t options;
    uint64_t async_user;
} WireOpenFileObjectRequest;
_Static_assert(sizeof(WireOpenFileObjectRequest) == 40, "open_file_object_request wire size");

typedef struct WireOpenFileObjectReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    uint32_t wait;
} WireOpenFileObjectReply;
_Static_assert(sizeof(WireOpenFileObjectReply) == 16, "open_file_object_reply wire size");

typedef struct WireGetHandleUnixNameRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireGetHandleUnixNameRequest;
_Static_assert(sizeof(WireGetHandleUnixNameRequest) == 16, "get_handle_unix_name_request wire size");

typedef struct WireGetHandleUnixNameReply {
    WineBridgeReplyHeader header;
    uint32_t name_length;
    uint32_t reserved;
} WireGetHandleUnixNameReply;
_Static_assert(sizeof(WireGetHandleUnixNameReply) == 16, "get_handle_unix_name_reply wire size");

typedef struct WireGetHandleFdRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireGetHandleFdRequest;
_Static_assert(sizeof(WireGetHandleFdRequest) == 16, "get_handle_fd_request wire size");

typedef struct WireGetHandleFdReply {
    WineBridgeReplyHeader header;
    int32_t type;
    int32_t cacheable;
    uint32_t access;
    uint32_t options;
} WireGetHandleFdReply;
_Static_assert(sizeof(WireGetHandleFdReply) == 24, "get_handle_fd_reply wire size");

typedef struct WireRecvSocketRequest {
    WineBridgeRequestHeader header;
    int32_t oob;
    WireAsyncData async;
    int32_t force_async;
    char pad_60[4];
} WireRecvSocketRequest;
_Static_assert(sizeof(WireRecvSocketRequest) == 64, "recv_socket_request wire size");

typedef struct WireRecvSocketReply {
    WineBridgeReplyHeader header;
    uint32_t wait;
    uint32_t options;
    int32_t nonblocking;
    char pad_20[4];
} WireRecvSocketReply;
_Static_assert(sizeof(WireRecvSocketReply) == 24, "recv_socket_reply wire size");

typedef struct WireSendSocketRequest {
    WineBridgeRequestHeader header;
    uint32_t flags;
    WireAsyncData async;
} WireSendSocketRequest;
_Static_assert(sizeof(WireSendSocketRequest) == 56, "send_socket_request wire size");

typedef struct WireSendSocketReply {
    WineBridgeReplyHeader header;
    uint32_t wait;
    uint32_t options;
    int32_t nonblocking;
    char pad_20[4];
} WireSendSocketReply;
_Static_assert(sizeof(WireSendSocketReply) == 24, "send_socket_reply wire size");

typedef struct WireSocketGetEventsRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint32_t event;
    char pad_20[4];
} WireSocketGetEventsRequest;
_Static_assert(sizeof(WireSocketGetEventsRequest) == 24, "socket_get_events_request wire size");

typedef struct WireSocketGetEventsReply {
    WineBridgeReplyHeader header;
    uint32_t flags;
    char pad_12[4];
} WireSocketGetEventsReply;
_Static_assert(sizeof(WireSocketGetEventsReply) == 16, "socket_get_events_reply wire size");

typedef struct WireCreateKeyRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
    uint32_t options;
    char pad_20[4];
} WireCreateKeyRequest;
_Static_assert(sizeof(WireCreateKeyRequest) == 24, "create_key_request wire size");

typedef struct WireCreateKeyReply {
    WineBridgeReplyHeader header;
    uint32_t hkey;
    char pad_12[4];
} WireCreateKeyReply;
_Static_assert(sizeof(WireCreateKeyReply) == 16, "create_key_reply wire size");

typedef struct WireOpenKeyRequest {
    WineBridgeRequestHeader header;
    uint32_t parent;
    uint32_t access;
    uint32_t attributes;
} WireOpenKeyRequest;
_Static_assert(sizeof(WireOpenKeyRequest) == 24, "open_key_request wire size");

typedef struct WireOpenKeyReply {
    WineBridgeReplyHeader header;
    uint32_t hkey;
    char pad_12[4];
} WireOpenKeyReply;
_Static_assert(sizeof(WireOpenKeyReply) == 16, "open_key_reply wire size");

typedef struct WireDeleteKeyRequest {
    WineBridgeRequestHeader header;
    uint32_t hkey;
} WireDeleteKeyRequest;
_Static_assert(sizeof(WireDeleteKeyRequest) == 16, "delete_key_request wire size");

typedef struct WireDeleteKeyReply {
    WineBridgeReplyHeader header;
} WireDeleteKeyReply;

typedef struct WireEnumKeyRequest {
    WineBridgeRequestHeader header;
    uint32_t hkey;
    int32_t index;
    uint32_t info_class;
} WireEnumKeyRequest;
_Static_assert(sizeof(WireEnumKeyRequest) == 24, "enum_key_request wire size");

typedef struct WireEnumKeyReply {
    WineBridgeReplyHeader header;
    uint32_t subkeys;
    uint32_t max_subkey;
    uint32_t max_class;
    uint32_t values;
    uint32_t max_value;
    uint32_t max_data;
    uint64_t modif;
    uint32_t total;
    uint32_t namelen;
} WireEnumKeyReply;
_Static_assert(sizeof(WireEnumKeyReply) == 48, "enum_key_reply wire size");

typedef struct WireSetKeyValueRequest {
    WineBridgeRequestHeader header;
    uint32_t hkey;
    int32_t type;
    uint32_t namelen;
} WireSetKeyValueRequest;
_Static_assert(sizeof(WireSetKeyValueRequest) == 24, "set_key_value_request wire size");

typedef struct WireSetKeyValueReply {
    WineBridgeReplyHeader header;
} WireSetKeyValueReply;

typedef struct WireGetKeyValueRequest {
    WineBridgeRequestHeader header;
    uint32_t hkey;
} WireGetKeyValueRequest;
_Static_assert(sizeof(WireGetKeyValueRequest) == 16, "get_key_value_request wire size");

typedef struct WireGetKeyValueReply {
    WineBridgeReplyHeader header;
    int32_t type;
    uint32_t total;
} WireGetKeyValueReply;
_Static_assert(sizeof(WireGetKeyValueReply) == 16, "get_key_value_reply wire size");

typedef WireEnumKeyRequest WireEnumKeyValueRequest;

typedef struct WireEnumKeyValueReply {
    WineBridgeReplyHeader header;
    uint32_t type;
    uint32_t total;
    uint32_t namelen;
    char pad_20[4];
} WireEnumKeyValueReply;
_Static_assert(sizeof(WireEnumKeyValueReply) == 24, "enum_key_value_reply wire size");

typedef struct WireDeleteKeyValueRequest {
    WineBridgeRequestHeader header;
    uint32_t hkey;
} WireDeleteKeyValueRequest;
_Static_assert(sizeof(WireDeleteKeyValueRequest) == 16, "delete_key_value_request wire size");

typedef struct WireDeleteKeyValueReply {
    WineBridgeReplyHeader header;
} WireDeleteKeyValueReply;

typedef struct WireCreateTimerRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
    int32_t manual;
    char pad_20[4];
} WireCreateTimerRequest;
_Static_assert(sizeof(WireCreateTimerRequest) == 24, "create_timer_request wire size");

typedef struct WireCreateTimerReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    char pad_12[4];
} WireCreateTimerReply;
_Static_assert(sizeof(WireCreateTimerReply) == 16, "create_timer_reply wire size");

typedef struct WireOpenTimerRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
    uint32_t attributes;
    uint32_t rootdir;
} WireOpenTimerRequest;
_Static_assert(sizeof(WireOpenTimerRequest) == 24, "open_timer_request wire size");

typedef struct WireOpenTimerReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    char pad_12[4];
} WireOpenTimerReply;
_Static_assert(sizeof(WireOpenTimerReply) == 16, "open_timer_reply wire size");

typedef struct WireSetTimerRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    int64_t expire;
    uint64_t callback;
    uint64_t arg;
    int32_t period;
    char pad_44[4];
} WireSetTimerRequest;
_Static_assert(sizeof(WireSetTimerRequest) == 48, "set_timer_request wire size");

typedef struct WireSetTimerReply {
    WineBridgeReplyHeader header;
    int32_t signaled;
    char pad_12[4];
} WireSetTimerReply;
_Static_assert(sizeof(WireSetTimerReply) == 16, "set_timer_reply wire size");

typedef struct WireCancelTimerRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireCancelTimerRequest;
_Static_assert(sizeof(WireCancelTimerRequest) == 16, "cancel_timer_request wire size");

typedef struct WireCancelTimerReply {
    WineBridgeReplyHeader header;
    int32_t signaled;
    char pad_12[4];
} WireCancelTimerReply;
_Static_assert(sizeof(WireCancelTimerReply) == 16, "cancel_timer_reply wire size");

typedef struct WireGetTimerInfoRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireGetTimerInfoRequest;
_Static_assert(sizeof(WireGetTimerInfoRequest) == 16, "get_timer_info_request wire size");

typedef struct WireGetTimerInfoReply {
    WineBridgeReplyHeader header;
    int64_t when;
    int32_t signaled;
    char pad_20[4];
} WireGetTimerInfoReply;
_Static_assert(sizeof(WireGetTimerInfoReply) == 24, "get_timer_info_reply wire size");

typedef struct WireGetMsgQueueHandleRequest {
    WineBridgeRequestHeader header;
    char pad_12[4];
} WireGetMsgQueueHandleRequest;
_Static_assert(sizeof(WireGetMsgQueueHandleRequest) == 16, "get_msg_queue_handle_request wire size");

typedef struct WireGetMsgQueueHandleReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    uint32_t idle_event;
} WireGetMsgQueueHandleReply;
_Static_assert(sizeof(WireGetMsgQueueHandleReply) == 16, "get_msg_queue_handle_reply wire size");

typedef struct WireSetQueueMaskRequest {
    WineBridgeRequestHeader header;
    uint32_t wake_mask;
    uint32_t changed_mask;
    int32_t poll_events;
} WireSetQueueMaskRequest;
_Static_assert(sizeof(WireSetQueueMaskRequest) == 24, "set_queue_mask_request wire size");

typedef struct WireSetQueueMaskReply {
    WineBridgeReplyHeader header;
    uint32_t wake_bits;
    uint32_t changed_bits;
} WireSetQueueMaskReply;
_Static_assert(sizeof(WireSetQueueMaskReply) == 16, "set_queue_mask_reply wire size");

typedef struct WireGetQueueStatusRequest {
    WineBridgeRequestHeader header;
    uint32_t clear_bits;
} WireGetQueueStatusRequest;
_Static_assert(sizeof(WireGetQueueStatusRequest) == 16, "get_queue_status_request wire size");

typedef struct WireGetQueueStatusReply {
    WineBridgeReplyHeader header;
    uint32_t wake_bits;
    uint32_t changed_bits;
} WireGetQueueStatusReply;
_Static_assert(sizeof(WireGetQueueStatusReply) == 16, "get_queue_status_reply wire size");

typedef struct WireSendMessageRequest {
    WineBridgeRequestHeader header;
    uint32_t id;
    int32_t type;
    int32_t flags;
    uint32_t win;
    uint32_t msg;
    uint64_t wparam;
    uint64_t lparam;
    int64_t timeout;
} WireSendMessageRequest;
_Static_assert(sizeof(WireSendMessageRequest) == 56, "send_message_request wire size");

typedef struct WireSendMessageReply {
    WineBridgeReplyHeader header;
} WireSendMessageReply;

typedef struct WirePostQuitMessageRequest {
    WineBridgeRequestHeader header;
    int32_t exit_code;
} WirePostQuitMessageRequest;
_Static_assert(sizeof(WirePostQuitMessageRequest) == 16, "post_quit_message_request wire size");

typedef struct WirePostQuitMessageReply {
    WineBridgeReplyHeader header;
} WirePostQuitMessageReply;

typedef struct WireGetMessageRequest {
    WineBridgeRequestHeader header;
    uint32_t flags;
    uint32_t get_win;
    uint32_t get_first;
    uint32_t get_last;
    uint32_t hw_id;
    uint32_t wake_mask;
    uint32_t changed_mask;
    uint32_t internal;
    char pad_44[4];
} WireGetMessageRequest;
_Static_assert(sizeof(WireGetMessageRequest) == 48, "get_message_request wire size");

typedef struct WireGetMessageReply {
    WineBridgeReplyHeader header;
    uint32_t win;
    uint32_t msg;
    uint64_t wparam;
    uint64_t lparam;
    int32_t type;
    int32_t x;
    int32_t y;
    uint32_t time;
    uint32_t total;
    char pad_52[4];
} WireGetMessageReply;
_Static_assert(sizeof(WireGetMessageReply) == 56, "get_message_reply wire size");

typedef struct WireReplyMessageRequest {
    WineBridgeRequestHeader header;
    int32_t remove;
    uint64_t result;
} WireReplyMessageRequest;
_Static_assert(sizeof(WireReplyMessageRequest) == 24, "reply_message_request wire size");

typedef struct WireGetMessageResultRequest {
    WineBridgeRequestHeader header;
    int32_t cancel;
} WireGetMessageResultRequest;
_Static_assert(sizeof(WireGetMessageResultRequest) == 16, "get_message_reply_request wire size");

typedef struct WireGetMessageResultReply {
    WineBridgeReplyHeader header;
    uint64_t result;
} WireGetMessageResultReply;
_Static_assert(sizeof(WireGetMessageResultReply) == 16, "get_message_reply_reply wire size");

typedef struct WireSetWinTimerRequest {
    WineBridgeRequestHeader header;
    uint32_t win, msg, rate;
    uint64_t id, lparam;
} WireSetWinTimerRequest;
_Static_assert(sizeof(WireSetWinTimerRequest) == 40 && offsetof(WireSetWinTimerRequest, id) == 24,
               "set_win_timer_request wire layout");

typedef struct WireSetWinTimerReply {
    WineBridgeReplyHeader header;
    uint64_t id;
} WireSetWinTimerReply;
_Static_assert(sizeof(WireSetWinTimerReply) == 16, "set_win_timer_reply wire size");

typedef struct WireKillWinTimerRequest {
    WineBridgeRequestHeader header;
    uint32_t win;
    uint64_t id;
    uint32_t msg, padding;
} WireKillWinTimerRequest;
_Static_assert(sizeof(WireKillWinTimerRequest) == 32 && offsetof(WireKillWinTimerRequest, msg) == 24,
               "kill_win_timer_request wire layout");

typedef struct WireRegisterAsyncRequest {
    WineBridgeRequestHeader header;
    int32_t type;
    WireAsyncData async;
    int32_t count;
    char pad_60[4];
} WireRegisterAsyncRequest;
_Static_assert(sizeof(WireRegisterAsyncRequest) == 64, "register_async_request wire size");

typedef struct WireRegisterAsyncReply {
    WineBridgeReplyHeader header;
} WireRegisterAsyncReply;

typedef struct WireCancelAsyncRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint64_t iosb;
    int32_t only_thread;
    char pad_28[4];
} WireCancelAsyncRequest;
_Static_assert(sizeof(WireCancelAsyncRequest) == 32, "cancel_async_request wire size");

typedef struct WireCancelAsyncReply {
    WineBridgeReplyHeader header;
    uint32_t cancel_handle;
    char pad_12[4];
} WireCancelAsyncReply;
_Static_assert(sizeof(WireCancelAsyncReply) == 16, "cancel_async_reply wire size");

typedef struct WireReadRequest {
    WineBridgeRequestHeader header;
    char pad_12[4];
    WireAsyncData async;
    uint64_t pos;
} WireReadRequest;
_Static_assert(sizeof(WireReadRequest) == 64, "read_request wire size");

typedef struct WireGetAsyncResultRequest {
    WineBridgeRequestHeader header;
    uint32_t padding;
    uint64_t user_arg;
} WireGetAsyncResultRequest;
_Static_assert(sizeof(WireGetAsyncResultRequest) == 24, "get_async_result_request wire size");

typedef struct WireReadReply {
    WineBridgeReplyHeader header;
    uint32_t wait;
    uint32_t options;
} WireReadReply;
_Static_assert(sizeof(WireReadReply) == 16, "read_reply wire size");

typedef struct WireWriteRequest {
    WineBridgeRequestHeader header;
    char pad_12[4];
    WireAsyncData async;
    uint64_t pos;
} WireWriteRequest;
_Static_assert(sizeof(WireWriteRequest) == 64, "write_request wire size");

typedef struct WireWriteReply {
    WineBridgeReplyHeader header;
    uint32_t wait;
    uint32_t options;
    uint32_t size;
    char pad_20[4];
} WireWriteReply;
_Static_assert(sizeof(WireWriteReply) == 24, "write_reply wire size");

typedef struct WireIoctlRequest {
    WineBridgeRequestHeader header;
    uint32_t code;
    WireAsyncData async;
} WireIoctlRequest;
_Static_assert(sizeof(WireIoctlRequest) == 56, "ioctl_request wire size");

typedef struct WireIoctlReply {
    WineBridgeReplyHeader header;
    uint32_t wait;
    uint32_t options;
} WireIoctlReply;
_Static_assert(sizeof(WireIoctlReply) == 16, "ioctl_reply wire size");

typedef struct WireSetFdDispositionRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint32_t flags;
    char pad_20[4];
} WireSetFdDispositionRequest;
_Static_assert(sizeof(WireSetFdDispositionRequest) == 24, "set_fd_disp_info_request wire size");

typedef struct WireSetFdNameRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint32_t root;
    uint32_t name_length;
    int32_t link;
    uint32_t flags;
} WireSetFdNameRequest;
_Static_assert(sizeof(WireSetFdNameRequest) == 32, "set_fd_name_info_request wire size");

typedef struct WireCreateNamedPipeRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
    uint32_t options;
    uint32_t sharing;
    uint32_t disposition;
    uint32_t maxinstances;
    uint32_t outsize;
    uint32_t insize;
    int64_t timeout;
    uint32_t flags;
    char pad_52[4];
} WireCreateNamedPipeRequest;
_Static_assert(sizeof(WireCreateNamedPipeRequest) == 56, "create_named_pipe_request wire size");

typedef struct WireCreateNamedPipeReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    int32_t created;
} WireCreateNamedPipeReply;
_Static_assert(sizeof(WireCreateNamedPipeReply) == 16, "create_named_pipe_reply wire size");

typedef struct WireSetNamedPipeInfoRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint32_t flags;
    char pad_20[4];
} WireSetNamedPipeInfoRequest;
_Static_assert(sizeof(WireSetNamedPipeInfoRequest) == 24, "set_named_pipe_info_request wire size");

typedef struct WireSetNamedPipeInfoReply {
    WineBridgeReplyHeader header;
} WireSetNamedPipeInfoReply;

typedef struct WireCreateWindowRequest {
    WineBridgeRequestHeader header;
    uint32_t parent;
    uint32_t owner;
    uint32_t atom;
    uint64_t class_instance;
    uint64_t instance;
    uint32_t dpi_context;
    uint32_t style;
    uint32_t ex_style;
    uint32_t ansi;
    WireRatio dpi;
    WireRatio raw_dpi;
} WireCreateWindowRequest;
_Static_assert(sizeof(WireCreateWindowRequest) == 64, "create_window_request wire size");

typedef struct WireCreateWindowReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    uint32_t parent;
    uint32_t owner;
    char pad_20[4];
    uint64_t class_ptr;
} WireCreateWindowReply;
_Static_assert(sizeof(WireCreateWindowReply) == 32, "create_window_reply wire size");

typedef struct WireDestroyWindowRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireDestroyWindowRequest;
_Static_assert(sizeof(WireDestroyWindowRequest) == 16, "destroy_window_request wire size");

typedef struct WireDestroyWindowReply {
    WineBridgeReplyHeader header;
} WireDestroyWindowReply;

typedef struct WireGetWindowsAtPointRequest {
    WineBridgeRequestHeader header;
    uint32_t parent;
    int32_t x, y;
    WireRatio dpi;
    uint32_t reserved;
} WireGetWindowsAtPointRequest;
_Static_assert(sizeof(WireGetWindowsAtPointRequest) == 32, "get_window_children_from_point_request wire size");

typedef struct WireGetWindowsAtPointReply {
    WineBridgeReplyHeader header;
    int32_t count;
    uint32_t reserved;
} WireGetWindowsAtPointReply;
_Static_assert(sizeof(WireGetWindowsAtPointReply) == 16, "get_window_children_from_point_reply wire size");

typedef struct WireGetWindowTreeRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireGetWindowTreeRequest;
_Static_assert(sizeof(WireGetWindowTreeRequest) == 16, "get_window_tree_request wire size");

typedef struct WireGetWindowTreeReply {
    WineBridgeReplyHeader header;
    uint32_t parent;
    uint32_t owner;
    uint32_t next_sibling;
    uint32_t prev_sibling;
    uint32_t first_sibling;
    uint32_t last_sibling;
    uint32_t first_child;
    uint32_t last_child;
} WireGetWindowTreeReply;
_Static_assert(sizeof(WireGetWindowTreeReply) == 40, "get_window_tree_reply wire size");

typedef struct WireSetWindowPosRequest {
    WineBridgeRequestHeader header;
    uint16_t swp_flags;
    uint16_t paint_flags;
    uint32_t handle;
    uint32_t previous;
    WireRectangle window;
    WireRectangle client;
} WireSetWindowPosRequest;
_Static_assert(sizeof(WireSetWindowPosRequest) == 56, "set_window_pos_request wire size");

typedef struct WireSetWindowPosReply {
    WineBridgeReplyHeader header;
    uint32_t new_style;
    uint32_t new_ex_style;
    uint32_t surface_win;
    char pad_20[4];
} WireSetWindowPosReply;
_Static_assert(sizeof(WireSetWindowPosReply) == 24, "set_window_pos_reply wire size");

typedef struct WireGetVisibleRegionRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
    uint32_t flags;
    char pad_20[4];
} WireGetVisibleRegionRequest;
_Static_assert(sizeof(WireGetVisibleRegionRequest) == 24, "get_visible_region_request wire size");

typedef struct WireGetVisibleRegionReply {
    WineBridgeReplyHeader header;
    uint32_t top_window;
    WireRectangle top_rectangle;
    WireRectangle window_rectangle;
    uint32_t paint_flags;
    uint32_t total_size;
    char pad_52[4];
} WireGetVisibleRegionReply;
_Static_assert(sizeof(WireGetVisibleRegionReply) == 56, "get_visible_region_reply wire size");

typedef struct WireCreateWinstationRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
    uint32_t flags;
    char pad_20[4];
} WireCreateWinstationRequest;
_Static_assert(sizeof(WireCreateWinstationRequest) == 24, "create_winstation_request wire size");

typedef struct WireCreateWinstationReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    char pad_12[4];
} WireCreateWinstationReply;
_Static_assert(sizeof(WireCreateWinstationReply) == 16, "create_winstation_reply wire size");

typedef struct WireOpenWinstationRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
    uint32_t attributes;
    uint32_t rootdir;
} WireOpenWinstationRequest;
_Static_assert(sizeof(WireOpenWinstationRequest) == 24, "open_winstation_request wire size");

typedef struct WireOpenWinstationReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    char pad_12[4];
} WireOpenWinstationReply;
_Static_assert(sizeof(WireOpenWinstationReply) == 16, "open_winstation_reply wire size");

typedef struct WireCloseWinstationRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireCloseWinstationRequest;
_Static_assert(sizeof(WireCloseWinstationRequest) == 16, "close_winstation_request wire size");

typedef struct WireCloseWinstationReply {
    WineBridgeReplyHeader header;
} WireCloseWinstationReply;

typedef struct WireGetProcessWinstationRequest {
    WineBridgeRequestHeader header;
    char pad_12[4];
} WireGetProcessWinstationRequest;
_Static_assert(sizeof(WireGetProcessWinstationRequest) == 16, "get_process_winstation_request wire size");

typedef struct WireGetProcessWinstationReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    char pad_12[4];
} WireGetProcessWinstationReply;
_Static_assert(sizeof(WireGetProcessWinstationReply) == 16, "get_process_winstation_reply wire size");

typedef struct WireSetProcessWinstationRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireSetProcessWinstationRequest;
_Static_assert(sizeof(WireSetProcessWinstationRequest) == 16, "set_process_winstation_request wire size");

typedef struct WireSetProcessWinstationReply {
    WineBridgeReplyHeader header;
} WireSetProcessWinstationReply;

typedef struct WireCreateDesktopRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
    uint32_t flags;
    char pad_20[4];
} WireCreateDesktopRequest;
_Static_assert(sizeof(WireCreateDesktopRequest) == 24, "create_desktop_request wire size");

typedef struct WireCreateDesktopReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    char pad_12[4];
} WireCreateDesktopReply;
_Static_assert(sizeof(WireCreateDesktopReply) == 16, "create_desktop_reply wire size");

typedef struct WireOpenDesktopRequest {
    WineBridgeRequestHeader header;
    uint32_t winsta;
    uint32_t flags;
    uint32_t access;
    uint32_t attributes;
    char pad_28[4];
} WireOpenDesktopRequest;
_Static_assert(sizeof(WireOpenDesktopRequest) == 32, "open_desktop_request wire size");

typedef struct WireOpenDesktopReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    char pad_12[4];
} WireOpenDesktopReply;
_Static_assert(sizeof(WireOpenDesktopReply) == 16, "open_desktop_reply wire size");

typedef struct WireCloseDesktopRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireCloseDesktopRequest;
_Static_assert(sizeof(WireCloseDesktopRequest) == 16, "close_desktop_request wire size");

typedef struct WireCloseDesktopReply {
    WineBridgeReplyHeader header;
} WireCloseDesktopReply;

typedef struct WireGetThreadDesktopRequest {
    WineBridgeRequestHeader header;
    uint32_t tid;
} WireGetThreadDesktopRequest;
_Static_assert(sizeof(WireGetThreadDesktopRequest) == 16, "get_thread_desktop_request wire size");

typedef struct WireGetThreadDesktopReply {
    WineBridgeReplyHeader header;
    WireObjLocator locator;
    uint32_t handle;
    char pad_28[4];
} WireGetThreadDesktopReply;
_Static_assert(sizeof(WireGetThreadDesktopReply) == 32, "get_thread_desktop_reply wire size");

typedef struct WireSetThreadDesktopRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireSetThreadDesktopRequest;
_Static_assert(sizeof(WireSetThreadDesktopRequest) == 16, "set_thread_desktop_request wire size");

typedef struct WireSetThreadDesktopReply {
    WineBridgeReplyHeader header;
    WireObjLocator locator;
} WireSetThreadDesktopReply;
_Static_assert(sizeof(WireSetThreadDesktopReply) == 24, "set_thread_desktop_reply wire size");

typedef struct WireOpenClipboardRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
} WireOpenClipboardRequest;
_Static_assert(sizeof(WireOpenClipboardRequest) == 16, "open_clipboard_request wire size");

typedef struct WireOpenClipboardReply {
    WineBridgeReplyHeader header;
    uint32_t owner;
    char pad_12[4];
} WireOpenClipboardReply;
_Static_assert(sizeof(WireOpenClipboardReply) == 16, "open_clipboard_reply wire size");

typedef struct WireCloseClipboardRequest {
    WineBridgeRequestHeader header;
    char pad_12[4];
} WireCloseClipboardRequest;
_Static_assert(sizeof(WireCloseClipboardRequest) == 16, "close_clipboard_request wire size");

typedef struct WireCloseClipboardReply {
    WineBridgeReplyHeader header;
    uint32_t viewer;
    uint32_t owner;
} WireCloseClipboardReply;
_Static_assert(sizeof(WireCloseClipboardReply) == 16, "close_clipboard_reply wire size");

typedef struct WireEmptyClipboardRequest {
    WineBridgeRequestHeader header;
    char pad_12[4];
} WireEmptyClipboardRequest;
_Static_assert(sizeof(WireEmptyClipboardRequest) == 16, "empty_clipboard_request wire size");

typedef struct WireEmptyClipboardReply {
    WineBridgeReplyHeader header;
} WireEmptyClipboardReply;

typedef struct WireSetClipboardDataRequest {
    WineBridgeRequestHeader header;
    uint32_t format;
    uint32_t lcid;
    char pad_20[4];
} WireSetClipboardDataRequest;
_Static_assert(sizeof(WireSetClipboardDataRequest) == 24, "set_clipboard_data_request wire size");

typedef struct WireSetClipboardDataReply {
    WineBridgeReplyHeader header;
    uint32_t seqno;
    char pad_12[4];
} WireSetClipboardDataReply;
_Static_assert(sizeof(WireSetClipboardDataReply) == 16, "set_clipboard_data_reply wire size");

typedef struct WireGetClipboardDataRequest {
    WineBridgeRequestHeader header;
    uint32_t format;
    int32_t render;
    int32_t cached;
    uint32_t seqno;
    char pad_28[4];
} WireGetClipboardDataRequest;
_Static_assert(sizeof(WireGetClipboardDataRequest) == 32, "get_clipboard_data_request wire size");

typedef struct WireGetClipboardDataReply {
    WineBridgeReplyHeader header;
    uint32_t from;
    uint32_t owner;
    uint32_t seqno;
    uint32_t total;
} WireGetClipboardDataReply;
_Static_assert(sizeof(WireGetClipboardDataReply) == 24, "get_clipboard_data_reply wire size");

typedef struct WireCreateCompletionRequest {
    WineBridgeRequestHeader header;
    uint32_t access;
    uint32_t concurrent;
    char pad_20[4];
} WireCreateCompletionRequest;
_Static_assert(sizeof(WireCreateCompletionRequest) == 24, "create_completion_request wire size");

typedef struct WireCreateCompletionReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    char pad_12[4];
} WireCreateCompletionReply;
_Static_assert(sizeof(WireCreateCompletionReply) == 16, "create_completion_reply wire size");

typedef struct WireAddCompletionRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint64_t ckey;
    uint64_t cvalue;
    uint64_t information;
    uint32_t reserve_handle;
    uint32_t status;
} WireAddCompletionRequest;
_Static_assert(sizeof(WireAddCompletionRequest) == 48, "add_completion_request wire size");

typedef struct WireAddCompletionReply {
    WineBridgeReplyHeader header;
} WireAddCompletionReply;

typedef struct WireRemoveCompletionRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    int32_t alertable;
    char pad_20[4];
} WireRemoveCompletionRequest;
_Static_assert(sizeof(WireRemoveCompletionRequest) == 24, "remove_completion_request wire size");

typedef struct WireRemoveCompletionReply {
    WineBridgeReplyHeader header;
    uint64_t ckey;
    uint64_t cvalue;
    uint64_t information;
    uint32_t status;
    uint32_t wait_handle;
} WireRemoveCompletionReply;
_Static_assert(sizeof(WireRemoveCompletionReply) == 40, "remove_completion_reply wire size");

typedef struct WireGetThreadCompletionRequest {
    WineBridgeRequestHeader header;
    char pad_12[4];
} WireGetThreadCompletionRequest;
_Static_assert(sizeof(WireGetThreadCompletionRequest) == 16, "get_thread_completion_request wire size");

typedef struct WireGetThreadCompletionReply {
    WineBridgeReplyHeader header;
    uint64_t ckey;
    uint64_t cvalue;
    uint64_t information;
    uint32_t status;
    char pad_36[4];
} WireGetThreadCompletionReply;
_Static_assert(sizeof(WireGetThreadCompletionReply) == 40, "get_thread_completion_reply wire size");

typedef struct WireQueryCompletionRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
} WireQueryCompletionRequest;
_Static_assert(sizeof(WireQueryCompletionRequest) == 16, "query_completion_request wire size");

typedef struct WireQueryCompletionReply {
    WineBridgeReplyHeader header;
    uint32_t depth;
    char pad_12[4];
} WireQueryCompletionReply;
_Static_assert(sizeof(WireQueryCompletionReply) == 16, "query_completion_reply wire size");

typedef struct WireSetCompletionInfoRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint64_t ckey;
    uint32_t chandle;
    char pad_28[4];
} WireSetCompletionInfoRequest;
_Static_assert(sizeof(WireSetCompletionInfoRequest) == 32, "set_completion_info_request wire size");

typedef struct WireSetCompletionInfoReply {
    WineBridgeReplyHeader header;
} WireSetCompletionInfoReply;

typedef struct WireAddFdCompletionRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint64_t cvalue;
    uint64_t information;
    uint32_t status;
    int32_t async;
} WireAddFdCompletionRequest;
_Static_assert(sizeof(WireAddFdCompletionRequest) == 40, "add_fd_completion_request wire size");

typedef struct WireAddFdCompletionReply {
    WineBridgeReplyHeader header;
} WireAddFdCompletionReply;

typedef struct WireSetFdCompletionModeRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint32_t flags;
    char pad_20[4];
} WireSetFdCompletionModeRequest;
_Static_assert(sizeof(WireSetFdCompletionModeRequest) == 24, "set_fd_completion_mode_request wire size");

typedef struct WireSetFdCompletionModeReply {
    WineBridgeReplyHeader header;
} WireSetFdCompletionModeReply;

typedef struct WireQueryDirectoryFileRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint32_t restart_scan;
    char pad_20[4];
} WireQueryDirectoryFileRequest;
_Static_assert(sizeof(WireQueryDirectoryFileRequest) == 24, "query_directory_file_request wire size");

typedef struct WireQueryDirectoryFileReply {
    WineBridgeReplyHeader header;
    uint32_t total_len;
    char pad_12[4];
} WireQueryDirectoryFileReply;
_Static_assert(sizeof(WireQueryDirectoryFileReply) == 16, "query_directory_file_reply wire size");

typedef struct WireGetMsgQueueRequest {
    WineBridgeRequestHeader header;
    uint32_t padding;
} WireGetMsgQueueRequest;
_Static_assert(sizeof(WireGetMsgQueueRequest) == 16, "get_msg_queue request wire size");

typedef struct WireGetMsgQueueReply {
    WineBridgeReplyHeader header;
    WireObjLocator locator;
} WireGetMsgQueueReply;
_Static_assert(sizeof(WireGetMsgQueueReply) == 24, "get_msg_queue reply wire size");

typedef struct WireGetDesktopWindowRequest {
    WineBridgeRequestHeader header;
    int32_t force;
} WireGetDesktopWindowRequest;
_Static_assert(sizeof(WireGetDesktopWindowRequest) == 16, "get_desktop_window request wire size");

typedef struct WireGetDesktopWindowReply {
    WineBridgeReplyHeader header;
    uint32_t top_window;
    uint32_t message_window;
} WireGetDesktopWindowReply;
_Static_assert(sizeof(WireGetDesktopWindowReply) == 16, "get_desktop_window reply wire size");

typedef struct WireGetWindowInfoRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    int32_t offset;
    uint32_t size;
} WireGetWindowInfoRequest;
_Static_assert(sizeof(WireGetWindowInfoRequest) == 24, "get_window_info request wire size");

typedef struct WireGetWindowInfoReply {
    WineBridgeReplyHeader header;
    uint32_t last_active;
    uint32_t padding;
    uint64_t value;
} WireGetWindowInfoReply;
_Static_assert(sizeof(WireGetWindowInfoReply) == 24, "get_window_info reply wire size");

typedef struct WireInitWindowInfoRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint32_t style;
    uint32_t extended_style;
} WireInitWindowInfoRequest;
_Static_assert(sizeof(WireInitWindowInfoRequest) == 24, "init_window_info request wire size");

typedef struct WireInitWindowInfoReply {
    WineBridgeReplyHeader header;
} WireInitWindowInfoReply;
_Static_assert(sizeof(WireInitWindowInfoReply) == 8, "init_window_info reply wire size");

typedef struct WireSetWindowInfoRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    int32_t offset;
    uint32_t size;
    uint64_t value;
    uint32_t ansi;
    uint32_t internal;
} WireSetWindowInfoRequest;
_Static_assert(sizeof(WireSetWindowInfoRequest) == 40, "set_window_info request wire size");

typedef struct WireSetWindowInfoReply {
    WineBridgeReplyHeader header;
    uint64_t old_value;
    uint32_t old_ansi;
    uint32_t padding;
} WireSetWindowInfoReply;
_Static_assert(sizeof(WireSetWindowInfoReply) == 24, "set_window_info reply wire size");

typedef struct WireSetUserObjectInfoRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint32_t flags;
    uint32_t object_flags;
} WireSetUserObjectInfoRequest;
_Static_assert(sizeof(WireSetUserObjectInfoRequest) == 24, "set_user_object_info request wire size");

typedef struct WireSetUserObjectInfoReply {
    WineBridgeReplyHeader header;
    uint32_t desktop;
    uint32_t old_flags;
} WireSetUserObjectInfoReply;
_Static_assert(sizeof(WireSetUserObjectInfoReply) == 16, "set_user_object_info reply wire size");

typedef struct WireAttachThreadInputRequest {
    WineBridgeRequestHeader header;
    uint32_t tid_from;
    uint32_t tid_to;
    int32_t attach;
} WireAttachThreadInputRequest;
_Static_assert(sizeof(WireAttachThreadInputRequest) == 24, "attach_thread_input request wire size");

typedef struct WireGetThreadInputRequest {
    WineBridgeRequestHeader header;
    uint32_t thread_id;
} WireGetThreadInputRequest;
_Static_assert(sizeof(WireGetThreadInputRequest) == 16, "get_thread_input request wire size");

typedef struct WireGetThreadInputReply {
    WineBridgeReplyHeader header;
    WireObjLocator locator;
} WireGetThreadInputReply;
_Static_assert(sizeof(WireGetThreadInputReply) == 24, "get_thread_input reply wire size");

typedef struct WireSetWindowFnidRequest {
    WineBridgeRequestHeader header;
    uint32_t handle, atom, padding;
} WireSetWindowFnidRequest;

typedef struct WireGetKeyStateRequest {
    WineBridgeRequestHeader header;
    int32_t async, key;
    uint32_t padding;
} WireGetKeyStateRequest;

typedef struct WireGetKeyStateReply {
    WineBridgeReplyHeader header;
    uint8_t state, padding[7];
} WireGetKeyStateReply;

typedef struct WireSetKeyStateRequest {
    WineBridgeRequestHeader header;
    int32_t async;
} WireSetKeyStateRequest;

typedef struct WireRegisterHotkeyRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
    int32_t id;
    uint32_t flags, virtual_key, padding;
} WireRegisterHotkeyRequest;

typedef struct WireRegisterHotkeyReply {
    WineBridgeReplyHeader header;
    int32_t replaced;
    uint32_t flags, virtual_key, padding;
} WireRegisterHotkeyReply;

typedef struct WireUnregisterHotkeyRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
    int32_t id;
    uint32_t padding;
} WireUnregisterHotkeyRequest;

typedef struct WireUnregisterHotkeyReply {
    WineBridgeReplyHeader header;
    uint32_t flags, virtual_key;
} WireUnregisterHotkeyReply;

_Static_assert(sizeof(WireSetWindowFnidRequest) == 24, "set_window_fnid request wire size");
_Static_assert(sizeof(WireGetKeyStateRequest) == 24 && sizeof(WireGetKeyStateReply) == 16, "get_key_state wire sizes");
_Static_assert(sizeof(WireSetKeyStateRequest) == 16, "set_key_state request wire size");
_Static_assert(sizeof(WireRegisterHotkeyRequest) == 32 && sizeof(WireRegisterHotkeyReply) == 24,
               "register_hotkey wire sizes");
_Static_assert(sizeof(WireUnregisterHotkeyRequest) == 24 && sizeof(WireUnregisterHotkeyReply) == 16,
               "unregister_hotkey wire sizes");

typedef struct WireCreateClassRequest {
    WineBridgeRequestHeader header;
    uint32_t atom;
    uint32_t function_id;
    uint32_t ansi;
    uint64_t client_pointer;
    uint32_t name_offset;
    uint32_t padding;
} WireCreateClassRequest;
_Static_assert(sizeof(WireCreateClassRequest) == 40, "create_class request wire size");

typedef struct WireCreateClassReply {
    WineBridgeReplyHeader header;
    WireObjLocator locator;
    uint32_t atom;
    uint32_t padding;
} WireCreateClassReply;
_Static_assert(sizeof(WireCreateClassReply) == 32, "create_class reply wire size");

typedef struct WireDestroyClassRequest {
    WineBridgeRequestHeader header;
    uint32_t atom;
    uint64_t instance;
} WireDestroyClassRequest;
_Static_assert(sizeof(WireDestroyClassRequest) == 24, "destroy_class request wire size");

typedef struct WireDestroyClassReply {
    WineBridgeReplyHeader header;
    uint64_t client_pointer;
    uint32_t background;
    uint32_t padding;
    uint64_t menu_name;
} WireDestroyClassReply;
_Static_assert(sizeof(WireDestroyClassReply) == 32, "destroy_class reply wire size");

typedef struct WireSetClassInfoRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
    int32_t offset;
    uint32_t size;
    uint64_t value;
    uint32_t ansi;
    uint32_t padding;
} WireSetClassInfoRequest;
_Static_assert(sizeof(WireSetClassInfoRequest) == 40, "set_class_info request wire size");

typedef struct WireSetClassInfoReply {
    WineBridgeReplyHeader header;
    uint64_t old_value;
} WireSetClassInfoReply;
_Static_assert(sizeof(WireSetClassInfoReply) == 16, "set_class_info reply wire size");

typedef struct WireGetClassInfoRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
    int32_t offset;
    uint32_t size;
} WireGetClassInfoRequest;
_Static_assert(sizeof(WireGetClassInfoRequest) == 24, "get_class_info request wire size");

typedef struct WireGetClassInfoReply {
    WineBridgeReplyHeader header;
    uint64_t value;
} WireGetClassInfoReply;
_Static_assert(sizeof(WireGetClassInfoReply) == 16, "get_class_info reply wire size");

typedef struct WireGetUpdateRegionRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
    uint32_t from_child;
    uint32_t flags;
} WireGetUpdateRegionRequest;
_Static_assert(sizeof(WireGetUpdateRegionRequest) == 24, "get_update_region request wire size");

typedef struct WireGetUpdateRegionReply {
    WineBridgeReplyHeader header;
    uint32_t child;
    uint32_t flags;
    uint32_t total_size;
    uint32_t padding;
} WireGetUpdateRegionReply;
_Static_assert(sizeof(WireGetUpdateRegionReply) == 24, "get_update_region reply wire size");

typedef struct WireRedrawWindowRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
    uint32_t flags;
    uint32_t padding;
} WireRedrawWindowRequest;
_Static_assert(sizeof(WireRedrawWindowRequest) == 24, "redraw_window request wire size");

typedef struct WireRedrawWindowReply {
    WineBridgeReplyHeader header;
} WireRedrawWindowReply;
_Static_assert(sizeof(WireRedrawWindowReply) == 8, "redraw_window reply wire size");

typedef struct WireSetWindowPropertyRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
    uint64_t value;
    uint32_t atom;
    uint32_t padding;
} WireSetWindowPropertyRequest;
_Static_assert(sizeof(WireSetWindowPropertyRequest) == 32, "set_window_property request wire size");

typedef struct WireSetWindowPropertyReply {
    WineBridgeReplyHeader header;
} WireSetWindowPropertyReply;
_Static_assert(sizeof(WireSetWindowPropertyReply) == 8, "set_window_property reply wire size");

typedef struct WireRemoveWindowPropertyRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
    uint32_t atom;
    uint32_t padding;
} WireRemoveWindowPropertyRequest;
_Static_assert(sizeof(WireRemoveWindowPropertyRequest) == 24, "remove_window_property request wire size");

typedef struct WireRemoveWindowPropertyReply {
    WineBridgeReplyHeader header;
    uint64_t value;
} WireRemoveWindowPropertyReply;
_Static_assert(sizeof(WireRemoveWindowPropertyReply) == 16, "remove_window_property reply wire size");

typedef struct WireGetWindowPropertyRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
    uint32_t atom;
    uint32_t padding;
} WireGetWindowPropertyRequest;
_Static_assert(sizeof(WireGetWindowPropertyRequest) == 24, "get_window_property request wire size");

typedef struct WireGetWindowPropertyReply {
    WineBridgeReplyHeader header;
    uint64_t value;
} WireGetWindowPropertyReply;
_Static_assert(sizeof(WireGetWindowPropertyReply) == 16, "get_window_property reply wire size");

typedef struct WireAllocateUserHandleRequest {
    WineBridgeRequestHeader header;
    uint16_t type;
    uint16_t padding;
} WireAllocateUserHandleRequest;
_Static_assert(sizeof(WireAllocateUserHandleRequest) == 16, "alloc_user_handle request wire size");

typedef struct WireAllocateUserHandleReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    uint32_t padding;
} WireAllocateUserHandleReply;
_Static_assert(sizeof(WireAllocateUserHandleReply) == 16, "alloc_user_handle reply wire size");

typedef struct WireFreeUserHandleRequest {
    WineBridgeRequestHeader header;
    uint16_t type;
    uint16_t padding;
    uint32_t handle;
    uint32_t tail_padding;
} WireFreeUserHandleRequest;
_Static_assert(sizeof(WireFreeUserHandleRequest) == 24, "free_user_handle request wire size");

typedef struct WireFreeUserHandleReply {
    WineBridgeReplyHeader header;
} WireFreeUserHandleReply;
_Static_assert(sizeof(WireFreeUserHandleReply) == 8, "free_user_handle reply wire size");

typedef struct WireGetWindowTextRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
} WireGetWindowTextRequest;
_Static_assert(sizeof(WireGetWindowTextRequest) == 16, "get_window_text request wire size");

typedef struct WireGetWindowTextReply {
    WineBridgeReplyHeader header;
    uint32_t length;
    uint32_t padding;
} WireGetWindowTextReply;
_Static_assert(sizeof(WireGetWindowTextReply) == 16, "get_window_text reply wire size");

typedef struct WireSetWindowTextRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
} WireSetWindowTextRequest;
_Static_assert(sizeof(WireSetWindowTextRequest) == 16, "set_window_text request wire size");

typedef struct WireSetWindowTextReply {
    WineBridgeReplyHeader header;
} WireSetWindowTextReply;
_Static_assert(sizeof(WireSetWindowTextReply) == 8, "set_window_text reply wire size");

typedef struct WireGetWindowRegionRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
    uint32_t surface;
    uint32_t padding;
} WireGetWindowRegionRequest;
_Static_assert(sizeof(WireGetWindowRegionRequest) == 24, "get_window_region request wire size");

typedef struct WireGetWindowRegionReply {
    WineBridgeReplyHeader header;
    WireRectangle visible;
    uint32_t total_size;
    uint32_t padding;
} WireGetWindowRegionReply;
_Static_assert(sizeof(WireGetWindowRegionReply) == 32, "get_window_region reply wire size");

typedef struct WireSetWindowRegionRequest {
    WineBridgeRequestHeader header;
    uint32_t window;
    int32_t redraw;
    uint32_t padding;
} WireSetWindowRegionRequest;
_Static_assert(sizeof(WireSetWindowRegionRequest) == 24, "set_window_region request wire size");

typedef struct WireSetWindowRegionReply {
    WineBridgeReplyHeader header;
} WireSetWindowRegionReply;
_Static_assert(sizeof(WireSetWindowRegionReply) == 8, "set_window_region reply wire size");

typedef struct WireSetHookRequest {
    WineBridgeRequestHeader header;
    int32_t id;
    uint32_t pid, tid;
    int32_t event_min, event_max;
    uint64_t callback;
    int32_t flags, unicode;
} WireSetHookRequest;

typedef struct WireSetHookReply {
    WineBridgeReplyHeader header;
    uint32_t handle, padding;
} WireSetHookReply;

typedef struct WireRemoveHookRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    uint64_t callback;
    int32_t id;
    uint32_t padding;
} WireRemoveHookRequest;

typedef struct WireStartHookChainRequest {
    WineBridgeRequestHeader header;
    int32_t id, event;
    uint32_t window;
    int32_t object_id, child_id;
} WireStartHookChainRequest;

typedef struct WireStartHookChainReply {
    WineBridgeReplyHeader header;
    uint32_t handle, pid, tid;
    int32_t unicode;
    uint64_t callback;
} WireStartHookChainReply;

typedef struct WireFinishHookChainRequest {
    WineBridgeRequestHeader header;
    int32_t id;
} WireFinishHookChainRequest;

typedef struct WireGetHookInfoRequest {
    WineBridgeRequestHeader header;
    uint32_t handle;
    int32_t get_next, event;
    uint32_t window;
    int32_t object_id, child_id;
    uint32_t padding;
} WireGetHookInfoRequest;

typedef struct WireGetHookInfoReply {
    WineBridgeReplyHeader header;
    uint32_t handle;
    int32_t id;
    uint32_t pid, tid;
    uint64_t callback;
    int32_t unicode;
    uint32_t padding;
} WireGetHookInfoReply;

_Static_assert(sizeof(WireSetHookRequest) == 48 && sizeof(WireSetHookReply) == 16 &&
               sizeof(WireRemoveHookRequest) == 32 && sizeof(WireStartHookChainRequest) == 32 &&
               sizeof(WireStartHookChainReply) == 32 && sizeof(WireFinishHookChainRequest) == 16 &&
               sizeof(WireGetHookInfoRequest) == 40 && sizeof(WireGetHookInfoReply) == 40, "hook wire layouts");

typedef union WireFixedRequest {
    WireSetHookRequest set_hook;
    WireRemoveHookRequest remove_hook;
    WireStartHookChainRequest start_hook_chain;
    WireFinishHookChainRequest finish_hook_chain;
    WireGetHookInfoRequest get_hook_info;
    WireSetParentRequest set_parent;
    WireGetWindowParentsRequest get_window_parents;
    WireGetClassWindowsRequest get_class_windows;
    WireGetWindowsOffsetRequest get_windows_offset;
    WireGetWindowRectanglesRequest get_window_rectangles;
    WireGetClipboardInfoRequest get_clipboard_info;
    WireGetDirectoryEntriesRequest get_directory_entries;
    WireSendHardwareMessageRequest send_hardware_message;
    WireAcceptHardwareMessageRequest accept_hardware_message;
    WireSetCursorRequest set_cursor;
    WireGetRawInputBufferRequest get_rawinput_buffer;
    WireGetWindowTextRequest get_window_text;
    WireSetWindowTextRequest set_window_text;
    WireGetWindowRegionRequest get_window_region;
    WireSetWindowRegionRequest set_window_region;
    WireAllocateUserHandleRequest alloc_user_handle;
    WireFreeUserHandleRequest free_user_handle;
    WireGetUpdateRegionRequest get_update_region;
    WireRedrawWindowRequest redraw_window;
    WireSetWindowPropertyRequest set_window_property;
    WireRemoveWindowPropertyRequest remove_window_property;
    WireGetWindowPropertyRequest get_window_property;
    WireGetMsgQueueRequest get_msg_queue;
    WireGetDesktopWindowRequest get_desktop_window;
    WireGetWindowInfoRequest get_window_info;
    WireInitWindowInfoRequest init_window_info;
    WireSetWindowInfoRequest set_window_info;
    WireSetWindowFnidRequest set_window_fnid;
    WireSetUserObjectInfoRequest set_user_object_info;
    WireAttachThreadInputRequest attach_thread_input;
    WireGetThreadInputRequest get_thread_input;
    WireGetKeyStateRequest get_key_state;
    WireSetKeyStateRequest set_key_state;
    WireCreateClassRequest create_class;
    WireDestroyClassRequest destroy_class;
    WireSetClassInfoRequest set_class_info;
    WireGetClassInfoRequest get_class_info;
    WireNewThreadRequest new_thread;
    WireTerminateProcessRequest terminate_process;
    WireTerminateThreadRequest terminate_thread;
    WireGetProcessInfoRequest get_process_info;
    WireDuplicateHandleRequest duplicate_handle;
    WireCompareObjectsRequest compare_objects;
    WireGetThreadInfoRequest get_thread_info;
    WireSuspendThreadRequest suspend_thread;
    WireResumeThreadRequest resume_thread;
    WireCloseHandleRequest close_handle;
    WireOpenProcessRequest open_process;
    WireOpenThreadRequest open_thread;
    WireSelectRequest select;
    WireCreateEventRequest create_event;
    WireEventOpRequest event_op;
    WireQueryEventRequest query_event;
    WireOpenEventRequest open_event;
    WireCreateKeyedEventRequest create_keyed_event;
    WireOpenKeyedEventRequest open_keyed_event;
    WireCreateMutexRequest create_mutex;
    WireReleaseMutexRequest release_mutex;
    WireOpenMutexRequest open_mutex;
    WireQueryMutexRequest query_mutex;
    WireCreateSemaphoreRequest create_semaphore;
    WireReleaseSemaphoreRequest release_semaphore;
    WireQuerySemaphoreRequest query_semaphore;
    WireOpenSemaphoreRequest open_semaphore;
    WireCreateKeyRequest create_key;
    WireOpenKeyRequest open_key;
    WireDeleteKeyRequest delete_key;
    WireEnumKeyRequest enum_key;
    WireSetKeyValueRequest set_key_value;
    WireGetKeyValueRequest get_key_value;
    WireEnumKeyValueRequest enum_key_value;
    WireDeleteKeyValueRequest delete_key_value;
    WireOpenTokenRequest open_token;
    WireGetTokenSidRequest get_token_sid;
    WireCreateTimerRequest create_timer;
    WireOpenTimerRequest open_timer;
    WireSetTimerRequest set_timer;
    WireCancelTimerRequest cancel_timer;
    WireGetTimerInfoRequest get_timer_info;
    WireCreateFileRequest create_file;
    WireOpenFileObjectRequest open_file_object;
    WireGetHandleUnixNameRequest get_handle_unix_name;
    WireGetHandleFdRequest get_handle_fd;
    WireRecvSocketRequest recv_socket;
    WireSendSocketRequest send_socket;
    WireSocketGetEventsRequest socket_get_events;
    WireRegisterAsyncRequest register_async;
    WireCancelAsyncRequest cancel_async;
    WireReadRequest read;
    WireGetAsyncResultRequest get_async_result;
    WireWriteRequest write;
    WireIoctlRequest ioctl;
    WireSetFdDispositionRequest set_fd_disposition;
    WireSetFdNameRequest set_fd_name;
    WireCreateNamedPipeRequest create_named_pipe;
    WireSetNamedPipeInfoRequest set_named_pipe_info;
    WireCreateCompletionRequest create_completion;
    WireAddCompletionRequest add_completion;
    WireRemoveCompletionRequest remove_completion;
    WireGetThreadCompletionRequest get_thread_completion;
    WireQueryCompletionRequest query_completion;
    WireSetCompletionInfoRequest set_completion_info;
    WireAddFdCompletionRequest add_fd_completion;
    WireSetFdCompletionModeRequest set_fd_completion_mode;
    WireQueryDirectoryFileRequest query_directory_file;
    WireGetMsgQueueHandleRequest get_msg_queue_handle;
    WireSetQueueMaskRequest set_queue_mask;
    WireGetQueueStatusRequest get_queue_status;
    WireSendMessageRequest send_message;
    WireGetMessageRequest get_message;
    WireReplyMessageRequest reply_message;
    WireGetMessageResultRequest get_message_result;
    WireSetWinTimerRequest set_win_timer;
    WireKillWinTimerRequest kill_win_timer;
    WirePostQuitMessageRequest post_quit_message;
    WireCreateWindowRequest create_window;
    WireDestroyWindowRequest destroy_window;
    WireGetWindowsAtPointRequest get_windows_at_point;
    WireGetWindowListRequest get_window_list;
    WireSetWinstationMonitorsRequest set_winstation_monitors;
    WireAtomHandleRequest atom_handle;
    WireSetCaretWindowRequest set_caret_window;
    WireSetForegroundWindowRequest set_foreground_window;
    WireSetInputWindowRequest set_input_window;
    WireSetCaptureWindowRequest set_capture_window;
    WireGetWindowLayeredInfoRequest get_window_layered_info;
    WireSetWindowLayeredInfoRequest set_window_layered_info;
    WireSetCaretInfoRequest set_caret_info;
    WireGetWindowTreeRequest get_window_tree;
    WireSetWindowPosRequest set_window_pos;
    WireGetVisibleRegionRequest get_visible_region;
    WireCreateWinstationRequest create_winstation;
    WireOpenWinstationRequest open_winstation;
    WireCloseWinstationRequest close_winstation;
    WireGetProcessWinstationRequest get_process_winstation;
    WireSetProcessWinstationRequest set_process_winstation;
    WireCreateDesktopRequest create_desktop;
    WireOpenDesktopRequest open_desktop;
    WireCloseDesktopRequest close_desktop;
    WireGetThreadDesktopRequest get_thread_desktop;
    WireSetThreadDesktopRequest set_thread_desktop;
    WireOpenClipboardRequest open_clipboard;
    WireCloseClipboardRequest close_clipboard;
    WireEmptyClipboardRequest empty_clipboard;
    WireSetClipboardDataRequest set_clipboard_data;
    WireGetClipboardDataRequest get_clipboard_data;
} WireFixedRequest;

typedef union WireFixedReply {
    WireSetParentReply set_parent;
    WireUserHandleListReply user_handle_list;
    WireGetWindowsOffsetReply get_windows_offset;
    WireGetWindowRectanglesReply get_window_rectangles;
    WireGetClipboardInfoReply get_clipboard_info;
    WireSetHookReply set_hook;
    WireStartHookChainReply start_hook_chain;
    WireGetHookInfoReply get_hook_info;
    WireGetDirectoryEntriesReply get_directory_entries;
    WireSendHardwareMessageReply send_hardware_message;
    WireSetCursorReply set_cursor;
    WireGetRawInputBufferReply get_rawinput_buffer;
    WireGetWindowTextReply get_window_text;
    WireSetWindowTextReply set_window_text;
    WireGetWindowRegionReply get_window_region;
    WireSetWindowRegionReply set_window_region;
    WireAllocateUserHandleReply alloc_user_handle;
    WireFreeUserHandleReply free_user_handle;
    WireGetUpdateRegionReply get_update_region;
    WireRedrawWindowReply redraw_window;
    WireSetWindowPropertyReply set_window_property;
    WireRemoveWindowPropertyReply remove_window_property;
    WireGetWindowPropertyReply get_window_property;
    WireGetMsgQueueReply get_msg_queue;
    WireGetDesktopWindowReply get_desktop_window;
    WireGetWindowInfoReply get_window_info;
    WireInitWindowInfoReply init_window_info;
    WireSetWindowInfoReply set_window_info;
    WireSetUserObjectInfoReply set_user_object_info;
    WireGetThreadInputReply get_thread_input;
    WireGetKeyStateReply get_key_state;
    WireCreateClassReply create_class;
    WireDestroyClassReply destroy_class;
    WireSetClassInfoReply set_class_info;
    WireGetClassInfoReply get_class_info;
    WireNewThreadReply new_thread;
    WireTerminateProcessReply terminate_process;
    WireTerminateThreadReply terminate_thread;
    WireGetProcessInfoReply get_process_info;
    WireListProcessesReply list_processes;
    WireGetProcessDebugInfoReply get_process_debug_info;
    WireGetObjectInfoReply get_object_info;
    WireDuplicateHandleReply duplicate_handle;
    WireGetThreadInfoReply get_thread_info;
    WireSuspendThreadReply suspend_thread;
    WireResumeThreadReply resume_thread;
    WireCloseHandleReply close_handle;
    WireOpenProcessReply open_process;
    WireOpenThreadReply open_thread;
    WireSelectReply select;
    WireCreateEventReply create_event;
    WireEventOpReply event_op;
    WireQueryEventReply query_event;
    WireOpenEventReply open_event;
    WireCreateKeyedEventReply create_keyed_event;
    WireOpenKeyedEventReply open_keyed_event;
    WireCreateMutexReply create_mutex;
    WireReleaseMutexReply release_mutex;
    WireOpenMutexReply open_mutex;
    WireQueryMutexReply query_mutex;
    WireCreateSemaphoreReply create_semaphore;
    WireReleaseSemaphoreReply release_semaphore;
    WireQuerySemaphoreReply query_semaphore;
    WireOpenSemaphoreReply open_semaphore;
    WireCreateKeyReply create_key;
    WireOpenKeyReply open_key;
    WireDeleteKeyReply delete_key;
    WireEnumKeyReply enum_key;
    WireSetKeyValueReply set_key_value;
    WireGetKeyValueReply get_key_value;
    WireEnumKeyValueReply enum_key_value;
    WireDeleteKeyValueReply delete_key_value;
    WireOpenTokenReply open_token;
    WireGetTokenSidReply get_token_sid;
    WireCreateTimerReply create_timer;
    WireOpenTimerReply open_timer;
    WireSetTimerReply set_timer;
    WireCancelTimerReply cancel_timer;
    WireGetTimerInfoReply get_timer_info;
    WireCreateFileReply create_file;
    WireOpenFileObjectReply open_file_object;
    WireGetHandleUnixNameReply get_handle_unix_name;
    WireGetHandleFdReply get_handle_fd;
    WireRecvSocketReply recv_socket;
    WireSendSocketReply send_socket;
    WireSocketGetEventsReply socket_get_events;
    WireRegisterAsyncReply register_async;
    WireCancelAsyncReply cancel_async;
    WireReadReply read;
    WireWriteReply write;
    WireIoctlReply ioctl;
    WireCreateNamedPipeReply create_named_pipe;
    WireSetNamedPipeInfoReply set_named_pipe_info;
    WireCreateCompletionReply create_completion;
    WireAddCompletionReply add_completion;
    WireRemoveCompletionReply remove_completion;
    WireGetThreadCompletionReply get_thread_completion;
    WireQueryCompletionReply query_completion;
    WireSetCompletionInfoReply set_completion_info;
    WireAddFdCompletionReply add_fd_completion;
    WireSetFdCompletionModeReply set_fd_completion_mode;
    WireQueryDirectoryFileReply query_directory_file;
    WireGetMsgQueueHandleReply get_msg_queue_handle;
    WireSetQueueMaskReply set_queue_mask;
    WireGetQueueStatusReply get_queue_status;
    WireSendMessageReply send_message;
    WireGetMessageReply get_message;
    WireGetMessageResultReply get_message_result;
    WireSetWinTimerReply set_win_timer;
    WirePostQuitMessageReply post_quit_message;
    WireCreateWindowReply create_window;
    WireDestroyWindowReply destroy_window;
    WireGetWindowsAtPointReply get_windows_at_point;
    WireGetWindowListReply get_window_list;
    WireSetWinstationMonitorsReply set_winstation_monitors;
    WireAtomHandleReply atom_handle;
    WireAtomInformationReply atom_info;
    WireUserAtomNameReply user_atom_name;
    WireCaretReply caret;
    WireSetForegroundWindowReply set_foreground_window;
    WireSetInputWindowReply set_input_window;
    WireSetCaptureWindowReply set_capture_window;
    WireGetWindowLayeredInfoReply get_window_layered_info;
    WireAllocateLuidReply allocate_luid;
    WireGetWindowTreeReply get_window_tree;
    WireSetWindowPosReply set_window_pos;
    WireGetVisibleRegionReply get_visible_region;
    WireCreateWinstationReply create_winstation;
    WireOpenWinstationReply open_winstation;
    WireCloseWinstationReply close_winstation;
    WireGetProcessWinstationReply get_process_winstation;
    WireSetProcessWinstationReply set_process_winstation;
    WireCreateDesktopReply create_desktop;
    WireOpenDesktopReply open_desktop;
    WireCloseDesktopReply close_desktop;
    WireGetThreadDesktopReply get_thread_desktop;
    WireSetThreadDesktopReply set_thread_desktop;
    WireOpenClipboardReply open_clipboard;
    WireCloseClipboardReply close_clipboard;
    WireEmptyClipboardReply empty_clipboard;
    WireSetClipboardDataReply set_clipboard_data;
    WireGetClipboardDataReply get_clipboard_data;
} WireFixedReply;

#endif
