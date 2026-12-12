#ifndef CARAFE_WINDOWING_H
#define CARAFE_WINDOWING_H

#include <stdbool.h>
#include "server_bus.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef ServerHandle WindowingHandle;

typedef struct WindowingDesktopScope {
    WindowingHandle station;
    WindowingHandle desktop;
} WindowingDesktopScope;

/* Binds a published process before USER calls. A bound parent's station and
 * default desktop are inherited, or a new WinSta0 and Default are created. */
RuntimeStatus windowing_bind_process(RuntimeContext *, GuestProcess *, uint32_t process_id);

/* Names are UTF-8 keys borrowed for the call, matched without ASCII case.
 * The bridge normalizes non-ASCII names. A zero station uses the process station.
 * Create returns ALREADY_EXISTS and its handle on a match. */
RuntimeStatus windowing_station(RuntimeContext *, GuestProcess *, const char *name,
                               bool create, WindowingHandle *out_handle);
RuntimeStatus windowing_desktop(RuntimeContext *, GuestProcess *, WindowingHandle station,
                               const char *name, bool create, WindowingHandle *out_handle);

/* A zero thread ID reads the process default rather than a thread override.
 * Switching station selects its default desktop and requires no bound threads.
 * A zero thread ID selects the process default for new threads. Switching an
 * existing thread's desktop fails BUSY while it owns windows or hooks. */
RuntimeStatus windowing_get_scope(RuntimeContext *, GuestProcess *, uint32_t thread_id, WindowingDesktopScope *);
RuntimeStatus windowing_select_station(RuntimeContext *, GuestProcess *, WindowingHandle);
RuntimeStatus windowing_select_desktop(RuntimeContext *, GuestProcess *, uint32_t thread_id, WindowingHandle);
/* Opens the station input desktop or selects a desktop belonging to that station. */
RuntimeStatus windowing_input_desktop(RuntimeContext *, GuestProcess *, WindowingHandle selection, WindowingHandle *);

typedef struct WindowingDesktopLocator {
    uint64_t id;
    uint64_t offset;
} WindowingDesktopLocator;

/* Records the shared-memory provider's locator with a nonzero ID. An existing
 * locator can be set again unchanged but cannot be replaced. */
RuntimeStatus windowing_set_desktop_locator(RuntimeContext *, GuestProcess *, WindowingHandle desktop,
                                            WindowingDesktopLocator locator);
/* Returns NOT_FOUND for an inaccessible desktop or one with no assigned locator. */
RuntimeStatus windowing_get_desktop_locator(RuntimeContext *, GuestProcess *, WindowingHandle desktop,
                                            WindowingDesktopLocator *out_locator);

/* Call after the guest thread stops using USER. Destroys only its objects. */
RuntimeStatus windowing_exit_thread(RuntimeContext *, GuestProcess *, uint32_t thread_id);

typedef struct WindowingRectangle {
    int32_t left, top, right, bottom;
} WindowingRectangle;

enum { WINDOWING_CLASS_NAME_LIMIT = 255 };

typedef struct WindowingClassInfo {
    uint32_t atom, style, class_extra, window_extra;
    uint32_t cursor, background, icon, small_icon;
    uint64_t instance, procedure, menu_name;
} WindowingClassInfo;

typedef struct WindowingClassRegistration {
    WindowingClassInfo info;
    uint64_t client_pointer;
    const uint16_t *name;
    size_t name_units;
    uint32_t atom, function_id, name_offset;
    bool ansi;
} WindowingClassRegistration;

typedef struct WindowingClassResources {
    uint64_t client_pointer, menu_name;
    uint32_t background;
} WindowingClassResources;

typedef struct WindowingRatio {
    uint16_t numerator, denominator;
} WindowingRatio;

typedef struct WindowingMonitor {
    WindowingRectangle raw, virtual_bounds;
    uint32_t flags;
    WindowingRatio dpi, raw_dpi;
} WindowingMonitor;

typedef enum WindowingAtomOperation {
    WINDOWING_ATOM_ADD, WINDOWING_ATOM_FIND, WINDOWING_ATOM_REMOVE, WINDOWING_ATOM_QUERY
} WindowingAtomOperation;

typedef struct WindowingAtomRequest {
    WindowingAtomOperation operation;
    bool user;
    uint32_t atom;
    const uint16_t *name;
    size_t units;
} WindowingAtomRequest;

typedef struct WindowingAtomResult {
    uint32_t atom, references;
    size_t size;
} WindowingAtomResult;

typedef struct WindowingUserWindowRequest {
    uint32_t thread_id, parent, owner, atom, dpi_context, style, extended_style;
    uint64_t class_instance, instance;
    const uint16_t *class_name;
    size_t class_name_units;
    WindowingRatio dpi, raw_dpi;
    bool ansi;
} WindowingUserWindowRequest;

typedef struct WindowingUserWindowResult {
    uint32_t handle, parent, owner;
    uint64_t class_pointer;
} WindowingUserWindowResult;

typedef struct WindowingUserWindowList {
    WindowingHandle desktop;
    uint32_t window;
    uint32_t thread_id;
    bool children;
} WindowingUserWindowList;

typedef struct WindowingCaret {
    uint32_t window;
    WindowingRectangle bounds;
    int32_t hide_count;
    bool visible;
} WindowingCaret;

typedef enum WindowingCaretState {
    WINDOWING_CARET_OFF,
    WINDOWING_CARET_ON,
    WINDOWING_CARET_TOGGLE,
    WINDOWING_CARET_ON_IF_MOVED
} WindowingCaretState;

typedef struct WindowingCaretChange {
    uint32_t window;
    int32_t x, y, hide_delta;
    WindowingCaretState state;
    bool move, change_hide, change_state;
} WindowingCaretChange;

typedef struct WindowingForegroundChange {
    uint32_t previous;
    bool notify_previous, notify_new;
} WindowingForegroundChange;

typedef struct WindowingCaptureChange {
    uint32_t previous, window;
} WindowingCaptureChange;

typedef struct WindowingLayeredAttributes {
    uint32_t color_key, alpha, flags;
} WindowingLayeredAttributes;

typedef struct WindowingUserValue {
    int32_t offset;
    uint32_t size;
    uint64_t value;
    bool set, ansi, internal;
} WindowingUserValue;

typedef struct WindowingUserObjectInfo {
    uint32_t flags;
    bool desktop;
} WindowingUserObjectInfo;

typedef enum WindowingPropertyOperation {
    WINDOWING_GET_PROPERTY,
    WINDOWING_SET_PROPERTY,
    WINDOWING_REMOVE_PROPERTY
} WindowingPropertyOperation;

