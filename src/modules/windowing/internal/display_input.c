#include "windowing_internal.h"

#include <limits.h>
#include <math.h>

enum {
    KEY_BITS_PER_WORD = 64,
    WINDOWING_VK_TAB = 0x09,
    WINDOWING_VK_SHIFT = 0x10,
    WINDOWING_VK_CONTROL = 0x11,
    WINDOWING_VK_ALT = 0x12,
    WINDOWING_VK_ESCAPE = 0x1b,
    WINDOWING_VK_SPACE = 0x20,
    WINDOWING_VK_UP = 0x26,
    WINDOWING_VK_DOWN = 0x28,
    WINDOWING_STICK_MAX = 32767,
    WINDOWING_STICK_DEAD_ZONE = 4000,
    WINDOWING_POINTER_SPEED = 1000,
    WINDOWING_GYRO_POINTER_SPEED = 9000,
    WINDOWING_LEFT_STICK_KEY_THRESHOLD = 12000,
    WINDOWING_POINTER_INTERVAL_LIMIT_NS = 50000000,
    WINDOWING_NS_PER_SECOND = 1000000000
};

static double clamp_coordinate(double value, int32_t start, int32_t end)
{
    return value < start ? start : value > end - 1 ? end - 1 : value;
}

static const WindowingRectangle display_bounds = {0, 0, WINDOWING_TOUCH_WIDTH, WINDOWING_TOUCH_HEIGHT};

void windowing_initialize_display(WindowingDisplayState *display)
{
    display->pointer_bounds = display_bounds;
    display->sent_x = WINDOWING_TOUCH_WIDTH / 2;
    display->sent_y = WINDOWING_TOUCH_HEIGHT / 2;
    display->x = display->sent_x;
    display->y = display->sent_y;
    display->cursor_visible = true;
    display->generation = 1;
}

static bool place_pointer(WindowingDisplayState *display, double x, double y)
{
    int32_t old_x = (int32_t)display->x, old_y = (int32_t)display->y;
    display->x = clamp_coordinate(x, display->pointer_bounds.left, display->pointer_bounds.right);
    display->y = clamp_coordinate(y, display->pointer_bounds.top, display->pointer_bounds.bottom);
    bool changed = old_x != (int32_t)display->x || old_y != (int32_t)display->y;
    if (changed && display->cursor_visible)
        ++display->generation;
    return changed;
}

RuntimeStatus windowing_set_display_cursor_bounds(RuntimeContext *runtime, const WindowingRectangle *clip)
{
    WindowingRectangle bounds = display_bounds;
    if (clip) {
        bounds.left = clip->left > bounds.left ? clip->left : bounds.left;
        bounds.top = clip->top > bounds.top ? clip->top : bounds.top;
        bounds.right = clip->right < bounds.right ? clip->right : bounds.right;
        bounds.bottom = clip->bottom < bounds.bottom ? clip->bottom : bounds.bottom;
        if (bounds.left >= bounds.right || bounds.top >= bounds.bottom)
            return RUNTIME_STATUS_INVALID_ARGUMENT;
    }

    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(runtime, &state);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingDisplayState *display = &state->display;
    display->pointer_bounds = bounds;
    if (place_pointer(display, display->x, display->y)) {
        display->placed = true;
        display->moved = true;
    }
    windowing_unlock_state(state);
    return RUNTIME_STATUS_OK;
}

static double clamp_motion(double motion)
{
    return motion < INT32_MIN ? INT32_MIN : motion > INT32_MAX ? INT32_MAX : motion;
}

static int32_t add_wheel(int32_t accumulated, int32_t step)
{
    int64_t total = (int64_t)accumulated + step;
    return total < INT32_MIN ? INT32_MIN : total > INT32_MAX ? INT32_MAX : (int32_t)total;
}

