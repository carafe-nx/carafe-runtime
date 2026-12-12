#ifndef CARAFE_WINDOWING_INTERNAL_H
#define CARAFE_WINDOWING_INTERNAL_H

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "runtime.h"
#include "memory.h"
#include "synchronization.h"
#include "windowing.h"

enum { WINDOWING_DEFAULT_DPI = 96 };

__attribute__((visibility("hidden")))
RuntimeStatus windowing_kill_timer_message(RuntimeContext *, GuestProcess *, const WindowingTimer *);

#ifdef __SWITCH__
#include <switch.h>
#endif

typedef struct WindowingState WindowingState;
typedef struct WindowingGuest WindowingGuest;
typedef struct WindowingStation WindowingStation;
typedef struct WindowingDesktop WindowingDesktop;
typedef struct WindowingThread WindowingThread;
typedef struct WindowingWindow WindowingWindow;
typedef struct WindowingPublication WindowingPublication;
typedef struct WindowingQueuedMessage WindowingQueuedMessage;
typedef struct WindowingSend WindowingSend;
typedef struct WindowingTimerEntry WindowingTimerEntry;
typedef struct WindowingClipboardFormat WindowingClipboardFormat;
typedef struct WindowingHookEntry WindowingHookEntry;
typedef struct WindowingSession WindowingSession;
typedef struct WindowingClass WindowingClass;
typedef struct WindowingProperty WindowingProperty;
typedef struct WindowingAtom WindowingAtom;
typedef struct WindowingInputEdge WindowingInputEdge;

typedef enum WindowingObjectType {
    WINDOWING_OBJECT_STATION = 1,
    WINDOWING_OBJECT_DESKTOP,
    WINDOWING_OBJECT_WINDOW
} WindowingObjectType;

enum { WINDOWING_HOOK_KIND_COUNT = 17 };

typedef struct WindowingObject {
    WindowingGuest *guest;
    WindowingState *state;
    WindowingHandle handle;
} WindowingObject;

typedef struct WindowingMessageList {
    WindowingQueuedMessage *head, **tail;
} WindowingMessageList;

enum { WINDOWING_TOUCH_WIDTH = 1280, WINDOWING_TOUCH_HEIGHT = 720, WINDOWING_OSK_EVENT_CAPACITY = 128 };
enum { WINDOWING_STYLE_VISIBLE = 0x10000000, WINDOWING_STYLE_LAYERED = 0x00080000 };

typedef struct WindowingTimedKey {
    WindowingDisplayKeyEvent event;
    uint64_t due;
} WindowingTimedKey;

typedef struct WindowingFloatingKeyboard {
    uint32_t selection_row, selection_column, repeating, ignored;
    uint64_t repeat_at, last_due;
    size_t read_key, pending_keys;
    WindowingTimedKey keys[WINDOWING_OSK_EVENT_CAPACITY];
    bool shifted, caps, at_top, touch_consumed;
} WindowingFloatingKeyboard;

typedef struct WindowingDisplayState {
    WindowingFloatingKeyboard keyboard;
    WindowingRectangle pointer_bounds;
    uint64_t generation, now_ns, pad_buttons, swallowed_buttons;
    uint64_t held_keys[4], pressed_keys[4], released_keys[4], delivered_keys[4];
    double x, y, motion_x, motion_y;
    int32_t sent_x, sent_y, wheel, horizontal_wheel;
    uint32_t buttons, pressed, released;
    uint32_t pad_wheels;
    bool sampled, moved, placed, last_poll_moved, cursor_visible;
} WindowingDisplayState;

struct WindowingState {
    RuntimeContext *context;
    WindowingState *next;
    pthread_mutex_t lock;
    HandleTable *handles;
    SynchronizationDomain *synchronization;
    WindowingGuest *guests;
    WindowingPublication *publications;
    WindowingSession *session;
    WindowingAtom *system_atoms, *user_atoms;
    WindowingInputEdge *input_edges;
    uint64_t clock_ms, next_publication, next_send;
    uint32_t next_input_id;
    WindowingInputObserver input_observer;
    WindowingPadCapture pad_capture;
    void *pad_capture_context;
    WindowingSwitchPad raw_pad;
    WindowingPadProfile pad_profile;
    WindowingGamepad gamepad;
    WindowingGamepad hid_history[WINDOWING_HID_QUEUE_MAX];
    uint64_t hid_sequence;
    WindowingOskState osk;
    WindowingDisplayState display;
    float gyro_vx, gyro_vy;
    bool keyboard_mouse_mode, pad_profile_configured;
    bool gyro_enabled, gyro_chord_held, gyro_active;
#ifdef __SWITCH__
    PadState pad;
    bool pad_initialized;
#endif
};