/* Initializes the session backing for named section clients on demand. */
RuntimeStatus windowing_ensure_session(RuntimeContext *);
bool windowing_is_session_name(const uint16_t *name, size_t units, bool case_insensitive);
RuntimeStatus windowing_ensure_desktop_locator(RuntimeContext *, GuestProcess *, WindowingHandle,
                                               WindowingDesktopLocator *);
RuntimeStatus windowing_queue_locator(RuntimeContext *, GuestProcess *, uint32_t, WindowingDesktopLocator *);
/* Resolve a thread's shared input, or the caller's desktop foreground input when thread_id is zero. */
RuntimeStatus windowing_input_locator(RuntimeContext *, GuestProcess *, uint32_t caller_id, uint32_t thread_id,
                                      WindowingDesktopLocator *);

enum { WINDOWING_KEY_COUNT = 256 };

/* Read a queue key state, or read the desktop state and clear its pressed-since bit. */
RuntimeStatus windowing_get_key_state(RuntimeContext *, GuestProcess *, uint32_t thread_id, uint8_t key,
                                      bool async, uint8_t *state);

/* Replace the leading bytes of a queue's keyboard state and optionally the desktop's state. */
RuntimeStatus windowing_set_key_state(RuntimeContext *, GuestProcess *, uint32_t thread_id, bool async,
                                      const void *keys, size_t size);

/* Set the function ID and private extra-data size from the registered class atom. */
RuntimeStatus windowing_set_window_function(RuntimeContext *, GuestProcess *, uint32_t window, uint32_t atom);
RuntimeStatus windowing_user_object_info(RuntimeContext *, GuestProcess *, WindowingHandle, bool desktop,
                                         bool set, uint32_t flags, WindowingUserObjectInfo *);
RuntimeStatus windowing_register_class(RuntimeContext *, GuestProcess *, const WindowingClassRegistration *,
                                       uint32_t *out_atom, WindowingDesktopLocator *);
RuntimeStatus windowing_unregister_class(RuntimeContext *, GuestProcess *, const WindowingClassRegistration *,
                                         WindowingClassResources *);
RuntimeStatus windowing_create_user_window(RuntimeContext *, GuestProcess *, const WindowingUserWindowRequest *,
                                           WindowingUserWindowResult *);
RuntimeStatus windowing_get_desktop_windows(RuntimeContext *, GuestProcess *, uint32_t thread_id,
                                            uint32_t *out_top, uint32_t *out_message);
/* Updates the current station's monitor topology and returns its revision. Size is in bytes. */
RuntimeStatus windowing_set_station_monitors(RuntimeContext *, GuestProcess *, const void *monitors, size_t size,
                                             bool invalidate, uint64_t *out_revision);
/* Operates on separate system and USER atom tables. Query reports the full name size and copies up to capacity. */
RuntimeStatus windowing_atom(RuntimeContext *, const WindowingAtomRequest *, WindowingAtomResult *,
                             void *name, size_t capacity);
/* Writes USER handles in stacking order to borrowed storage. LIMIT_REACHED returns the required count. */
RuntimeStatus windowing_list_user_windows(RuntimeContext *, GuestProcess *, uint32_t caller_thread,
                                         const WindowingUserWindowList *, void *handles, size_t capacity,
                                         size_t *out_count);
/* Changes the calling thread's caret and returns its previous state. A zero window removes the caret. */
RuntimeStatus windowing_set_caret_window(RuntimeContext *, GuestProcess *, uint32_t thread_id, uint32_t window,
                                         int32_t width, int32_t height, WindowingCaret *previous);
/* Changes or queries the calling thread's caret and returns its previous state. */
RuntimeStatus windowing_set_caret_info(RuntimeContext *, GuestProcess *, uint32_t thread_id,
                                      const WindowingCaretChange *, WindowingCaret *previous);
/* Selects the foreground input queue on the caller's desktop and reports notification targets. */
RuntimeStatus windowing_set_foreground_window(RuntimeContext *, GuestProcess *, uint32_t thread_id, uint32_t window,
                                              bool internal, WindowingForegroundChange *);
/* Sets the calling thread's active window or keyboard focus and returns the previous handle. */
RuntimeStatus windowing_set_input_window(RuntimeContext *, GuestProcess *, uint32_t thread_id, uint32_t window,
                                         bool active, uint32_t *previous);
/* Exchanges the calling thread's capture target. A zero window releases capture. */
RuntimeStatus windowing_set_capture_window(RuntimeContext *, GuestProcess *, uint32_t thread_id, uint32_t window,
                                           bool menu, bool move_size, WindowingCaptureChange *);
RuntimeStatus windowing_attach_thread_input(RuntimeContext *, GuestProcess *, uint32_t thread_from,
                                            uint32_t thread_to, bool attach);
/* Sets layered-window attributes or returns existing attributes. NOT_FOUND indicates no attributes. */
RuntimeStatus windowing_layered_attributes(RuntimeContext *, GuestProcess *, WindowingHandle window,
                                          bool set, WindowingLayeredAttributes *);
typedef struct WindowingPropertyData {
    uint32_t atom;
    uint32_t string;
    uint64_t data;
} WindowingPropertyData;

/* Copies whole property records that fit and reports the total number of properties. */
RuntimeStatus windowing_list_properties(RuntimeContext *, GuestProcess *, uint32_t window, void *records,
                                        size_t capacity, uint32_t *total);
RuntimeStatus windowing_set_owner(RuntimeContext *, GuestProcess *, uint32_t window, uint32_t owner,
                                  uint32_t *previous, uint32_t *current);
RuntimeStatus windowing_user_lookup(RuntimeContext *, GuestProcess *, uint32_t handle, WindowingHandle *);
RuntimeStatus windowing_user_export(RuntimeContext *, GuestProcess *, WindowingHandle, uint32_t *out_handle);
RuntimeStatus windowing_user_window_value(RuntimeContext *, GuestProcess *, uint32_t handle,
                                          const WindowingUserValue *, uint64_t *old_value, bool *old_ansi);
RuntimeStatus windowing_user_class_value(RuntimeContext *, GuestProcess *, uint32_t handle,
                                         const WindowingUserValue *, uint64_t *old_value);
RuntimeStatus windowing_user_window_styles(RuntimeContext *, GuestProcess *, WindowingHandle,
                                           bool set, uint32_t *style, uint32_t *extended_style);