static bool step_pointer(WindowingDisplayState *display, const WindowingSwitchPad *pad, uint64_t elapsed_ns)
{
    double x = pad->right_x, y = -(double)pad->right_y;
    double deflection = sqrt(x * x + y * y);
    if (deflection <= WINDOWING_STICK_DEAD_ZONE || !elapsed_ns)
        return false;
    double strength = (deflection - WINDOWING_STICK_DEAD_ZONE) / (WINDOWING_STICK_MAX - WINDOWING_STICK_DEAD_ZONE);
    if (strength > 1)
        strength = 1;
    if (elapsed_ns > WINDOWING_POINTER_INTERVAL_LIMIT_NS)
        elapsed_ns = WINDOWING_POINTER_INTERVAL_LIMIT_NS;
    double velocity = WINDOWING_POINTER_SPEED * strength * strength;
    double ratio = velocity * (double)elapsed_ns / WINDOWING_NS_PER_SECOND / deflection;
    double delta_x = x * ratio, delta_y = y * ratio;
    display->motion_x = clamp_motion(display->motion_x + delta_x);
    display->motion_y = clamp_motion(display->motion_y + delta_y);
    return place_pointer(display, display->x + delta_x, display->y + delta_y);
}

bool windowing_step_gyro_pointer(WindowingDisplayState *display, float vx, float vy, uint64_t elapsed_ns)
{
    if (!elapsed_ns)
        return false;
    if (elapsed_ns > WINDOWING_POINTER_INTERVAL_LIMIT_NS)
        elapsed_ns = WINDOWING_POINTER_INTERVAL_LIMIT_NS;
    double dt = (double)elapsed_ns / WINDOWING_NS_PER_SECOND;
    double delta_x = (double)vx * WINDOWING_GYRO_POINTER_SPEED * dt;
    double delta_y = (double)vy * WINDOWING_GYRO_POINTER_SPEED * dt;
    if (delta_x == 0.0 && delta_y == 0.0)
        return false;
    display->motion_x = clamp_motion(display->motion_x + delta_x);
    display->motion_y = clamp_motion(display->motion_y + delta_y);
    return place_pointer(display, display->x + delta_x, display->y + delta_y);
}

static void mark_key(uint64_t *held, uint32_t key)
{
    held[key / KEY_BITS_PER_WORD] |= UINT64_C(1) << (key % KEY_BITS_PER_WORD);
}

static void map_keys(const WindowingSwitchPad *pad, uint64_t buttons, uint64_t *held)
{
    static const struct { uint32_t button, key; } bindings[] = {
        {WINDOWING_SWITCH_X, WINDOWING_VK_SPACE}, {WINDOWING_SWITCH_Y, 'F'},
        {WINDOWING_SWITCH_L, WINDOWING_VK_TAB}, {WINDOWING_SWITCH_R, WINDOWING_VK_SHIFT},
        {WINDOWING_SWITCH_ZL, WINDOWING_VK_DOWN}, {WINDOWING_SWITCH_ZR, WINDOWING_VK_UP},
        {WINDOWING_SWITCH_PLUS, WINDOWING_VK_ESCAPE}, {WINDOWING_SWITCH_MINUS, WINDOWING_VK_TAB},
        {WINDOWING_SWITCH_STICK_LEFT, WINDOWING_VK_CONTROL}, {WINDOWING_SWITCH_STICK_RIGHT, WINDOWING_VK_ALT},
        {WINDOWING_SWITCH_UP, '1'}, {WINDOWING_SWITCH_DOWN, '2'},
        {WINDOWING_SWITCH_LEFT, '3'}, {WINDOWING_SWITCH_RIGHT, '4'}
    };
    for (size_t index = 0; index < sizeof(bindings) / sizeof(*bindings); ++index)
        if (buttons & bindings[index].button)
            mark_key(held, bindings[index].key);
    if (pad->left_x < -WINDOWING_LEFT_STICK_KEY_THRESHOLD)
        mark_key(held, 'A');
    if (pad->left_x > WINDOWING_LEFT_STICK_KEY_THRESHOLD)
        mark_key(held, 'D');
    if (pad->left_y < -WINDOWING_LEFT_STICK_KEY_THRESHOLD)
        mark_key(held, 'S');
    if (pad->left_y > WINDOWING_LEFT_STICK_KEY_THRESHOLD)
        mark_key(held, 'W');
}