void windowing_initialize_display(WindowingDisplayState *display);
bool windowing_cursor_shown_locked(const WindowingState *state);
bool windowing_step_gyro_pointer(WindowingDisplayState *display, float vx, float vy, uint64_t elapsed_ns);
void windowing_update_display_locked(WindowingState *state, const WindowingDisplaySample *sample);
void windowing_profile_map_controller(const WindowingPadProfile *profile, WindowingSwitchPad *pad);
WindowingSwitchPad windowing_profile_map_keyboard(const WindowingPadProfile *profile, const WindowingSwitchPad *pad,
                                                  uint64_t *keys, uint32_t *buttons, uint32_t *wheels);
void windowing_osk_visibility_locked(WindowingState *state, bool visible);
bool windowing_osk_sample_locked(WindowingState *state, const WindowingDisplaySample *sample, uint32_t pressed);
void windowing_draw_osk_locked(WindowingState *state, const WindowingOskFrame *frame, void *pixels,
                               size_t stride, bool rgba);
bool windowing_osk_layout(const WindowingState *state, uint32_t width, uint32_t height, WindowingOskFrame *frame);

struct WindowingGuest {
    WindowingState *state;
    GuestProcess *process;
    uint32_t process_id;
    WindowingGuest *next;
    WindowingStation *stations, *station;
    WindowingStation *inherited_station;
    WindowingDesktop *desktop;
    WindowingThread *threads;
    WindowingWindow *windows;
    WindowingHookEntry *hooks;
    uint32_t hook_chains[WINDOWING_HOOK_KIND_COUNT];
    WindowingClass *classes;
    WindowingRawInputRegistration raw_input[WINDOWING_RAW_TYPE_COUNT];
};

struct WindowingStation {
    WindowingObject object;
    WindowingStation *next;
    WindowingDesktop *desktops, *default_desktop, *input_desktop;
    size_t references;
    uint32_t flags;
    uint64_t monitor_revision;
    WindowingMonitor *monitors;
    size_t monitor_bytes;
    WindowingThread *clipboard_opener;
    WindowingWindow *clipboard_window, *clipboard_owner, *clipboard_viewer, *clipboard_listeners;
    uint32_t clipboard_open_sequence;
    WindowingClipboardFormat *formats;
    size_t clipboard_bytes;
    uint32_t clipboard_sequence;
    char name[];
};

struct WindowingDesktop {
    WindowingObject object;
    WindowingDesktop *next;
    WindowingStation *station;
    WindowingWindow *roots;
    WindowingWindow *foreground;
    WindowingInputState input;
    uint8_t keys[WINDOWING_KEY_COUNT];
    uint64_t key_serial;
    int32_t pointed_x, pointed_y;
    bool has_pointed_position;
    WindowingRectangle cursor_clip;
    uint32_t cursor_changed;
    WindowingDesktopLocator locator;
    uint32_t flags;
    bool owns_locator;
    char name[];
};

struct WindowingThread {
    WindowingThread *next;
    WindowingGuest *guest;
    WindowingDesktop *desktop;
    uint32_t thread_id, pending_count, window_count, hook_count;
    uint32_t hook_chains[WINDOWING_HOOK_KIND_COUNT];
    uint32_t pending_raw_input;
    uint32_t wake_mask, changed_mask, wake_bits, changed_bits;
    uint32_t cursor_handle;
    int32_t cursor_count;
    WindowingDesktopLocator queue_locator, input_locator;
    uint8_t desktop_keys[WINDOWING_KEY_COUNT];
    WindowingDesktop *key_state_desktop;
    WindowingCaret caret;
    WindowingWindow *active, *focus, *capture;
    WindowingThread *attached_input;
    bool capture_menu, capture_move_size;
    bool quit_pending;
    uint32_t quit_code;
    ServerObject *waitable;
    WaitQueue *wait_queue;
    WindowingMessageList posted, input, sent;
    WindowingTimerEntry *timers;
    WindowingSend *sends;
};

struct WindowingPublication {
    WindowingPublication *next, **previous_link;
    WindowingWindow *window;
    WindowingSurface surface;
};

