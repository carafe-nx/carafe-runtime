#ifndef CARAFE_USER_SESSION_INTERNAL_H
#define CARAFE_USER_SESSION_INTERNAL_H

#include <stdatomic.h>

#include "windowing_internal.h"

enum {
    USER_FIRST_HANDLE = 0x0020,
    USER_LAST_HANDLE = 0xffef,
    USER_HANDLE_COUNT = (USER_LAST_HANDLE - USER_FIRST_HANDLE + 1) / 2,
    USER_TOP_WINDOW = 1,
    USER_MESSAGE_WINDOW = 2,
    USER_HOOK_TYPE = 0x0f
};

RuntimeStatus windowing_publish_user_hook_locked(WindowingGuest *, uint32_t thread_id, uint32_t *out_handle);
void windowing_release_user_hook_locked(WindowingGuest *, uint32_t handle);

typedef struct UserEntry {
    uint64_t offset;
    uint32_t thread_id, process_id;
    uint64_t id;
    _Atomic uint64_t identity;
} UserEntry;

typedef struct SharedObject {
    _Atomic uint64_t sequence;
    uint64_t id;
    unsigned char data[];
} SharedObject;

typedef struct SharedClass {
    uint32_t name_offset, name_length;
    uint16_t name[WINDOWING_CLASS_NAME_LIMIT], local;
    WindowingClassInfo info;
    unsigned char extra[];
} SharedClass;

typedef struct SharedWindow {
    WindowingDesktopLocator window_class;
    uint32_t dpi_context, function_id, ansi, padding;
    WindowingRatio dpi, raw_dpi;
    uint32_t private_size, extra_size;
    uint64_t id, instance, user_data, procedure;
    unsigned char extra[];
} SharedWindow;

struct WindowingSession {
    MemoryMappedSection *mapping;
    unsigned char *data;
    uint64_t used, free_block, next_id;
    uint32_t next_handle;
    WindowingWindow *windows[USER_HANDLE_COUNT];
};

struct WindowingClass {
    WindowingClass *next;
    WindowingDesktopLocator locator;
    SharedClass *shared;
    uint64_t client_pointer;
    uint32_t atom, function_id, windows;
    bool ansi, owns_atom;
};

static inline uint32_t windowing_user_handle_of(const WindowingWindow *window)
{
    return window ? window->user_handle : 0;
}

static inline int32_t windowing_user_clamp_coordinate(int64_t value)
{
    return value > INT32_MAX ? INT32_MAX : value < INT32_MIN ? INT32_MIN : (int32_t)value;
}

static inline RuntimeStatus windowing_user_exchange_extra_value(unsigned char *extra, uint32_t length,
                                                                uint32_t protected_size,
                                                                const WindowingUserValue *request, uint64_t *old_value)
{
    if (request->offset < 0 || !request->size || request->size > sizeof(request->value) ||
        (uint32_t)request->offset > length || request->size > length - (uint32_t)request->offset ||
        (request->set && !request->internal && (uint32_t)request->offset < protected_size))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *old_value = 0;
    memcpy(old_value, extra + request->offset, request->size);
    if (request->set)
        memcpy(extra + request->offset, &request->value, request->size);
    return RUNTIME_STATUS_OK;
}

static inline void windowing_user_exchange_long(uint64_t *value, const WindowingUserValue *request, uint64_t *old_value)
{
    *old_value = *value;
    if (request->set)
        *value = request->value;
}

static inline void windowing_user_exchange_word(uint32_t *value, const WindowingUserValue *request, uint64_t *old_value)
{
    *old_value = *value;
    if (request->set)
        *value = (uint32_t)request->value;
}

__attribute__((visibility("hidden")))
RuntimeStatus windowing_user_ensure_session_locked(WindowingState *state);
__attribute__((visibility("hidden")))
SharedObject *windowing_user_session_object_locked(WindowingSession *session, WindowingDesktopLocator locator);
__attribute__((visibility("hidden")))
RuntimeStatus windowing_user_allocate_object_locked(WindowingState *state, size_t payload,
                                                   WindowingDesktopLocator *locator, SharedObject **out_object);
__attribute__((visibility("hidden")))
void windowing_user_begin_update_locked(SharedObject *object);
__attribute__((visibility("hidden")))
void windowing_user_end_update_locked(SharedObject *object);
__attribute__((visibility("hidden")))
bool windowing_user_names_equal(const uint16_t *left, const uint16_t *right, size_t units);
RuntimeStatus windowing_property_atom(WindowingState *, const uint16_t *name, size_t units, bool add, uint32_t *atom);
void windowing_release_property_atom(WindowingState *state, uint32_t atom);
__attribute__((visibility("hidden")))
bool windowing_user_class_matches_locked(const WindowingClass *window_class, uint32_t atom,
                                         const uint16_t *name, size_t units);
__attribute__((visibility("hidden")))
WindowingClass *windowing_user_find_class_locked(WindowingGuest *guest, uint32_t atom, const uint16_t *name,
                                                 size_t units, uint64_t instance);
__attribute__((visibility("hidden")))
uint32_t windowing_user_class_private_size_locked(const WindowingClass *window_class);
__attribute__((visibility("hidden")))
void windowing_user_destroy_atoms_locked(WindowingState *state);
__attribute__((visibility("hidden")))
void windowing_user_attach_class_locked(WindowingWindow *window, WindowingClass *window_class);
__attribute__((visibility("hidden")))
void windowing_user_detach_class_locked(WindowingWindow *window);
__attribute__((visibility("hidden")))
WindowingWindow *windowing_user_find_desktop_window_locked(WindowingGuest *guest, WindowingDesktop *desktop,
                                                           uint32_t kind);
__attribute__((visibility("hidden")))
void windowing_user_drop_window_input_locked(WindowingWindow *window);
__attribute__((visibility("hidden")))
void windowing_user_release_window_data_locked(WindowingWindow *window);

#endif
