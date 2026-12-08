#include "user_session_internal.h"

RuntimeStatus windowing_set_window_function(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                            uint32_t atom)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingWindow *window = lookup_user_window(guest, handle);
    WindowingClass *window_class = atom ? windowing_user_find_class_locked(guest, atom, NULL, 0, 0) : NULL;
    if (!window || !window->locator.id || !window_class) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        SharedObject *object = windowing_user_session_object_locked(guest->state->session, window->locator);
        SharedWindow *shared = (SharedWindow *)object->data;
        if (shared->function_id && shared->function_id != window_class->function_id) {
            status = RUNTIME_STATUS_INVALID_ARGUMENT;
        } else {
            windowing_user_begin_update_locked(object);
            shared->function_id = window_class->function_id;
            shared->private_size = windowing_user_class_private_size_locked(window_class);
            windowing_user_end_update_locked(object);
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

enum {
    USER_STYLE_LAYOUT_RTL = 0x00400000,
    USER_GWL_STYLE = -16,
    USER_GWL_EXTENDED_STYLE = -20,
    USER_GWLP_ID = -12,
    USER_GWLP_INSTANCE = -6,
    USER_GWLP_PROCEDURE = -4,
    USER_GWLP_USER_DATA = -21
};

struct WindowingProperty {
    WindowingProperty *next;
    uint64_t value;
    uint32_t atom;
    bool string, owns_atom;
};

static WindowingWindow *next_list_window(WindowingWindow *window, const WindowingWindow *parent, bool children)
{
    if (!children)
        return window->sibling;
    if (window->children)
        return window->children;
    while (!window->sibling) {
        window = window->parent;
        if (window == parent)
            return NULL;
    }
    return window->sibling;
}

static void append_list_window(const WindowingGuest *guest, const WindowingWindow *window, uint32_t thread_id,
                               void *handles, size_t capacity, size_t *count)
{
    if (!window->user_handle || window->object.guest != guest ||
        (thread_id && (window->system_window || window->thread->thread_id != thread_id)))
        return;
    if (*count < capacity)
        memcpy((unsigned char *)handles + *count * sizeof(window->user_handle),
               &window->user_handle, sizeof(window->user_handle));
    ++*count;
}

static RuntimeStatus list_user_windows_locked(WindowingGuest *guest, uint32_t caller_thread,
                                              const WindowingUserWindowList *request, void *handles,
                                              size_t capacity, size_t *count)
{
    WindowingWindow *window = lookup_user_window(guest, request->window);
    if (request->window && !window)
        return RUNTIME_STATUS_NOT_FOUND;
    WindowingThread *caller = windowing_thread_find(guest, caller_thread);
    WindowingDesktop *desktop = request->desktop ? windowing_lookup_handle(guest, request->desktop,
        WINDOWING_OBJECT_DESKTOP) : caller ? caller->desktop : guest->desktop;
    if (!desktop)
        return RUNTIME_STATUS_NOT_FOUND;
    if (request->desktop && request->children)
        return RUNTIME_STATUS_OK;

    bool descendants = !request->desktop && window && request->children;
    WindowingWindow *first = window;
    if (request->desktop || !window) {
        WindowingWindow *top = windowing_user_find_desktop_window_locked(guest, desktop, USER_TOP_WINDOW);
        first = top ? top->children : desktop->roots;
    } else if (descendants) {
        first = window->children;
    } else if (window->system_window) {
        append_list_window(guest, window, request->thread_id, handles, capacity, count);
        first = window->system_window == USER_TOP_WINDOW ?
                windowing_user_find_desktop_window_locked(guest, window->thread->desktop, USER_MESSAGE_WINDOW) : NULL;
        if (first)
            append_list_window(guest, first, request->thread_id, handles, capacity, count);
        return *count > capacity ? RUNTIME_STATUS_LIMIT_REACHED : RUNTIME_STATUS_OK;
    }
    for (WindowingWindow *entry = first; entry; entry = next_list_window(entry, window, descendants)) {
        if ((!request->desktop && window) || !entry->system_window)
            append_list_window(guest, entry, request->thread_id, handles, capacity, count);
    }
    return *count > capacity ? RUNTIME_STATUS_LIMIT_REACHED : RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_list_user_windows(RuntimeContext *context, GuestProcess *process, uint32_t caller_thread,
                                         const WindowingUserWindowList *request, void *handles, size_t capacity,
                                         size_t *out_count)
{
    if (!request || !out_count || (capacity && !handles))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_count = 0;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        status = list_user_windows_locked(guest, caller_thread, request, handles, capacity, out_count);
        windowing_unlock_state(guest->state);
    }
    return status;
}

RuntimeStatus windowing_set_user_parent(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                       uint32_t parent_handle, uint32_t *old_parent, uint32_t *full_parent)
{
    if (!old_parent || !full_parent)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingWindow *window = lookup_user_window(guest, handle);
    WindowingWindow *parent = lookup_user_window(guest, parent_handle);
    if (!window || (parent_handle && !parent)) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        uint32_t original = windowing_user_handle_of(window->parent);
        status = windowing_reparent_locked(window, parent);
        if (status == RUNTIME_STATUS_OK) {
            *old_parent = original;
            *full_parent = windowing_user_handle_of(parent);
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_user_parents(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                     void *handles, size_t capacity, size_t *count)
{
    if (!count || (capacity && !handles))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *count = 0;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        WindowingWindow *window = lookup_user_window(guest, handle);
        for (WindowingWindow *parent = window ? window->parent : NULL; parent; parent = parent->parent)
            append_list_window(guest, parent, 0, handles, capacity, count);
        windowing_unlock_state(guest->state);
    }
    return status;
}

static void append_class_windows(WindowingGuest *guest, WindowingWindow *first, const WindowingClassWindows *request,
                                 void *handles, size_t capacity, size_t *count)
{
    for (WindowingWindow *window = first; window; window = window->sibling)
        if ((!request->atom && !request->units) ||
            (window->window_class && windowing_user_class_matches_locked(window->window_class, request->atom,
                                                                        request->name, request->units)))
            append_list_window(guest, window, 0, handles, capacity, count);
}

RuntimeStatus windowing_class_windows(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                     const WindowingClassWindows *request, void *handles, size_t capacity, size_t *count)
{
    if (!request || !count || (capacity && !handles) || (request->units && !request->name))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *count = 0;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingThread *thread = windowing_thread_find(guest, thread_id);
    WindowingDesktop *desktop = thread ? thread->desktop : guest->desktop;
    WindowingWindow *parent = request->parent ? lookup_user_window(guest, request->parent) :
                              windowing_user_find_desktop_window_locked(guest, desktop, USER_TOP_WINDOW);
    WindowingWindow *child = lookup_user_window(guest, request->child);
    if ((request->parent && !parent) || (request->child && !child)) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (!child || child->parent == parent) {
        WindowingWindow *first = child ? child->sibling : parent ? parent->children : NULL;
        append_class_windows(guest, first, request, handles, capacity, count);
        if (!request->parent && !child) {
            WindowingWindow *message = windowing_user_find_desktop_window_locked(guest, desktop, USER_MESSAGE_WINDOW);
            if (message)
                append_class_windows(guest, message->children, request, handles, capacity, count);
        }
    }
    windowing_unlock_state(guest->state);
    return status;
}

static int64_t scale_client_origin(int64_t value, WindowingRatio dpi)
{
    if (!dpi.numerator)
        return value;
    int32_t denominator = WINDOWING_DEFAULT_DPI * dpi.denominator;
    int64_t scaled = value * dpi.numerator;
    return (scaled + (scaled < 0 ? -denominator / 2 : denominator / 2)) / denominator;
}

RuntimeStatus windowing_user_offset(RuntimeContext *context, GuestProcess *process, uint32_t from, uint32_t to,
                                    WindowingRatio dpi, int32_t *x, int32_t *y, bool *mirror)
{
    if (!x || !y || !mirror || (dpi.numerator && !dpi.denominator))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    const WindowingWindow *source = lookup_user_window(guest, from);
    const WindowingWindow *target = lookup_user_window(guest, to);
    if ((from && !source) || (to && !target)) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        bool source_rtl = source && (source->extended_style & USER_STYLE_LAYOUT_RTL);
        bool target_rtl = target && (target->extended_style & USER_STYLE_LAYOUT_RTL);
        int64_t horizontal = scale_client_origin(source ? (source_rtl ? source->client_bounds.right :
            source->client_bounds.left) : 0, dpi) - scale_client_origin(target ? (target_rtl ?
            target->client_bounds.right : target->client_bounds.left) : 0, dpi);
        int64_t vertical = scale_client_origin(source ? source->client_bounds.top : 0, dpi) -
                           scale_client_origin(target ? target->client_bounds.top : 0, dpi);
        *x = windowing_user_clamp_coordinate(source_rtl ? -horizontal : horizontal);
        *y = windowing_user_clamp_coordinate(vertical);
        *mirror = source_rtl != target_rtl;
    }
    windowing_unlock_state(guest->state);
    return status;
}

static WindowingRectangle relative_rectangle(WindowingRectangle rectangle, WindowingRectangle origin,
                                             WindowingRatio dpi, bool mirror)
{
    int64_t left = mirror ? (int64_t)origin.right - rectangle.right : (int64_t)rectangle.left - origin.left;
    int64_t right = mirror ? (int64_t)origin.right - rectangle.left : (int64_t)rectangle.right - origin.left;
    return (WindowingRectangle){
        windowing_user_clamp_coordinate(scale_client_origin(left, dpi)),
        windowing_user_clamp_coordinate(scale_client_origin((int64_t)rectangle.top - origin.top, dpi)),
        windowing_user_clamp_coordinate(scale_client_origin(right, dpi)),
        windowing_user_clamp_coordinate(scale_client_origin((int64_t)rectangle.bottom - origin.top, dpi))
    };
}

RuntimeStatus windowing_user_rectangles(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                       WindowingCoordinates coordinates, WindowingRatio dpi,
                                       WindowingUserRectangles *out)
{
    if (!out || coordinates < WINDOWING_COORDINATES_CLIENT || coordinates > WINDOWING_COORDINATES_SCREEN ||
        (dpi.numerator && !dpi.denominator))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    const WindowingWindow *window = lookup_user_window(guest, handle);
    if (!window) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        const WindowingWindow *reference = coordinates == WINDOWING_COORDINATES_PARENT ? window->parent :
            coordinates == WINDOWING_COORDINATES_SCREEN ? NULL : window;
        WindowingRectangle origin = !reference ? (WindowingRectangle){0} :
            coordinates == WINDOWING_COORDINATES_WINDOW ? reference->bounds : reference->client_bounds;
        bool mirror = reference && (reference->extended_style & USER_STYLE_LAYOUT_RTL);
        *out = (WindowingUserRectangles){
            relative_rectangle(window->bounds, origin, dpi, mirror),
            relative_rectangle(window->client_bounds, origin, dpi, mirror),
            relative_rectangle(window->visible_bounds, origin, dpi, mirror)
        };
    }
    windowing_unlock_state(guest->state);
    return status;
}