RuntimeStatus windowing_user_window_property(RuntimeContext *, GuestProcess *, uint32_t handle,
                                             WindowingPropertyOperation, uint32_t atom, const uint16_t *name,
                                             size_t name_units, uint64_t value, uint64_t *out_value);
RuntimeStatus windowing_allocate_user_handle(RuntimeContext *, GuestProcess *, uint32_t thread_id, uint16_t type,
                                             uint32_t *out_handle);
RuntimeStatus windowing_free_user_handle(RuntimeContext *, GuestProcess *, uint32_t handle, uint16_t type);
RuntimeStatus windowing_user_set_window_text(RuntimeContext *, GuestProcess *, uint32_t handle,
                                             const uint16_t *text, size_t units);
RuntimeStatus windowing_user_get_window_text(RuntimeContext *, GuestProcess *, uint32_t handle,
                                             void *text, size_t capacity, size_t *written, size_t *total);
RuntimeStatus windowing_user_set_window_region(RuntimeContext *, GuestProcess *, uint32_t handle,
                                               const WindowingRectangle *rectangles, size_t count);
RuntimeStatus windowing_user_get_window_region(RuntimeContext *, GuestProcess *, uint32_t handle, bool surface,
                                               WindowingRectangle *visible, void *rectangles, size_t capacity,
                                               size_t *total);

typedef struct WindowingCreateWindow {
    uint32_t thread_id;
    WindowingHandle parent;
    WindowingRectangle bounds;
    bool visible;
} WindowingCreateWindow;

typedef struct WindowingWindowInfo {
    WindowingCreateWindow window;
    WindowingHandle desktop;
    WindowingHandle first_child;
    WindowingHandle next_sibling;
} WindowingWindowInfo;

/* Bounds are half-open in desktop coordinates. Moving a window translates its
 * descendants. A zero parent creates a top-level window. Handles from another
 * guest or desktop cannot be used as parents. */
RuntimeStatus windowing_create_window(RuntimeContext *, GuestProcess *, const WindowingCreateWindow *,
                                     WindowingHandle *out_window);
RuntimeStatus windowing_get_window(RuntimeContext *, GuestProcess *, WindowingHandle, WindowingWindowInfo *);
RuntimeStatus windowing_position_window(RuntimeContext *, GuestProcess *, WindowingHandle,
                                       WindowingRectangle bounds, bool visible);
RuntimeStatus windowing_destroy_window(RuntimeContext *, GuestProcess *, WindowingHandle);

enum WindowingWindowSurfaceFlags {
    WINDOWING_WINDOW_PAINT_SURFACE = 1u << 0,
    WINDOWING_WINDOW_PIXEL_FORMAT = 1u << 1,
    WINDOWING_WINDOW_LAYERED = 1u << 2
};

typedef struct WindowingWindowGeometry {
    WindowingRectangle window, client, visible, surface;
    uint32_t surface_flags;
} WindowingWindowGeometry;

typedef enum WindowingStackOrder {
    WINDOWING_STACK_UNCHANGED,
    WINDOWING_STACK_TOP,
    WINDOWING_STACK_BOTTOM,
    WINDOWING_STACK_TOPMOST,
    WINDOWING_STACK_NOT_TOPMOST,
    WINDOWING_STACK_AFTER
} WindowingStackOrder;

enum WindowingWindowDcFlags {
    WINDOWING_DC_WINDOW = 1u << 0,
    WINDOWING_DC_PARENT_CLIP = 1u << 1,
    WINDOWING_DC_CLIP_CHILDREN = 1u << 2,
    WINDOWING_DC_CLIP_SIBLINGS = 1u << 3
};

typedef struct WindowingWindowDc {
    WindowingHandle surface_window;
    WindowingRectangle window, surface;
    uint32_t surface_flags;
} WindowingWindowDc;

/* Applies parent-client rectangles and returns the visible backing surface, if any. */
RuntimeStatus windowing_position_user_window(RuntimeContext *, GuestProcess *, WindowingHandle,
                                            WindowingWindowGeometry, bool show, bool hide, WindowingStackOrder,
                                            WindowingHandle after, WindowingHandle *surface);

/* Copies screen-space clipping rectangles and the drawing origins. Capacity and size are bytes. */
RuntimeStatus windowing_get_window_dc(RuntimeContext *, GuestProcess *, WindowingHandle, uint32_t flags,
                                       WindowingWindowDc *, void *rectangles, size_t capacity, size_t *size);

/* Lists USER handles at a screen point, children before their parent and in z-order.
 * Copies only complete handles into the byte buffer and reports the total handle count. */
RuntimeStatus windowing_user_windows_at_point(RuntimeContext *, GuestProcess *, WindowingHandle root,
                                              int32_t x, int32_t y, WindowingRatio dpi,
                                              void *out_handles, size_t capacity, size_t *out_count);

enum WindowingPaintFlags {
    WINDOWING_PAINT_ERASE = 1u << 0,
    WINDOWING_PAINT_FRAME = 1u << 1,
    WINDOWING_PAINT_INTERNAL = 1u << 2,
    WINDOWING_PAINT_CHILDREN = 1u << 3,
    WINDOWING_PAINT_BOUNDS = 1u << 4,
    WINDOWING_PAINT_DELAYED_ERASE = 1u << 5,
    WINDOWING_PAINT_CLIP_CHILDREN = 1u << 6,
    WINDOWING_PAINT_NO_CHILDREN = 1u << 7
};

typedef struct WindowingInvalidation {
    WindowingHandle window;
    WindowingRectangle bounds;
    uint32_t flags;
    bool whole_window;
} WindowingInvalidation;

typedef struct WindowingPaint {
    WindowingRectangle bounds;
    uint32_t flags;
    bool has_bounds;
} WindowingPaint;

/* Invalidates a clipped desktop rectangle and accumulates the update region.
 * Taking the update validates it. Removing WM_PAINT alone does not validate it. */
RuntimeStatus windowing_invalidate(RuntimeContext *, GuestProcess *, const WindowingInvalidation *);
RuntimeStatus windowing_take_paint(RuntimeContext *, GuestProcess *, WindowingHandle, WindowingPaint *);
/* Returns screen-coordinate rectangles when read_region is set. Capacity is in bytes.
 * Insufficient capacity reports the required bytes without validating the region. */
RuntimeStatus windowing_query_paint(RuntimeContext *, GuestProcess *, WindowingHandle, WindowingHandle after,
                                    uint32_t requested, bool children, bool read_region, void *rectangles,
                                    size_t capacity, size_t *out_bytes, WindowingHandle *out_window,
                                    WindowingPaint *out_paint);
