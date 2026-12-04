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

enum WindowingPaintFlags {
    WINDOWING_PAINT_ERASE = 1u << 0,
    WINDOWING_PAINT_FRAME = 1u << 1,
    WINDOWING_PAINT_INTERNAL = 1u << 2,
    WINDOWING_PAINT_CHILDREN = 1u << 3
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

/* Invalidates a clipped desktop rectangle and coalesces the update bounds.
 * Taking the update validates it. Removing WM_PAINT alone does not validate it. */
RuntimeStatus windowing_invalidate(RuntimeContext *, GuestProcess *, const WindowingInvalidation *);
RuntimeStatus windowing_take_paint(RuntimeContext *, GuestProcess *, WindowingHandle, WindowingPaint *);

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
    WINDOWING_WM_KEYDOWN = 0x0100,
    WINDOWING_WM_KEYUP = 0x0101,
    WINDOWING_WM_TIMER = 0x0113,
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

typedef struct WindowingMessage {
    WindowingHandle window;
    uint64_t parameter, detail;
    uint64_t send_token;
    uint64_t time_ms;
    uint32_t code, category;
    int32_t x, y;
} WindowingMessage;

typedef struct WindowingMessageFilter {
    uint32_t thread_id;
    uint32_t categories;
    WindowingHandle window;
    uint32_t first_code, last_code;
    bool remove;
} WindowingMessageFilter;

#define WINDOWING_THREAD_MESSAGES UINT64_MAX
#define WINDOWING_NO_TIMER_DEADLINE UINT64_MAX

typedef struct WindowingQueueStatus {
    uint32_t wake_bits, changed_bits;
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
} WindowingTimer;

/* Set replaces a timer. For thread timers, unknown IDs allocate a new ID.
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
RuntimeStatus windowing_set_clipboard(RuntimeContext *, GuestProcess *, uint32_t thread_id,
                                      uint32_t format, const void *data, size_t size);
RuntimeStatus windowing_get_clipboard(RuntimeContext *, GuestProcess *, uint32_t thread_id,
                                      uint32_t format, void *data, size_t capacity, size_t *out_size);
RuntimeStatus windowing_clipboard_owner(RuntimeContext *, GuestProcess *, WindowingHandle *);

typedef struct WindowingHook {
    uint32_t thread_id;
    uint32_t target_thread_id;
    int32_t type;
    uint64_t callback;
} WindowingHook;

/* Hooks belong to their installing thread and desktop. A zero target means
 * desktop-wide. The bridge enumerates newest first and invokes guest callbacks. */
RuntimeStatus windowing_install_hook(RuntimeContext *, GuestProcess *, const WindowingHook *, WindowingHandle *);
RuntimeStatus windowing_remove_hook(RuntimeContext *, GuestProcess *, WindowingHandle);
RuntimeStatus windowing_next_hook(RuntimeContext *, GuestProcess *, uint32_t thread_id, int32_t type,
                                  WindowingHandle after, WindowingHandle *out_handle, WindowingHook *out_hook);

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

typedef struct WindowingOskState {
    uint64_t generation;
    bool visible;
} WindowingOskState;

typedef struct WindowingInputObserver {
    void (*gamepad_changed)(void *context, const WindowingGamepad *);
    void (*osk_changed)(void *context, const WindowingOskState *);
    void *context;
} WindowingInputObserver;

/* The input pump serializes submissions and observer changes. Callback arguments
 * are borrowed snapshots, delivered without the module lock. NULL removes the
 * observer. HID and XInput consume the same gamepad state. */
RuntimeStatus windowing_observe_input(RuntimeContext *, const WindowingInputObserver *);
RuntimeStatus windowing_submit_pad(RuntimeContext *, const WindowingSwitchPad *);
RuntimeStatus windowing_poll_switch_pad(RuntimeContext *);
RuntimeStatus windowing_set_keyboard_mouse_mode(RuntimeContext *, bool enabled);
RuntimeStatus windowing_get_gamepad(RuntimeContext *, uint32_t player_index, WindowingGamepad *);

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
    bool touching;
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
RuntimeStatus windowing_set_cursor_visible(RuntimeContext *, bool visible);

/* Get visible overlay geometry, or NOT_FOUND when hidden. Copy into caller-owned
 * BGRA or RGBA rows and return the generation copied. Stride is measured in bytes. */
RuntimeStatus windowing_osk_frame(RuntimeContext *, uint32_t width, uint32_t height, WindowingOskFrame *);
RuntimeStatus windowing_osk_copy(RuntimeContext *, uint32_t width, uint32_t height, void *pixels,
                                 size_t stride_bytes, bool rgba, uint32_t *out_generation);

/* Read a change counter and paint the current pointer and keyboard into an RGBA screen. */
RuntimeStatus windowing_display_generation(RuntimeContext *, uint64_t *out_generation);
RuntimeStatus windowing_draw_display(RuntimeContext *, uint32_t *pixels, uint32_t width, uint32_t height,
                                     size_t stride_pixels);

typedef struct WindowingKeyInput {
    uint8_t virtual_key, scan_code;
    bool down, extended;
} WindowingKeyInput;

enum WindowingMouseButton {
    WINDOWING_MOUSE_LEFT = 1, WINDOWING_MOUSE_RIGHT = 2,
    WINDOWING_MOUSE_MIDDLE = 16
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