static void reset_layered_attributes(WindowingWindow *window)
{
    if (!(window->extended_style & WINDOWING_STYLE_LAYERED)) {
        window->layered = (WindowingLayeredAttributes){0};
        window->has_layered_attributes = false;
    }
}

static RuntimeStatus exchange_window_value(WindowingWindow *window, SharedWindow *shared,
                                           const WindowingUserValue *request, uint64_t *old_value)
{
    switch (request->offset) {
    case USER_GWL_STYLE:
        windowing_user_exchange_word(&window->style, request, old_value);
        if (request->set)
            return windowing_change_visibility(window, (window->style & WINDOWING_STYLE_VISIBLE) != 0);
        break;
    case USER_GWL_EXTENDED_STYLE:
        windowing_user_exchange_word(&window->extended_style, request, old_value);
        if (request->set)
            reset_layered_attributes(window);
        break;
    case USER_GWLP_ID: windowing_user_exchange_long(&shared->id, request, old_value); break;
    case USER_GWLP_INSTANCE: windowing_user_exchange_long(&shared->instance, request, old_value); break;
    case USER_GWLP_PROCEDURE:
        windowing_user_exchange_long(&shared->procedure, request, old_value);
        if (request->set) {
            shared->procedure = request->value ? request->value : window->window_class->shared->info.procedure;
            shared->ansi = request->value ? request->ansi : window->window_class->ansi;
        }
        break;
    case USER_GWLP_USER_DATA: windowing_user_exchange_long(&shared->user_data, request, old_value); break;
    default:
        return windowing_user_exchange_extra_value(shared->extra, shared->extra_size, shared->private_size,
                                                   request, old_value);
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_user_window_value(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                          const WindowingUserValue *request, uint64_t *old_value, bool *old_ansi)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingWindow *window = lookup_user_window(guest, handle);
    if (window) {
        SharedObject *object = windowing_user_session_object_locked(guest->state->session, window->locator);
        SharedWindow *shared = (SharedWindow *)object->data;
        *old_ansi = shared->ansi != 0;
        if (request->set)
            windowing_user_begin_update_locked(object);
        status = exchange_window_value(window, shared, request, old_value);
        if (request->set)
            windowing_user_end_update_locked(object);
    } else {
        status = RUNTIME_STATUS_NOT_FOUND;
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_user_window_styles(RuntimeContext *context, GuestProcess *process, WindowingHandle handle,
                                           bool set, uint32_t *style, uint32_t *extended_style)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingWindow *window = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_WINDOW);
    if (!window) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else if (set) {
        window->style = *style;
        window->extended_style = *extended_style;
        reset_layered_attributes(window);
        status = windowing_change_visibility(window, (window->style & WINDOWING_STYLE_VISIBLE) != 0);
    } else {
        *style = (window->style & ~WINDOWING_STYLE_VISIBLE) | (window->visible ? WINDOWING_STYLE_VISIBLE : 0);
        *extended_style = window->extended_style;
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_set_owner(RuntimeContext *context, GuestProcess *process, uint32_t handle, uint32_t owner,
                                  uint32_t *previous, uint32_t *current)
{
    if (!previous || !current)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingWindow *window = lookup_user_window(guest, handle);
    WindowingWindow *new_owner = owner ? lookup_user_window(guest, owner) : NULL;
    if (!window || (owner && !new_owner)) {
        status = RUNTIME_STATUS_NOT_FOUND;
    } else {
        *previous = window->user_owner;
        *current = window->user_owner = windowing_user_handle_of(new_owner);
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_list_properties(RuntimeContext *context, GuestProcess *process, uint32_t handle, void *records,
                                        size_t capacity, uint32_t *total)
{
    if (!total || (capacity && !records))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingWindow *window = lookup_user_window(guest, handle);
    *total = 0;
    if (!window)
        status = RUNTIME_STATUS_NOT_FOUND;
    for (WindowingProperty *property = window ? window->properties : NULL; property; property = property->next) {
        if (*total < capacity) {
            WindowingPropertyData record = {.atom = property->atom, .string = property->string,
                                            .data = property->value};
            memcpy((uint8_t *)records + *total * sizeof(record), &record, sizeof(record));
        }
        ++*total;
    }
    windowing_unlock_state(guest->state);
    return status;
}

static RuntimeStatus window_property(WindowingWindow *window, WindowingPropertyOperation operation, uint32_t atom,
                                     const uint16_t *name, size_t units, uint64_t value, uint64_t *out_value)
{
    bool string = units != 0;
    bool add = string && operation == WINDOWING_SET_PROPERTY;
    if (string) {
        RuntimeStatus status = windowing_property_atom(window->object.state, name, units, add, &atom);
        if (status != RUNTIME_STATUS_OK)
            return status == RUNTIME_STATUS_NOT_FOUND ? RUNTIME_STATUS_OK : status;
    }
    WindowingProperty **link = &window->properties;
    while (*link && (*link)->atom != atom)
        link = &(*link)->next;
    WindowingProperty *property = *link;
    if (!property && operation == WINDOWING_SET_PROPERTY) {
        property = calloc(1, sizeof(*property));
        if (!property) {
            if (add)
                windowing_release_property_atom(window->object.state, atom);
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        }
        property->atom = atom;
        property->next = window->properties;
        window->properties = property;
    }
    if (!property)
        return RUNTIME_STATUS_OK;
    *out_value = property->value;
    if (operation == WINDOWING_SET_PROPERTY) {
        if (add && property->owns_atom)
            windowing_release_property_atom(window->object.state, atom);
        property->owns_atom |= add;
        property->string = string;
        property->value = value;
    } else if (operation == WINDOWING_REMOVE_PROPERTY) {
        *link = property->next;
        if (property->owns_atom)
            windowing_release_property_atom(window->object.state, atom);
        free(property);
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_user_window_property(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                             WindowingPropertyOperation operation, uint32_t atom,
                                             const uint16_t *name, size_t units, uint64_t value, uint64_t *out_value)
{
    if ((!atom && !units) || atom > UINT16_MAX || units > WINDOWING_CLASS_NAME_LIMIT || (units && !name) || !out_value)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        *out_value = 0;
        WindowingWindow *window = lookup_user_window(guest, handle);
        status = window ? window_property(window, operation, atom, name, units, value, out_value) :
                          RUNTIME_STATUS_NOT_FOUND;
        windowing_unlock_state(guest->state);
    }
    return status;
}

static void *copy_window_data(const void *source, size_t count, size_t element_size)
{
    if (!count)
        return NULL;
    void *copy = malloc(count * element_size);
    if (copy)
        memcpy(copy, source, count * element_size);
    return copy;
}

RuntimeStatus windowing_user_set_window_text(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                             const uint16_t *text, size_t units)
{
    if ((units && !text) || units > UINT16_MAX)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    uint16_t *copy = copy_window_data(text, units, sizeof(*text));
    if (units && !copy)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        WindowingWindow *window = lookup_user_window(guest, handle);
        if (window) {
            free(window->title);
            window->title = copy;
            window->title_units = units;
            copy = NULL;
        } else {
            status = RUNTIME_STATUS_NOT_FOUND;
        }
        windowing_unlock_state(guest->state);
    }
    free(copy);
    return status;
}

RuntimeStatus windowing_user_get_window_text(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                             void *text, size_t capacity, size_t *written, size_t *total)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        WindowingWindow *window = lookup_user_window(guest, handle);
        if (window) {
            *total = window->title_units * sizeof(*window->title);
            capacity -= capacity % sizeof(*window->title);
            *written = *total < capacity ? *total : capacity;
            if (*written)
                memcpy(text, window->title, *written);
        } else {
            status = RUNTIME_STATUS_NOT_FOUND;
        }
        windowing_unlock_state(guest->state);
    }
    return status;
}

RuntimeStatus windowing_user_set_window_region(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                               const WindowingRectangle *rectangles, size_t count)
{
    if ((count && !rectangles) || count > UINT16_MAX)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingRectangle *copy = copy_window_data(rectangles, count, sizeof(*rectangles));
    if (count && !copy)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        WindowingWindow *window = lookup_user_window(guest, handle);
        if (window) {
            free(window->region);
            window->region = copy;
            window->region_count = count;
            copy = NULL;
        } else {
            status = RUNTIME_STATUS_NOT_FOUND;
        }
        windowing_unlock_state(guest->state);
    }
    free(copy);
    return status;
}

RuntimeStatus windowing_user_get_window_region(RuntimeContext *context, GuestProcess *process, uint32_t handle,
                                               bool surface, WindowingRectangle *visible, void *rectangles,
                                               size_t capacity, size_t *total)
{
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        WindowingWindow *window = lookup_user_window(guest, handle);
        if (window) {
            *visible = window->visible_bounds;
            const WindowingRectangle *region = surface ? visible : window->region;
            size_t count = surface ? windowing_window_visible(window) : window->region_count;
            *total = count * sizeof(*region);
            if (*total > capacity)
                status = RUNTIME_STATUS_LIMIT_REACHED;
            else if (*total)
                memcpy(rectangles, region, *total);
        } else {
            status = RUNTIME_STATUS_NOT_FOUND;
        }
        windowing_unlock_state(guest->state);
    }
    return status;
}

void windowing_user_release_window_data_locked(WindowingWindow *window)
{
    free(window->title);
    free(window->region);
    while (window->properties) {
        WindowingProperty *property = window->properties;
        window->properties = property->next;
        if (property->owns_atom)
            windowing_release_property_atom(window->object.state, property->atom);
        free(property);
    }
}