RuntimeStatus windowing_redraw_client(RuntimeContext *, GuestProcess *, WindowingHandle, uint32_t paint_flags,
                                      bool invalidate, bool validate, bool clear_internal, bool clear_erase,
                                      bool clear_frame, const WindowingRectangle *rectangles, size_t count);

enum WindowingQueueBits {
    WINDOWING_QUEUE_KEY = 0x0001,
    WINDOWING_QUEUE_MOUSE_MOVE = 0x0002,
    WINDOWING_QUEUE_MOUSE_BUTTON = 0x0004,
    WINDOWING_QUEUE_POSTED = 0x0008,
    WINDOWING_QUEUE_TIMER = 0x0010,
    WINDOWING_QUEUE_PAINT = 0x0020,
    WINDOWING_QUEUE_SENT = 0x0040,
    WINDOWING_QUEUE_ALL_POSTED = 0x0100,
    WINDOWING_QUEUE_RAW_INPUT = 0x0400,
    WINDOWING_QUEUE_SEND_RESULT = 0x8000,
    WINDOWING_QUEUE_INPUT = WINDOWING_QUEUE_KEY | WINDOWING_QUEUE_MOUSE_MOVE |
                            WINDOWING_QUEUE_MOUSE_BUTTON | WINDOWING_QUEUE_RAW_INPUT,
    WINDOWING_QUEUE_ALL = WINDOWING_QUEUE_INPUT | WINDOWING_QUEUE_POSTED | WINDOWING_QUEUE_TIMER |
                          WINDOWING_QUEUE_PAINT | WINDOWING_QUEUE_SENT | WINDOWING_QUEUE_SEND_RESULT |
                          WINDOWING_QUEUE_ALL_POSTED
};

enum WindowingMessageCode {
    WINDOWING_WM_PAINT = 0x000f,
    WINDOWING_WM_QUIT = 0x0012,
    WINDOWING_WM_INPUT = 0x00ff,
    WINDOWING_WM_KEYDOWN = 0x0100,
    WINDOWING_WM_KEYUP = 0x0101,
    WINDOWING_WM_TIMER = 0x0113,
    WINDOWING_WM_SYSTIMER = 0x0118,
    WINDOWING_WM_MOUSEMOVE = 0x0200,
    WINDOWING_WM_LEFT_DOWN = 0x0201,
    WINDOWING_WM_LEFT_UP = 0x0202,
    WINDOWING_WM_RIGHT_DOWN = 0x0204,
    WINDOWING_WM_RIGHT_UP = 0x0205,
    WINDOWING_WM_MIDDLE_DOWN = 0x0207,
    WINDOWING_WM_MIDDLE_UP = 0x0208,
    WINDOWING_WM_MOUSEWHEEL = 0x020a,
    WINDOWING_WM_MOUSEHWHEEL = 0x020e
};

enum { WINDOWING_HID_MAX_INPUT_SIZE = 17 };

typedef enum WindowingRawInputType {
    WINDOWING_RAW_MOUSE,
    WINDOWING_RAW_KEYBOARD,
    WINDOWING_RAW_HID,
    WINDOWING_RAW_TYPE_COUNT
} WindowingRawInputType;

enum { WINDOWING_RAW_REPORT_CAPACITY = 24 };

typedef struct WindowingRawInputRegistration {
    uint32_t device, target;
    bool input_sink, no_legacy;
} WindowingRawInputRegistration;

typedef struct WindowingMessage {
    WindowingHandle window;
    uint64_t parameter, detail;
    uint64_t send_token;
    uint64_t time_ms;
    uint32_t code, category;
    int32_t x, y;
    uint64_t input_info;
    uint32_t input_id, input_flags, input_origin;
    uint32_t raw_device;
    uint8_t raw_type, raw_size, raw_report[WINDOWING_RAW_REPORT_CAPACITY];
} WindowingMessage;

/* Replace the process's subscriptions. A zero device leaves that type unsubscribed. */
RuntimeStatus windowing_register_raw_input(RuntimeContext *, GuestProcess *,
                                           const WindowingRawInputRegistration registrations[WINDOWING_RAW_TYPE_COUNT]);

typedef struct WindowingMessageFilter {
    uint32_t thread_id;
    uint32_t categories;
    WindowingHandle window;
    uint32_t first_code, last_code;
    bool remove;
    bool acknowledge_input;
    uint32_t skip_input_id;
} WindowingMessageFilter;

/* Acknowledges a previously read hardware message on the specified queue. */
RuntimeStatus windowing_accept_input(RuntimeContext *, GuestProcess *, uint32_t thread_id, uint32_t input_id);

#define WINDOWING_THREAD_MESSAGES UINT64_MAX
#define WINDOWING_NO_TIMER_DEADLINE UINT64_MAX

typedef struct WindowingQueueStatus {
    uint32_t wake_bits, changed_bits;
    /* Earliest future expiration, or WINDOWING_NO_TIMER_DEADLINE. */
    uint64_t next_timer_ms;
} WindowingQueueStatus;

/* Post copies a message. The target window determines the thread, or use thread_id
 * for a thread message. Set category and send_token to zero and post quit separately. */
RuntimeStatus windowing_post_message(RuntimeContext *, GuestProcess *, uint32_t thread_id, const WindowingMessage *);
RuntimeStatus windowing_post_quit(RuntimeContext *, GuestProcess *, uint32_t thread_id, uint32_t exit_code);

/* Queues a cross-thread send and returns its completion token. The bridge dispatches
 * same-thread sends directly. Target destruction cancels outstanding sends. */
RuntimeStatus windowing_send_message(RuntimeContext *, GuestProcess *, uint32_t sender_thread_id,
                                     const WindowingMessage *, uint64_t *out_token);
/* Queues a notification for the specified thread and returns its delivery token.
 * The notification needs no reply and takes priority over posted messages. */
RuntimeStatus windowing_send_notification(RuntimeContext *, GuestProcess *, uint32_t receiver_thread_id,
                                           const WindowingMessage *, uint64_t *out_token);
RuntimeStatus windowing_reply_message(RuntimeContext *, GuestProcess *, uint32_t receiver_thread_id,
                                      uint64_t token, uint64_t result);
RuntimeStatus windowing_take_send_result(RuntimeContext *, GuestProcess *, uint32_t sender_thread_id,
                                         uint64_t token, uint64_t *out_result);

/* Receives a send first, regardless of filter. Then checks posted messages,
 * quit, input, paint and timers. A zero category mask selects all categories. */
RuntimeStatus windowing_get_message(RuntimeContext *, GuestProcess *, const WindowingMessageFilter *,
                                    WindowingMessage *out_message);