struct WindowingWindow {
    WindowingObject object;
    WindowingWindow *next, **previous_link;
    WindowingWindow *parent, *children, *sibling, **sibling_link;
    WindowingThread *thread;
    WindowingRectangle bounds;
    WindowingRectangle client_bounds, visible_bounds, surface_bounds;
    uint32_t surface_flags;
    WindowingPaint paint;
    WindowingRectangle *paint_rectangles;
    size_t paint_rectangle_count;
    WindowingDesktopLocator locator;
    WindowingClass *window_class;
    WindowingProperty *properties;
    WindowingWindow *next_clipboard_listener;
    uint16_t *title;
    size_t title_units;
    WindowingRectangle *region;
    size_t region_count;
    uint32_t user_handle, style, extended_style, user_owner;
    uint32_t system_window;
    WindowingLayeredAttributes layered;
    WindowingPublication publications[WINDOWING_SURFACE_VULKAN];
    bool visible, has_layered_attributes;
};

struct WindowingHookEntry {
    WindowingHookEntry *next;
    WindowingThread *installer, *target;
    WindowingDesktop *desktop;
    WindowingHook hook;
    uint32_t handle;
    size_t module_size;
    unsigned char module[];
};

RuntimeStatus windowing_lock_state(RuntimeContext *, WindowingState **);
RuntimeStatus windowing_lock_guest(RuntimeContext *, GuestProcess *, WindowingGuest **);
void windowing_unlock_state(WindowingState *);
WindowingGuest **windowing_guest_link(WindowingState *, GuestProcess *);
void windowing_destroy_guest(WindowingGuest *);
RuntimeStatus windowing_allocate_handle(WindowingGuest *, WindowingObject *, WindowingObjectType);
void *windowing_lookup_handle(WindowingGuest *, WindowingHandle, WindowingObjectType);
void windowing_close_handle(WindowingObject *);

RuntimeStatus windowing_thread_get(WindowingGuest *, uint32_t, WindowingThread **);
WindowingThread *windowing_thread_find(WindowingGuest *, uint32_t);
void windowing_thread_destroy(WindowingThread *);
void windowing_update_shared_queue(WindowingThread *);
void windowing_update_shared_hooks(WindowingThread *);
void windowing_update_shared_input(WindowingThread *);
WindowingThread *windowing_resolve_input_thread(WindowingThread *);
RuntimeStatus windowing_attach_thread_input_locked(WindowingState *, WindowingGuest *, uint32_t, uint32_t);
RuntimeStatus windowing_detach_thread_input_locked(WindowingState *, uint32_t, uint32_t, bool);
void windowing_attach_parent_thread_locked(WindowingWindow *, bool);
void windowing_drop_input_edges_locked(WindowingState *);
void windowing_set_desktop_key(WindowingDesktop *, uint8_t key, bool down);
void windowing_release_session_object(WindowingState *, WindowingDesktopLocator *);
void windowing_destroy_session(WindowingState *);
void windowing_drop_class(WindowingGuest *);
void windowing_drop_user_handles(WindowingGuest *);
void windowing_drop_user_window(WindowingWindow *);
RuntimeStatus windowing_create_window_locked(WindowingGuest *, const WindowingCreateWindow *, WindowingWindow **);
void windowing_queue_refresh(WindowingThread *, uint32_t fresh_bits);
void windowing_queue_drop_window(WindowingWindow *);
RuntimeStatus windowing_queue_input(WindowingWindow *, const WindowingMessage *, size_t);
RuntimeStatus windowing_queue_raw_input(WindowingWindow *, const WindowingMessage *);
RuntimeStatus windowing_reparent_locked(WindowingWindow *, WindowingWindow *);
WindowingWindow *windowing_pointer_target(WindowingDesktop *, int32_t, int32_t);
WindowingWindow *windowing_mouse_target(WindowingDesktop *, WindowingWindow *, int32_t, int32_t);
WindowingWindow *lookup_user_window(WindowingGuest *, uint32_t);

bool windowing_window_visible(const WindowingWindow *);
RuntimeStatus windowing_change_visibility(WindowingWindow *, bool visible);
bool windowing_is_descendant(const WindowingWindow *, const WindowingWindow *);
bool windowing_paint_pending(const WindowingWindow *);
WindowingWindow *windowing_find_paint(const WindowingThread *, WindowingHandle);
void windowing_destroy_window_tree(WindowingWindow *);
void windowing_detach_foreign_children(WindowingWindow *);

void windowing_clipboard_drop_window(WindowingWindow *);
void windowing_clipboard_drop_thread(WindowingThread *);
void windowing_clipboard_clear(WindowingStation *);
void windowing_hooks_drop_thread(WindowingThread *);

int windowing_register_handlers(ServerBus *, HotPath *);

#endif