void windowing_update_display_locked(WindowingState *state, const WindowingDisplaySample *sample)
{
    WindowingDisplayState *display = &state->display;
    uint64_t elapsed = display->sampled && sample->now_ns >= display->now_ns
        ? sample->now_ns - display->now_ns : 0;
    if (sample->now_ns >= display->now_ns)
        display->now_ns = sample->now_ns;
    display->sampled = true;
    uint64_t held = sample->pad.connected ? sample->pad.buttons : 0;
    uint64_t previous = display->pad_buttons;
    display->pad_buttons = held;
    const uint64_t osk_chord = WINDOWING_SWITCH_MINUS | WINDOWING_SWITCH_STICK_RIGHT;
    bool opening = (held & osk_chord) == osk_chord && (previous & osk_chord) != osk_chord && !state->osk.visible;
    if (opening)
        windowing_osk_visibility_locked(state, true);
    bool keyboard = state->osk.visible;
    uint32_t fresh = opening ? 0 : (uint32_t)(held & ~previous);
    bool touch_consumed = keyboard ? windowing_osk_sample_locked(state, sample, fresh)
                                   : sample->touching && display->keyboard.touch_consumed;
    if (!sample->touching)
        display->keyboard.touch_consumed = false;
    if (keyboard)
        display->swallowed_buttons |= held;
    display->swallowed_buttons &= held;
    held &= ~display->swallowed_buttons;
    bool moved = false;
    uint32_t buttons = 0;
    if (sample->touching && !touch_consumed) {
        moved = place_pointer(display, sample->touch_x, sample->touch_y);
        display->placed |= moved;
        buttons |= WINDOWING_POINTER_LEFT;
    }
    uint64_t keys[sizeof(display->held_keys) / sizeof(*display->held_keys)] = {0};
    uint32_t wheels = 0;
    if (!keyboard && state->keyboard_mouse_mode && sample->pad.connected) {
        if (state->pad_profile_configured) {
            WindowingSwitchPad filtered = sample->pad;
            filtered.buttons = held;
            WindowingSwitchPad pointer = windowing_profile_map_keyboard(&state->pad_profile, &filtered,
                                                                        keys, &buttons, &wheels);
            moved |= step_pointer(display, &pointer, elapsed);
        } else {
            map_keys(&sample->pad, held, keys);
            moved |= step_pointer(display, &sample->pad, elapsed);
            if (held & WINDOWING_SWITCH_A)
                buttons |= WINDOWING_POINTER_LEFT;
            if (held & WINDOWING_SWITCH_B)
                buttons |= WINDOWING_POINTER_RIGHT;
        }
        if (state->gyro_active)
            moved |= windowing_step_gyro_pointer(display, state->gyro_vx, state->gyro_vy, elapsed);
    }
    if (moved && !display->cursor_visible && windowing_cursor_shown_locked(state))
        ++display->generation;
    enum { DISPLAY_WHEEL_DELTA = 120, WHEEL_UP = 1u << 0, WHEEL_DOWN = 1u << 1,
           WHEEL_LEFT = 1u << 2, WHEEL_RIGHT = 1u << 3 };
    uint32_t new_wheels = wheels & ~display->pad_wheels;
    display->pad_wheels = wheels;
    if (!keyboard) {
        display->wheel = add_wheel(display->wheel, sample->wheel);
        display->horizontal_wheel = add_wheel(display->horizontal_wheel, sample->horizontal_wheel);
        display->wheel = add_wheel(display->wheel, DISPLAY_WHEEL_DELTA *
                                    (!!(new_wheels & WHEEL_UP) - !!(new_wheels & WHEEL_DOWN)));
        display->horizontal_wheel = add_wheel(display->horizontal_wheel, DISPLAY_WHEEL_DELTA *
                                               (!!(new_wheels & WHEEL_RIGHT) - !!(new_wheels & WHEEL_LEFT)));
    }
    display->last_poll_moved = moved;
    display->moved |= moved;
    display->pressed |= buttons & ~display->buttons;
    display->released |= display->buttons & ~buttons;
    display->buttons = buttons;
    for (size_t index = 0; index < sizeof(keys) / sizeof(*keys); ++index) {
        display->pressed_keys[index] |= keys[index] & ~display->held_keys[index];
        display->released_keys[index] |= display->held_keys[index] & ~keys[index];
        display->held_keys[index] = keys[index];
    }
}