/* Changed bits latch until inspected, acknowledged, or drained. The waitable
 * signals on matching wake or changed bits and stays signaled after teardown.
 * The caller releases its owned waitable reference with server_object_release. */
RuntimeStatus windowing_get_queue_status(RuntimeContext *, GuestProcess *, uint32_t thread_id,
                                         uint32_t acknowledge_mask, WindowingQueueStatus *);
RuntimeStatus windowing_set_queue_mask(RuntimeContext *, GuestProcess *, uint32_t thread_id,
                                       uint32_t wake_mask, uint32_t changed_mask);
RuntimeStatus windowing_get_queue_waitable(RuntimeContext *, GuestProcess *, uint32_t thread_id, ServerObject **);

typedef struct WindowingTimer {
    uint32_t thread_id;
    WindowingHandle window;
    uint64_t identifier, period_ms, callback;
    uint32_t message;
} WindowingTimer;

/* Set replaces a timer with the same window, identifier and message.
 * A zero message selects WM_TIMER. For thread timers, unknown IDs allocate a new ID.
 * The event pump sets its monotonic millisecond clock before the first timer
 * and advances it at each deadline. Removing a timer message reschedules it. */
RuntimeStatus windowing_set_timer(RuntimeContext *, GuestProcess *, const WindowingTimer *, uint64_t *out_identifier);
RuntimeStatus windowing_kill_timer(RuntimeContext *, GuestProcess *, uint32_t thread_id,
                                   WindowingHandle window, uint64_t identifier);
RuntimeStatus windowing_advance_timers(RuntimeContext *, uint64_t now_ms);

/* The station clipboard is opened exclusively by a thread. Set copies data,
 * get copies into caller storage and returns required size on LIMIT_REACHED.
 * A window may own data beyond close. Destroying it leaves rendered data intact. */
RuntimeStatus windowing_open_clipboard(RuntimeContext *, GuestProcess *, uint32_t thread_id, WindowingHandle window);
RuntimeStatus windowing_empty_clipboard(RuntimeContext *, GuestProcess *, uint32_t thread_id);
RuntimeStatus windowing_close_clipboard(RuntimeContext *, GuestProcess *, uint32_t thread_id);
/* Closes the clipboard and returns its owner and the viewer to notify after changes. */
RuntimeStatus windowing_finish_clipboard(RuntimeContext *, GuestProcess *, uint32_t thread_id,
                                         uint32_t *viewer, uint32_t *owner);
RuntimeStatus windowing_set_clipboard(RuntimeContext *, GuestProcess *, uint32_t thread_id,
                                      uint32_t format, const void *data, size_t size);
RuntimeStatus windowing_get_clipboard(RuntimeContext *, GuestProcess *, uint32_t thread_id,
                                      uint32_t format, void *data, size_t capacity, size_t *out_size);
RuntimeStatus windowing_clipboard_owner(RuntimeContext *, GuestProcess *, WindowingHandle *);
RuntimeStatus windowing_clipboard_formats(RuntimeContext *, GuestProcess *, uint32_t format, void *records,
                                         size_t capacity, uint32_t *count);
RuntimeStatus windowing_next_clipboard_format(RuntimeContext *, GuestProcess *, uint32_t thread, uint32_t previous,
                                              uint32_t *next);
RuntimeStatus windowing_release_clipboard(RuntimeContext *, GuestProcess *, uint32_t owner, uint32_t *viewer);
RuntimeStatus windowing_clipboard_viewer(RuntimeContext *, GuestProcess *, uint32_t viewer, uint32_t previous,
                                         uint32_t *old_viewer, uint32_t *owner);
RuntimeStatus windowing_clipboard_listener(RuntimeContext *, GuestProcess *, uint32_t window, bool add);

typedef struct WindowingClipboardInfo {
    uint32_t window, owner, viewer, sequence;
} WindowingClipboardInfo;

/* Returns the station clipboard's current USER handles and change sequence. */
RuntimeStatus windowing_clipboard_info(RuntimeContext *, GuestProcess *, WindowingClipboardInfo *);

typedef struct WindowingHook {
    uint32_t thread_id;
    uint32_t target_thread_id;
    int32_t type;
    uint64_t callback;
    bool unicode;
} WindowingHook;

typedef struct WindowingHookQuery {
    uint32_t thread_id, handle;
    int32_t type;
    bool begin, next;
} WindowingHookQuery;

typedef struct WindowingHookResult {
    WindowingHook hook;
    uint32_t handle;
    size_t module_size;
} WindowingHookResult;

/* Registers a desktop hook and copies its optional module name. */
RuntimeStatus windowing_install_hook(RuntimeContext *, GuestProcess *, const WindowingHook *,
                                     const void *module, size_t module_size, uint32_t *out_handle);
/* Removes a hook by USER handle or by the calling thread, type and callback. */
RuntimeStatus windowing_remove_hook(RuntimeContext *, GuestProcess *, uint32_t thread_id, uint32_t handle,
                                    int32_t type, uint64_t callback);
/* Copies one hook and its module name. A successful empty result has handle zero. */
RuntimeStatus windowing_query_hook(RuntimeContext *, GuestProcess *, const WindowingHookQuery *,
                                   WindowingHookResult *, void *module, size_t capacity);
/* Releases a chain opened by a successful nonempty begin query. */
RuntimeStatus windowing_finish_hook_chain(RuntimeContext *, GuestProcess *, uint32_t thread_id, int32_t type);

typedef enum WindowingSurfaceKind {
    WINDOWING_SURFACE_GDI = 1,
    WINDOWING_SURFACE_OPENGL,
    WINDOWING_SURFACE_VULKAN
} WindowingSurfaceKind;

typedef struct WindowingSurface {
    uint32_t process_id;
    WindowingHandle window;
    WindowingSurfaceKind kind;
    uint64_t token, publication;
} WindowingSurface;

/* Direct graphics entry points. A nonzero token identifies a provider-owned
 * surface without transferring ownership. Withdraw the same token before
 * releasing it. Active selection returns the latest visible publication. */
RuntimeStatus windowing_publish_surface(RuntimeContext *, GuestProcess *, WindowingHandle,
                                        WindowingSurfaceKind, uint64_t token, uint64_t *out_publication);
RuntimeStatus windowing_withdraw_surface(RuntimeContext *, GuestProcess *, const WindowingSurface *);
RuntimeStatus windowing_active_surface(RuntimeContext *, WindowingSurface *);

