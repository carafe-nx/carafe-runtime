#ifndef CARAFE_WINDOWING_INTERNAL_H
#define CARAFE_WINDOWING_INTERNAL_H

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "runtime.h"
#include "synchronization.h"
#include "windowing.h"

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

typedef enum WindowingObjectType {
    WINDOWING_OBJECT_STATION = 1,
    WINDOWING_OBJECT_DESKTOP,
    WINDOWING_OBJECT_WINDOW,
    WINDOWING_OBJECT_HOOK
} WindowingObjectType;

typedef struct WindowingObject {
    WindowingGuest *guest;
    WindowingState *state;
    WindowingHandle handle;
} WindowingObject;

typedef struct WindowingMessageList {
    WindowingQueuedMessage *head, **tail;
} WindowingMessageList;

struct WindowingState {
    RuntimeContext *context;
    WindowingState *next;
    pthread_mutex_t lock;
    HandleTable *handles;
    SynchronizationDomain *synchronization;
    WindowingGuest *guests;
    WindowingPublication *publications;
    uint64_t clock_ms, next_publication, next_send;
    WindowingInputObserver input_observer;
    WindowingSwitchPad raw_pad;
    WindowingGamepad gamepad;
    WindowingOskState osk;
    bool keyboard_mouse_mode;
#ifdef __SWITCH__
    PadState pad;
    bool pad_initialized;
#endif
};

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
};

struct WindowingStation {
    WindowingObject object;
    WindowingStation *next;
    WindowingDesktop *desktops, *default_desktop;
    size_t references;
    WindowingThread *clipboard_opener;
    WindowingWindow *clipboard_window, *clipboard_owner;
    WindowingClipboardFormat *formats;
    size_t clipboard_bytes;
    char name[];
};

struct WindowingDesktop {
    WindowingObject object;
    WindowingDesktop *next;
    WindowingStation *station;
    WindowingWindow *roots;
    WindowingInputState input;
    WindowingDesktopLocator locator;
    char name[];
};

struct WindowingThread {
    WindowingThread *next;
    WindowingGuest *guest;
    WindowingDesktop *desktop;
    uint32_t thread_id, pending_count, window_count, hook_count;
    uint32_t wake_mask, changed_mask, wake_bits, changed_bits;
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
    WindowingPaint paint;
    WindowingPublication publications[WINDOWING_SURFACE_VULKAN];
    bool visible;
};

struct WindowingHookEntry {
    WindowingObject object;
    WindowingHookEntry *next;
    WindowingThread *installer, *target;
    WindowingHook hook;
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
void windowing_queue_refresh(WindowingThread *, uint32_t fresh_bits);
void windowing_queue_drop_window(WindowingWindow *);
RuntimeStatus windowing_queue_input(WindowingWindow *, const WindowingMessage *, size_t);

bool windowing_window_visible(const WindowingWindow *);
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