RuntimeStatus windowing_pointer_poll(RuntimeContext *runtime, WindowingPointer *out_pointer)
{
    if (!out_pointer)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
#ifdef __SWITCH__
    RuntimeStatus polling = windowing_poll_switch_pad(runtime);
    if (polling != RUNTIME_STATUS_OK)
        return polling;
#endif
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(runtime, &state);
    if (status == RUNTIME_STATUS_OK) {
        const WindowingDisplayState *display = &state->display;
        *out_pointer = (WindowingPointer){
            (int32_t)display->x, (int32_t)display->y, display->buttons, display->last_poll_moved
        };
        windowing_unlock_state(state);
    }
    return status;
}

static bool key_modifier(uint32_t key)
{
    return key == WINDOWING_VK_SHIFT || key == WINDOWING_VK_CONTROL || key == WINDOWING_VK_ALT;
}

typedef enum KeyTransition {
    KEY_RELEASE, KEY_PRESS, KEY_TRANSIENT_RELEASE
} KeyTransition;

static void append_key_transitions(WindowingDisplayState *display, WindowingDisplayInput *input,
                                   KeyTransition transition, bool modifiers)
{
    for (size_t word = 0; word < sizeof(display->held_keys) / sizeof(*display->held_keys); ++word) {
        uint64_t release = display->delivered_keys[word] & (~display->held_keys[word] | display->released_keys[word]);
        uint64_t press = (display->held_keys[word] | display->pressed_keys[word]) &
                         (~display->delivered_keys[word] | release);
        uint64_t pending = transition == KEY_RELEASE ? release
            : transition == KEY_PRESS ? press : press & ~display->held_keys[word];
        while (pending) {
            uint32_t bit = (uint32_t)__builtin_ctzll(pending);
            uint32_t key = (uint32_t)(word * KEY_BITS_PER_WORD) + bit;
            pending &= pending - 1;
            if (key_modifier(key) == modifiers)
                input->keys[input->key_count++] = (WindowingDisplayKeyEvent){(uint16_t)key, transition == KEY_PRESS};
        }
    }
}

static void take_keys(WindowingDisplayState *display, WindowingDisplayInput *input)
{
    append_key_transitions(display, input, KEY_RELEASE, false);
    append_key_transitions(display, input, KEY_RELEASE, true);
    append_key_transitions(display, input, KEY_PRESS, true);
    append_key_transitions(display, input, KEY_PRESS, false);
    append_key_transitions(display, input, KEY_TRANSIENT_RELEASE, false);
    append_key_transitions(display, input, KEY_TRANSIENT_RELEASE, true);
    memcpy(display->delivered_keys, display->held_keys, sizeof(display->delivered_keys));
    memset(display->pressed_keys, 0, sizeof(display->pressed_keys));
    memset(display->released_keys, 0, sizeof(display->released_keys));
    WindowingFloatingKeyboard *keyboard = &display->keyboard;
    while (keyboard->pending_keys && input->key_count < WINDOWING_DISPLAY_KEY_EVENTS) {
        const WindowingTimedKey *key = &keyboard->keys[keyboard->read_key];
        if (key->due > display->now_ns)
            break;
        input->keys[input->key_count++] = key->event;
        keyboard->read_key = (keyboard->read_key + 1) % WINDOWING_OSK_EVENT_CAPACITY;
        --keyboard->pending_keys;
    }
}