enum WindowingSwitchButton {
    WINDOWING_SWITCH_A = 1u << 0, WINDOWING_SWITCH_B = 1u << 1,
    WINDOWING_SWITCH_X = 1u << 2, WINDOWING_SWITCH_Y = 1u << 3,
    WINDOWING_SWITCH_STICK_LEFT = 1u << 4, WINDOWING_SWITCH_STICK_RIGHT = 1u << 5,
    WINDOWING_SWITCH_L = 1u << 6, WINDOWING_SWITCH_R = 1u << 7,
    WINDOWING_SWITCH_ZL = 1u << 8, WINDOWING_SWITCH_ZR = 1u << 9,
    WINDOWING_SWITCH_PLUS = 1u << 10, WINDOWING_SWITCH_MINUS = 1u << 11,
    WINDOWING_SWITCH_LEFT = 1u << 12, WINDOWING_SWITCH_UP = 1u << 13,
    WINDOWING_SWITCH_RIGHT = 1u << 14, WINDOWING_SWITCH_DOWN = 1u << 15
};

enum WindowingXInputButton {
    WINDOWING_XINPUT_UP = 0x0001, WINDOWING_XINPUT_DOWN = 0x0002,
    WINDOWING_XINPUT_LEFT = 0x0004, WINDOWING_XINPUT_RIGHT = 0x0008,
    WINDOWING_XINPUT_START = 0x0010, WINDOWING_XINPUT_BACK = 0x0020,
    WINDOWING_XINPUT_STICK_LEFT = 0x0040, WINDOWING_XINPUT_STICK_RIGHT = 0x0080,
    WINDOWING_XINPUT_SHOULDER_LEFT = 0x0100, WINDOWING_XINPUT_SHOULDER_RIGHT = 0x0200,
    WINDOWING_XINPUT_A = 0x1000, WINDOWING_XINPUT_B = 0x2000,
    WINDOWING_XINPUT_X = 0x4000, WINDOWING_XINPUT_Y = 0x8000
};

typedef struct WindowingSwitchPad {
    uint64_t buttons;
    int16_t left_x, left_y, right_x, right_y;
    bool connected;
} WindowingSwitchPad;

typedef struct WindowingGamepad {
    uint32_t packet;
    uint16_t buttons;
    uint8_t left_trigger, right_trigger;
    int16_t left_x, left_y, right_x, right_y;
    bool connected;
} WindowingGamepad;

typedef enum WindowingHidProfile {
    WINDOWING_HID_LEGACY_GAMEPAD,
    WINDOWING_HID_XBOX_GAMEPAD
} WindowingHidProfile;

enum { WINDOWING_HID_QUEUE_DEFAULT = 32, WINDOWING_HID_QUEUE_MIN = 2, WINDOWING_HID_QUEUE_MAX = 512 };

typedef struct WindowingHidDescription {
    const uint8_t *report_descriptor;
    size_t descriptor_size;
    size_t input_size;
    uint16_t vendor_id, product_id, version;
} WindowingHidDescription;

/* Returns the profile's immutable report descriptor and input length, including the report ID byte. */
const WindowingHidDescription *windowing_hid_description(WindowingHidProfile);
/* Starts an independent reader at the current gamepad report. */
RuntimeStatus windowing_hid_start_reader(RuntimeContext *, uint64_t *cursor);
/* Reports whether the active input profile exposes a gamepad. */
bool windowing_hid_presented(RuntimeContext *);
/* Checks whether the reader's next report is available without consuming it. */
bool windowing_hid_report_ready(RuntimeContext *, uint64_t cursor);
/* Reads the next retained report, or the current snapshot when cursor is NULL. */
RuntimeStatus windowing_hid_read(RuntimeContext *, WindowingHidProfile, uint64_t *cursor,
                                 size_t queue_depth, void *report, size_t capacity);

typedef struct WindowingOskState {
    uint64_t generation;
    bool visible;
} WindowingOskState;

typedef struct WindowingInputObserver {
    void (*gamepad_changed)(void *context, const WindowingGamepad *);
    void (*osk_changed)(void *context, const WindowingOskState *);
    void *context;
    void (*raw_input_failed)(void *context, RuntimeStatus status);
} WindowingInputObserver;

/* The input pump serializes submissions and observer changes. Callback arguments
 * are borrowed snapshots, delivered without the module lock. NULL removes the
 * observer. HID and XInput consume the same gamepad state. */
RuntimeStatus windowing_observe_input(RuntimeContext *, const WindowingInputObserver *);
RuntimeStatus windowing_submit_pad(RuntimeContext *, const WindowingSwitchPad *);
RuntimeStatus windowing_poll_switch_pad(RuntimeContext *);
RuntimeStatus windowing_set_keyboard_mouse_mode(RuntimeContext *, bool enabled);
/* Called on each pad sample before guest delivery. Return true to suppress pad and touch
 * input for this sample. The callback must not reenter windowing. */
/* Filters the pad in place. Return true to suppress the complete display sample. */
typedef bool (*WindowingPadCapture)(void *context, WindowingSwitchPad *, uint64_t now_ns);
RuntimeStatus windowing_capture_pad(RuntimeContext *, WindowingPadCapture, void *context);
enum { WINDOWING_PAD_SOURCES = 24, WINDOWING_PAD_CHORD_CAPACITY = 4 };

typedef struct WindowingPadProfile {
    uint16_t keyboard[WINDOWING_PAD_SOURCES][WINDOWING_PAD_CHORD_CAPACITY];
    uint16_t controller[WINDOWING_PAD_SOURCES][WINDOWING_PAD_CHORD_CAPACITY];
    uint32_t left_deadzone, right_deadzone;
    uint32_t gyro_mode, gyro_button, gyro_joycon, gyro_sensitivity, pointer_visible;
    bool keyboard_mouse, gyro_detached;
} WindowingPadProfile;

/* Translates a named Switch input source to its profile index, or returns NOT_FOUND. */
RuntimeStatus windowing_pad_source_index(const char *name, size_t *out_index);
/* Copies a profile. Zero codes are unbound. NULL restores the built-in mappings. */
RuntimeStatus windowing_set_pad_profile(RuntimeContext *, const WindowingPadProfile *);
RuntimeStatus windowing_get_gamepad(RuntimeContext *, uint32_t player_index, WindowingGamepad *);
bool windowing_gyro_pointer_active(const WindowingPadProfile *profile, bool handheld, uint64_t held_buttons,
                                   bool toggle_enabled);
RuntimeStatus windowing_gyro_aim(RuntimeContext *, float *out_x, float *out_y);
RuntimeStatus windowing_cursor_shown(RuntimeContext *, bool *out_shown);

/* OSK providers use the ordinary key input path for key delivery. Showing
 * the OSK neutralizes gamepad controls without disconnecting the device. */
RuntimeStatus windowing_get_switch_pad(RuntimeContext *, WindowingSwitchPad *);
RuntimeStatus windowing_set_osk(RuntimeContext *, bool visible);
RuntimeStatus windowing_get_osk(RuntimeContext *, WindowingOskState *);

enum {
    WINDOWING_DISPLAY_KEY_EVENTS = 768,
    WINDOWING_POINTER_LEFT = 1u << 0,
    WINDOWING_POINTER_RIGHT = 1u << 1,
    WINDOWING_POINTER_MIDDLE = 1u << 2,
    WINDOWING_POINTER_BACK = 1u << 3,
    WINDOWING_POINTER_FORWARD = 1u << 4
};

typedef struct WindowingDisplayKeyEvent {
    uint16_t code, down;
} WindowingDisplayKeyEvent;

typedef struct WindowingPointer {
    int32_t x, y;
    uint32_t buttons;
    bool moved;
} WindowingPointer;

typedef struct WindowingDisplayInput {
    WindowingDisplayKeyEvent keys[WINDOWING_DISPLAY_KEY_EVENTS];
    uint32_t key_count, buttons, pressed, released;
    int32_t x, y, dx, dy, wheel, horizontal_wheel;
    bool moved, placed;
} WindowingDisplayInput;

typedef struct WindowingDisplaySample {
    WindowingSwitchPad pad;
    uint64_t now_ns;
    int32_t touch_x, touch_y;
    int32_t wheel, horizontal_wheel;
    float gyro_vx, gyro_vy;
    bool touching, gyro_active;
} WindowingDisplaySample;

typedef struct WindowingOskFrame {
    int32_t x, y;
    uint32_t width, height, generation;
} WindowingOskFrame;

/* Submit a native input sample in 1280x720 touch coordinates and monotonic time.
 * Drain consumes button/key transitions, relative movement and wheel deltas. */
RuntimeStatus windowing_submit_display_sample(RuntimeContext *, const WindowingDisplaySample *);
RuntimeStatus windowing_pointer_poll(RuntimeContext *, WindowingPointer *);
RuntimeStatus windowing_take_display_input(RuntimeContext *, WindowingDisplayInput *);
RuntimeStatus windowing_pointer_follow(RuntimeContext *, int32_t x, int32_t y);
RuntimeStatus windowing_pointer_set_position(RuntimeContext *, int32_t x, int32_t y);
/* Clamps pointer input to a raw display rectangle. NULL restores the full display. */
RuntimeStatus windowing_set_display_cursor_bounds(RuntimeContext *, const WindowingRectangle *clip);
RuntimeStatus windowing_set_cursor_visible(RuntimeContext *, bool visible);

enum {
    WINDOWING_CURSOR_WIDTH = 12,
    WINDOWING_CURSOR_HEIGHT = 19
};

typedef struct WindowingCursorFrame {
    int32_t x, y;
    uint32_t pixels[WINDOWING_CURSOR_WIDTH * WINDOWING_CURSOR_HEIGHT];
} WindowingCursorFrame;

RuntimeStatus windowing_cursor_frame(RuntimeContext *, WindowingCursorFrame *out_frame);

/* Get visible overlay geometry, or NOT_FOUND when hidden. Copy into caller-owned
 * BGRA or RGBA rows and return the generation copied. Stride is measured in bytes. */
RuntimeStatus windowing_osk_frame(RuntimeContext *, uint32_t width, uint32_t height, WindowingOskFrame *);
RuntimeStatus windowing_osk_copy(RuntimeContext *, uint32_t width, uint32_t height, void *pixels,
                                 size_t stride_bytes, bool rgba, uint32_t *out_generation);
/* Writes straight-alpha BGRA for GPU blending. A full-size destination places the keyboard at its screen location. */
RuntimeStatus windowing_osk_copy_blended(RuntimeContext *, uint32_t width, uint32_t height, void *pixels,
                                         size_t stride_bytes, bool full_size, uint32_t *out_generation);

/* Read a change counter and paint the current pointer and keyboard into an RGBA screen.
 * The optional bounds receive the union of the pixels touched by both overlays. */
RuntimeStatus windowing_display_generation(RuntimeContext *, uint64_t *out_generation);
RuntimeStatus windowing_draw_display(RuntimeContext *, uint32_t *pixels, uint32_t width, uint32_t height,
                                     size_t stride_pixels, WindowingRectangle *out_bounds);

typedef struct WindowingKeyInput {
    uint8_t virtual_key, scan_code;
    bool down, extended;
} WindowingKeyInput;

enum WindowingMouseButton {
    WINDOWING_MOUSE_LEFT = 1, WINDOWING_MOUSE_RIGHT = 2,
    WINDOWING_MOUSE_MIDDLE = 16, WINDOWING_MOUSE_EXTRA1 = 32, WINDOWING_MOUSE_EXTRA2 = 64
};

typedef struct WindowingMouseInput {
    int32_t x, y;
    int16_t wheel, horizontal_wheel;
    uint32_t buttons;
} WindowingMouseInput;

typedef struct WindowingInputState {
    uint64_t keys_down[4];
    int32_t mouse_x, mouse_y;
    uint32_t mouse_buttons;
} WindowingInputState;

/* Enqueue input to an owned window, recording key and pointer state on its desktop.
 * Mouse buttons are a complete snapshot of the three supported Win32 buttons. */
RuntimeStatus windowing_submit_key(RuntimeContext *, GuestProcess *, WindowingHandle, const WindowingKeyInput *);
RuntimeStatus windowing_submit_mouse(RuntimeContext *, GuestProcess *, WindowingHandle, const WindowingMouseInput *);
RuntimeStatus windowing_get_input(RuntimeContext *, GuestProcess *, uint32_t thread_id, WindowingInputState *);

enum WindowingMousePacketFlags {
    WINDOWING_MOUSE_MOVE = 0x0001, WINDOWING_MOUSE_LEFT_DOWN = 0x0002, WINDOWING_MOUSE_LEFT_UP = 0x0004,
    WINDOWING_MOUSE_RIGHT_DOWN = 0x0008, WINDOWING_MOUSE_RIGHT_UP = 0x0010,
    WINDOWING_MOUSE_MIDDLE_DOWN = 0x0020, WINDOWING_MOUSE_MIDDLE_UP = 0x0040,
    WINDOWING_MOUSE_EXTRA_DOWN = 0x0080, WINDOWING_MOUSE_EXTRA_UP = 0x0100,
    WINDOWING_MOUSE_WHEEL = 0x0800, WINDOWING_MOUSE_HORIZONTAL_WHEEL = 0x1000,
    WINDOWING_MOUSE_ABSOLUTE = 0x8000
};