RuntimeStatus windowing_take_display_input(RuntimeContext *runtime, WindowingDisplayInput *out_input)
{
    if (!out_input)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(runtime, &state);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingDisplayState *display = &state->display;
    out_input->key_count = 0;
    take_keys(display, out_input);
    out_input->x = display->sent_x = (int32_t)display->x;
    out_input->y = display->sent_y = (int32_t)display->y;
    out_input->dx = (int32_t)display->motion_x;
    out_input->dy = (int32_t)display->motion_y;
    display->motion_x -= out_input->dx;
    display->motion_y -= out_input->dy;
    out_input->buttons = display->buttons;
    out_input->pressed = display->pressed;
    out_input->released = display->released;
    out_input->moved = display->moved;
    out_input->placed = display->placed;
    out_input->wheel = display->wheel;
    out_input->horizontal_wheel = display->horizontal_wheel;
    display->pressed = display->released = 0;
    display->moved = display->placed = false;
    display->wheel = display->horizontal_wheel = 0;
    windowing_unlock_state(state);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus move_pointer(RuntimeContext *runtime, int32_t x, int32_t y, bool preserve_motion)
{
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(runtime, &state);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingDisplayState *display = &state->display;
    double pending_x = preserve_motion ? display->x - display->sent_x : 0;
    double pending_y = preserve_motion ? display->y - display->sent_y : 0;
    place_pointer(display, x + pending_x, y + pending_y);
    if (preserve_motion)
        display->moved |= x != (int32_t)display->x || y != (int32_t)display->y;
    display->sent_x = x;
    display->sent_y = y;
    windowing_unlock_state(state);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus windowing_pointer_follow(RuntimeContext *runtime, int32_t x, int32_t y)
{
    return move_pointer(runtime, x, y, false);
}

RuntimeStatus windowing_pointer_set_position(RuntimeContext *runtime, int32_t x, int32_t y)
{
    return move_pointer(runtime, x, y, true);
}

bool windowing_cursor_shown_locked(const WindowingState *state)
{
    uint32_t mode = __atomic_load_n(&state->pad_profile.pointer_visible, __ATOMIC_RELAXED);
    if (mode == 1)
        return true;
    if (mode == 2)
        return false;
    return state->display.cursor_visible;
}

RuntimeStatus windowing_cursor_shown(RuntimeContext *runtime, bool *out_shown)
{
    if (!out_shown)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(runtime, &state);
    if (status == RUNTIME_STATUS_OK) {
        *out_shown = windowing_cursor_shown_locked(state);
        windowing_unlock_state(state);
    }
    return status;
}

RuntimeStatus windowing_set_cursor_visible(RuntimeContext *runtime, bool visible)
{
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(runtime, &state);
    if (status == RUNTIME_STATUS_OK) {
        bool was_shown = windowing_cursor_shown_locked(state);
        state->display.cursor_visible = visible;
        if (was_shown != windowing_cursor_shown_locked(state))
            ++state->display.generation;
        windowing_unlock_state(state);
    }
    return status;
}

RuntimeStatus windowing_display_generation(RuntimeContext *runtime, uint64_t *out_generation)
{
    if (!out_generation)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(runtime, &state);
    if (status == RUNTIME_STATUS_OK) {
        *out_generation = state->display.generation;
        windowing_unlock_state(state);
    }
    return status;
}

static const char *const cursor_arrow_rows[] = {
    "B", "BB", "BWB", "BWWB", "BWWWB", "BWWWWB", "BWWWWWB", "BWWWWWWB", "BWWWWWWWB",
    "BWWWWWWWWB", "BWWWWWWWWWB", "BWWWWWWBBBBB", "BWWWBWWB", "BWWBBWWB", "BWB  BWWB",
    "BB   BWWB", "B     BWWB", "      BWWB", "       BB"
};

_Static_assert(sizeof(cursor_arrow_rows) / sizeof(*cursor_arrow_rows) == WINDOWING_CURSOR_HEIGHT,
               "Cursor arrow height");

static uint32_t cursor_arrow_pixel(uint32_t row, uint32_t column)
{
    const char *line = cursor_arrow_rows[row];
    for (uint32_t index = 0; index <= column; ++index) {
        if (!line[index])
            return 0;
        if (index == column) {
            if (line[index] == 'B')
                return UINT32_C(0xff000000);
            if (line[index] == 'W')
                return UINT32_C(0xffffffff);
            return 0;
        }
    }
    return 0;
}

RuntimeStatus windowing_cursor_frame(RuntimeContext *runtime, WindowingCursorFrame *out_frame)
{
    if (!out_frame)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(runtime, &state);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (!windowing_cursor_shown_locked(state)) {
        windowing_unlock_state(state);
        return RUNTIME_STATUS_NOT_FOUND;
    }
    out_frame->x = (int32_t)state->display.x;
    out_frame->y = (int32_t)state->display.y;
    for (uint32_t row = 0; row < WINDOWING_CURSOR_HEIGHT; ++row)
        for (uint32_t column = 0; column < WINDOWING_CURSOR_WIDTH; ++column)
            out_frame->pixels[row * WINDOWING_CURSOR_WIDTH + column] = cursor_arrow_pixel(row, column);
    windowing_unlock_state(state);
    return RUNTIME_STATUS_OK;
}

static WindowingRectangle draw_cursor(const WindowingDisplayState *display, uint32_t *pixels, uint32_t width,
                                      uint32_t height, size_t stride)
{
    uint32_t x = (uint32_t)(display->x * width / WINDOWING_TOUCH_WIDTH);
    uint32_t y = (uint32_t)(display->y * height / WINDOWING_TOUCH_HEIGHT);
    uint32_t drawn_width = width - x < WINDOWING_CURSOR_WIDTH ? width - x : WINDOWING_CURSOR_WIDTH;
    uint32_t drawn_height = height - y < WINDOWING_CURSOR_HEIGHT ? height - y : WINDOWING_CURSOR_HEIGHT;
    for (uint32_t row = 0; row < drawn_height; ++row) {
        uint32_t *destination = pixels + (y + row) * stride + x;
        for (uint32_t column = 0; column < drawn_width; ++column) {
            uint32_t pixel = cursor_arrow_pixel(row, column);
            if (pixel)
                destination[column] = pixel;
        }
    }
    return (WindowingRectangle){(int32_t)x, (int32_t)y, (int32_t)(x + drawn_width), (int32_t)(y + drawn_height)};
}

RuntimeStatus windowing_draw_display(RuntimeContext *runtime, uint32_t *pixels, uint32_t width, uint32_t height,
                                     size_t stride, WindowingRectangle *out_bounds)
{
    if (!pixels || !width || !height || width > INT32_MAX || height > INT32_MAX ||
        stride < width || stride > SIZE_MAX / sizeof(*pixels) / height)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(runtime, &state);
    if (status == RUNTIME_STATUS_OK) {
        WindowingOskFrame frame;
        WindowingRectangle bounds = {0};
        if (windowing_osk_layout(state, width, height, &frame)) {
            windowing_draw_osk_locked(state, &frame, pixels + (size_t)frame.y * stride + frame.x,
                                      stride * sizeof(*pixels), true);
            bounds = (WindowingRectangle){frame.x, frame.y, frame.x + (int32_t)frame.width,
                                          frame.y + (int32_t)frame.height};
        }
        if (windowing_cursor_shown_locked(state)) {
            WindowingRectangle cursor = draw_cursor(&state->display, pixels, width, height, stride);
            bounds = bounds.right ? (WindowingRectangle){
                cursor.left < bounds.left ? cursor.left : bounds.left,
                cursor.top < bounds.top ? cursor.top : bounds.top,
                cursor.right > bounds.right ? cursor.right : bounds.right,
                cursor.bottom > bounds.bottom ? cursor.bottom : bounds.bottom
            } : cursor;
        }
        if (out_bounds)
            *out_bounds = bounds;
        windowing_unlock_state(state);
    }
    return status;
}