enum WindowingInputOrigin {
    WINDOWING_INPUT_HARDWARE = 1, WINDOWING_INPUT_INJECTED = 2
};

typedef struct WindowingHardwareInput {
    uint32_t window, time, flags, origin;
    uint64_t info;
    int32_t x, y;
    uint32_t mouse_data;
    uint16_t unicode;
    WindowingKeyInput key;
    bool keyboard, unicode_packet;
} WindowingHardwareInput;

typedef struct WindowingCursorPosition {
    int32_t previous_x, previous_y, x, y;
} WindowingCursorPosition;

/* Routes a hardware packet on the caller's desktop and reports the cursor change. */
RuntimeStatus windowing_send_hardware_input(RuntimeContext *, GuestProcess *, uint32_t thread_id,
                                            const WindowingHardwareInput *, WindowingCursorPosition *);

enum WindowingCursorFlags {
    WINDOWING_CURSOR_HANDLE = 1, WINDOWING_CURSOR_COUNT = 2, WINDOWING_CURSOR_POSITION = 4,
    WINDOWING_CURSOR_CLIP = 8, WINDOWING_CURSOR_NO_CLIP = 16, WINDOWING_CURSOR_FULLSCREEN_CLIP = 32
};

typedef struct WindowingCursorChange {
    uint32_t flags, handle;
    int32_t count, x, y;
    WindowingRectangle clip;
} WindowingCursorChange;

typedef struct WindowingCursorResult {
    uint32_t previous_handle, changed;
    int32_t previous_count;
    WindowingCursorPosition position;
    WindowingRectangle clip;
} WindowingCursorResult;

/* Updates thread cursor appearance and desktop position or clipping. */
RuntimeStatus windowing_change_cursor(RuntimeContext *, GuestProcess *, uint32_t thread_id,
                                     const WindowingCursorChange *, WindowingCursorResult *);

typedef struct WindowingClassWindows {
    uint32_t parent, child, atom;
    const uint16_t *name;
    size_t units;
} WindowingClassWindows;

/* Reparents an existing USER window and returns the previous and full new parent handles. */
RuntimeStatus windowing_set_user_parent(RuntimeContext *, GuestProcess *, uint32_t window, uint32_t parent,
                                       uint32_t *old_parent, uint32_t *full_parent);
/* Copies closest-first USER ancestors and returns the full count, even if truncated. */
RuntimeStatus windowing_user_parents(RuntimeContext *, GuestProcess *, uint32_t window,
                                    void *handles, size_t capacity, size_t *count);
/* Lists matching child USER handles after the optional preceding child. */
RuntimeStatus windowing_class_windows(RuntimeContext *, GuestProcess *, uint32_t thread_id,
                                     const WindowingClassWindows *, void *handles, size_t capacity, size_t *count);
/* Computes the client-coordinate offset and RTL mirroring between USER windows. */
RuntimeStatus windowing_user_offset(RuntimeContext *, GuestProcess *, uint32_t from, uint32_t to,
                                   WindowingRatio dpi, int32_t *x, int32_t *y, bool *mirror);

typedef enum WindowingCoordinates {
    WINDOWING_COORDINATES_CLIENT, WINDOWING_COORDINATES_WINDOW,
    WINDOWING_COORDINATES_PARENT, WINDOWING_COORDINATES_SCREEN
} WindowingCoordinates;

typedef struct WindowingUserRectangles {
    WindowingRectangle window, client, visible;
} WindowingUserRectangles;

/* Returns current window rectangles in the requested coordinate space and DPI. */
RuntimeStatus windowing_user_rectangles(RuntimeContext *, GuestProcess *, uint32_t window,
                                       WindowingCoordinates, WindowingRatio, WindowingUserRectangles *);

typedef enum WindowingOpcode {
    WINDOWING_GET_QUEUE_WAITABLE = 113,
    WINDOWING_SET_QUEUE_MASK = 116,
    WINDOWING_GET_QUEUE_STATUS = 117,
    WINDOWING_SEND_MESSAGE = 119,
    WINDOWING_POST_QUIT = 120,
    WINDOWING_GET_MESSAGE = 122,
    WINDOWING_REPLY_MESSAGE = 123,
    WINDOWING_GET_MESSAGE_REPLY = 125,
    WINDOWING_SET_TIMER = 126,
    WINDOWING_KILL_TIMER = 127,
    WINDOWING_CREATE_WINDOW = 142,
    WINDOWING_DESTROY_WINDOW = 143,
    WINDOWING_GET_WINDOW_TREE = 155,
    WINDOWING_POSITION_WINDOW = 156,
    WINDOWING_GET_UPDATE_REGION = 164,
    WINDOWING_REDRAW_WINDOW = 166,
    WINDOWING_CREATE_STATION = 171,
    WINDOWING_OPEN_STATION = 172,
    WINDOWING_GET_PROCESS_STATION = 175,
    WINDOWING_SET_PROCESS_STATION = 176,
    WINDOWING_CREATE_DESKTOP = 178,
    WINDOWING_OPEN_DESKTOP = 179,
    WINDOWING_GET_THREAD_DESKTOP = 183,
    WINDOWING_SET_THREAD_DESKTOP = 184
} WindowingOpcode;

/* Normalized in-process bridge payloads, not the Wine wire layout.
 * Replies contain the corresponding public operation's output value. */
typedef struct WindowingServerQueueRequest {
    uint32_t thread_id, wake_mask, changed_mask, acknowledge_mask;
} WindowingServerQueueRequest;

typedef struct WindowingServerMessageRequest {
    uint32_t thread_id;
    bool posted;
    WindowingMessage message;
} WindowingServerMessageRequest;

typedef struct WindowingServerReplyRequest {
    uint32_t thread_id;
    uint64_t token, result;
} WindowingServerReplyRequest;

typedef struct WindowingServerThreadRequest {
    uint32_t thread_id, exit_code;
    WindowingHandle handle;
} WindowingServerThreadRequest;

typedef struct WindowingServerNamedRequest {
    WindowingHandle station;
    const char *name;
} WindowingServerNamedRequest;

typedef struct WindowingServerPositionRequest {
    WindowingHandle window;
    WindowingRectangle bounds;
    bool visible;
} WindowingServerPositionRequest;

extern const RuntimeModule windowing_module;

#ifdef __cplusplus
}
#endif

#endif
