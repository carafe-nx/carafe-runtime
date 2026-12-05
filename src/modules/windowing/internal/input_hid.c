#include "windowing_internal.h"

enum {
    WINDOWING_VK_SHIFT = 0x10,
    WINDOWING_VK_CONTROL = 0x11,
    WINDOWING_VK_MENU = 0x12,
    WINDOWING_VK_F10 = 0x79,
    WINDOWING_VK_LEFT_SHIFT = 0xa0,
    WINDOWING_VK_RIGHT_SHIFT = 0xa1,
    WINDOWING_VK_LEFT_CONTROL = 0xa2,
    WINDOWING_VK_RIGHT_CONTROL = 0xa3,
    WINDOWING_VK_LEFT_MENU = 0xa4,
    WINDOWING_VK_RIGHT_MENU = 0xa5,
    WINDOWING_WM_SYSKEYDOWN = 0x0104,
    WINDOWING_WM_SYSKEYUP = 0x0105,
    WINDOWING_KEY_WORD_BITS = 64,
    WINDOWING_KEY_SCAN_OFFSET = 16,
    WINDOWING_KEY_EXTENDED = 1u << 24,
    WINDOWING_KEY_ALT_DOWN = 1u << 29,
    WINDOWING_KEY_PREVIOUS = 1u << 30,
    WINDOWING_MOUSE_SHIFT = 4,
    WINDOWING_MOUSE_CONTROL = 8,
    WINDOWING_MOUSE_WORD_BITS = 16,
    WINDOWING_MOUSE_EVENT_LIMIT = 6
};

#define WINDOWING_KEY_RELEASED (UINT32_C(1) << 31)

static const struct {
    uint16_t source, target;
} button_mapping[] = {
    { WINDOWING_SWITCH_UP, WINDOWING_XINPUT_UP },
    { WINDOWING_SWITCH_DOWN, WINDOWING_XINPUT_DOWN },
    { WINDOWING_SWITCH_LEFT, WINDOWING_XINPUT_LEFT },
    { WINDOWING_SWITCH_RIGHT, WINDOWING_XINPUT_RIGHT },
    { WINDOWING_SWITCH_PLUS, WINDOWING_XINPUT_START },
    { WINDOWING_SWITCH_MINUS, WINDOWING_XINPUT_BACK },
    { WINDOWING_SWITCH_STICK_LEFT, WINDOWING_XINPUT_STICK_LEFT },
    { WINDOWING_SWITCH_STICK_RIGHT, WINDOWING_XINPUT_STICK_RIGHT },
    { WINDOWING_SWITCH_L, WINDOWING_XINPUT_SHOULDER_LEFT },
    { WINDOWING_SWITCH_R, WINDOWING_XINPUT_SHOULDER_RIGHT },
    { WINDOWING_SWITCH_B, WINDOWING_XINPUT_A },
    { WINDOWING_SWITCH_A, WINDOWING_XINPUT_B },
    { WINDOWING_SWITCH_Y, WINDOWING_XINPUT_X },
    { WINDOWING_SWITCH_X, WINDOWING_XINPUT_Y }
};

typedef struct WindowingInputNotification {
    WindowingInputObserver observer;
    WindowingGamepad gamepad;
    WindowingOskState osk;
    bool pad_changed, osk_changed;
} WindowingInputNotification;

static void map_gamepad(WindowingState *state, WindowingGamepad *out_pad)
{
    const WindowingSwitchPad *raw_pad = &state->raw_pad;
    *out_pad = (WindowingGamepad){ .packet = state->gamepad.packet,
        .connected = raw_pad->connected && !state->keyboard_mouse_mode };
    if (!out_pad->connected || state->osk.visible) {
        return;
    }
    uint64_t buttons = raw_pad->buttons & ~state->display.swallowed_buttons;
    uint64_t osk_chord = WINDOWING_SWITCH_MINUS | WINDOWING_SWITCH_STICK_RIGHT;
    if ((buttons & osk_chord) == osk_chord) {
        buttons &= ~osk_chord;
    }
    for (size_t index = 0; index < sizeof(button_mapping) / sizeof(button_mapping[0]); ++index) {
        if (buttons & button_mapping[index].source) {
            out_pad->buttons |= button_mapping[index].target;
        }
    }
    out_pad->left_trigger = (buttons & WINDOWING_SWITCH_ZL) ? UINT8_MAX : 0;
    out_pad->right_trigger = (buttons & WINDOWING_SWITCH_ZR) ? UINT8_MAX : 0;
    out_pad->left_x = raw_pad->left_x;
    out_pad->left_y = raw_pad->left_y;
    out_pad->right_x = raw_pad->right_x;
    out_pad->right_y = raw_pad->right_y;
}

static bool gamepad_changed(const WindowingGamepad *previous, const WindowingGamepad *current)
{
    return previous->connected != current->connected || previous->buttons != current->buttons ||
           previous->left_trigger != current->left_trigger || previous->right_trigger != current->right_trigger ||
           previous->left_x != current->left_x || previous->right_x != current->right_x ||
           previous->left_y != current->left_y || previous->right_y != current->right_y;
}

static void update_gamepad(WindowingState *state, WindowingInputNotification *notification)
{
    WindowingGamepad gamepad;
    map_gamepad(state, &gamepad);
    if (gamepad_changed(&state->gamepad, &gamepad)) {
        ++gamepad.packet;
        state->gamepad = gamepad;
        notification->gamepad = gamepad;
        notification->pad_changed = true;
    }
}

static void publish_notification(const WindowingInputNotification *notification)
{
    const WindowingInputObserver *observer = &notification->observer;
    if (notification->osk_changed && observer->osk_changed) {
        observer->osk_changed(observer->context, &notification->osk);
    }
    if (notification->pad_changed && observer->gamepad_changed) {
        observer->gamepad_changed(observer->context, &notification->gamepad);
    }
}

static void publish_gamepad(WindowingState *state)
{
    WindowingInputNotification notification = { .observer = state->input_observer };
    update_gamepad(state, &notification);
    windowing_unlock_state(state);
    publish_notification(&notification);
}

RuntimeStatus windowing_observe_input(RuntimeContext *context, const WindowingInputObserver *observer)
{
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(context, &state);
    if (status == RUNTIME_STATUS_OK) {
        state->input_observer = observer ? *observer : (WindowingInputObserver){0};
        windowing_unlock_state(state);
    }
    return status;
}

RuntimeStatus windowing_submit_pad(RuntimeContext *context, const WindowingSwitchPad *pad)
{
    if (!pad) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(context, &state);
    if (status == RUNTIME_STATUS_OK) {
        state->raw_pad = *pad;
        publish_gamepad(state);
    }
    return status;
}

static void publish_display_sample(WindowingState *state, const WindowingDisplaySample *sample)
{
    bool previously_visible = state->osk.visible;
    state->raw_pad = sample->pad;
    windowing_update_display_locked(state, sample);
    WindowingInputNotification notification = { .observer = state->input_observer };
    if (previously_visible != state->osk.visible) {
        notification.osk = state->osk;
        notification.osk_changed = true;
    }
    update_gamepad(state, &notification);
    windowing_unlock_state(state);
    publish_notification(&notification);
}

RuntimeStatus windowing_submit_display_sample(RuntimeContext *context, const WindowingDisplaySample *sample)
{
    if (!sample)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(context, &state);
    if (status == RUNTIME_STATUS_OK)
        publish_display_sample(state, sample);
    return status;
}

RuntimeStatus windowing_poll_switch_pad(RuntimeContext *context)
{
#ifdef __SWITCH__
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(context, &state);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (!state->pad_initialized) {
        hidInitializeTouchScreen();
        padConfigureInput(1, HidNpadStyleSet_NpadStandard);
        padInitializeDefault(&state->pad);
        state->pad_initialized = true;
    }
    padUpdate(&state->pad);
    HidAnalogStickState left = padGetStickPos(&state->pad, 0), right = padGetStickPos(&state->pad, 1);
    HidTouchScreenState touch = {0};
    bool touching = hidGetTouchScreenStates(&touch, 1) != 0 && touch.count > 0;
    const WindowingDisplaySample sample = {
        .pad = {padGetButtons(&state->pad), (int16_t)left.x, (int16_t)left.y,
                (int16_t)right.x, (int16_t)right.y, padIsConnected(&state->pad)},
        .now_ns = armTicksToNs(armGetSystemTick()),
        .touch_x = touching ? (int32_t)touch.touches[0].x : 0,
        .touch_y = touching ? (int32_t)touch.touches[0].y : 0,
        .touching = touching
    };
    publish_display_sample(state, &sample);
    return status;
#else
    (void)context;
    return RUNTIME_STATUS_NOT_SUPPORTED;
#endif
}

RuntimeStatus windowing_set_keyboard_mouse_mode(RuntimeContext *context, bool enabled)
{
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(context, &state);
    if (status == RUNTIME_STATUS_OK) {
        state->keyboard_mouse_mode = enabled;
        publish_gamepad(state);
    }
    return status;
}

RuntimeStatus windowing_get_gamepad(RuntimeContext *context, uint32_t player_index, WindowingGamepad *out_gamepad)
{
    if (!out_gamepad) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(context, &state);
    if (status == RUNTIME_STATUS_OK) {
        *out_gamepad = player_index ? (WindowingGamepad){0} : state->gamepad;
        windowing_unlock_state(state);
    }
    return status;
}

RuntimeStatus windowing_get_switch_pad(RuntimeContext *context, WindowingSwitchPad *out_pad)
{
    if (!out_pad) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(context, &state);
    if (status == RUNTIME_STATUS_OK) {
        *out_pad = state->raw_pad;
        windowing_unlock_state(state);
    }
    return status;
}

RuntimeStatus windowing_set_osk(RuntimeContext *context, bool visible)
{
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(context, &state);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    WindowingInputNotification notification = { .observer = state->input_observer };
    if (state->osk.visible != visible) {
        windowing_osk_visibility_locked(state, visible);
        notification.osk = state->osk;
        notification.osk_changed = true;
        update_gamepad(state, &notification);
    }
    windowing_unlock_state(state);
    publish_notification(&notification);
    return status;
}

RuntimeStatus windowing_get_osk(RuntimeContext *context, WindowingOskState *out_osk)
{
    if (!out_osk) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(context, &state);
    if (status == RUNTIME_STATUS_OK) {
        *out_osk = state->osk;
        windowing_unlock_state(state);
    }
    return status;
}

static bool key_down(const WindowingInputState *state, uint8_t key)
{
    return (state->keys_down[key / WINDOWING_KEY_WORD_BITS] >> (key % WINDOWING_KEY_WORD_BITS)) & 1;
}

static void set_key(WindowingInputState *state, uint8_t key, bool down)
{
    uint64_t *word = &state->keys_down[key / WINDOWING_KEY_WORD_BITS];
    uint64_t mask = UINT64_C(1) << (key % WINDOWING_KEY_WORD_BITS);
    *word = down ? *word | mask : *word & ~mask;
}

static uint8_t modifier_key(uint8_t key)
{
    switch (key) {
    case WINDOWING_VK_LEFT_SHIFT:
    case WINDOWING_VK_RIGHT_SHIFT:
        return WINDOWING_VK_SHIFT;
    case WINDOWING_VK_LEFT_CONTROL:
    case WINDOWING_VK_RIGHT_CONTROL:
        return WINDOWING_VK_CONTROL;
    case WINDOWING_VK_LEFT_MENU:
    case WINDOWING_VK_RIGHT_MENU:
        return WINDOWING_VK_MENU;
    default:
        return key;
    }
}

static void update_key(WindowingInputState *state, const WindowingKeyInput *key, uint8_t message_key)
{
    set_key(state, key->virtual_key, key->down);
    if (message_key != key->virtual_key) {
        uint8_t left = (uint8_t)(WINDOWING_VK_LEFT_SHIFT + (message_key - WINDOWING_VK_SHIFT) * 2);
        set_key(state, message_key, key_down(state, left) || key_down(state, (uint8_t)(left + 1)));
    }
}

static RuntimeStatus enqueue_key(WindowingWindow *window, const WindowingKeyInput *key)
{
    WindowingInputState *state = &window->thread->desktop->input;
    uint8_t message_key = modifier_key(key->virtual_key);
    bool alt = key_down(state, WINDOWING_VK_MENU);
    bool system_key = (alt || message_key == WINDOWING_VK_MENU || message_key == WINDOWING_VK_F10) &&
                      !key_down(state, WINDOWING_VK_CONTROL);
    uint32_t detail = 1u | ((uint32_t)key->scan_code << WINDOWING_KEY_SCAN_OFFSET);
    if (key->extended) {
        detail |= WINDOWING_KEY_EXTENDED;
    }
    if (alt) {
        detail |= WINDOWING_KEY_ALT_DOWN;
    }
    if (key_down(state, key->virtual_key)) {
        detail |= WINDOWING_KEY_PREVIOUS;
    }
    if (!key->down) {
        detail |= WINDOWING_KEY_RELEASED;
    }
    static const uint32_t codes[2][2] = {
        { WINDOWING_WM_KEYUP, WINDOWING_WM_KEYDOWN },
        { WINDOWING_WM_SYSKEYUP, WINDOWING_WM_SYSKEYDOWN }
    };
    WindowingMessage message = { .window = window->object.handle, .parameter = message_key, .detail = detail,
        .time_ms = window->object.guest->state->clock_ms, .code = codes[system_key][key->down],
        .category = WINDOWING_QUEUE_KEY, .x = state->mouse_x, .y = state->mouse_y };
    RuntimeStatus status = windowing_queue_input(window, &message, 1);
    if (status == RUNTIME_STATUS_OK) {
        update_key(state, key, message_key);
        windowing_update_shared_input(window->thread);
    }
    return status;
}

RuntimeStatus windowing_submit_key(RuntimeContext *context, GuestProcess *process, WindowingHandle handle,
                                   const WindowingKeyInput *key)
{
    if (!key || !key->virtual_key) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        WindowingWindow *window = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_WINDOW);
        status = window ? enqueue_key(window, key) : RUNTIME_STATUS_NOT_FOUND;
        windowing_unlock_state(guest->state);
    }
    return status;
}

static WindowingMessage mouse_message(WindowingWindow *window, const WindowingMouseInput *mouse,
                                      uint32_t code, uint32_t category, uint32_t state, int16_t wheel)
{
    uint32_t parameter = state | ((uint32_t)(uint16_t)wheel << WINDOWING_MOUSE_WORD_BITS);
    uint32_t detail = ((uint32_t)(uint16_t)mouse->y << WINDOWING_MOUSE_WORD_BITS) | (uint16_t)mouse->x;
    return (WindowingMessage){ .window = window->object.handle, .parameter = parameter, .detail = detail,
        .time_ms = window->object.guest->state->clock_ms, .code = code, .category = category,
        .x = mouse->x, .y = mouse->y };
}

static RuntimeStatus enqueue_mouse(WindowingWindow *window, const WindowingMouseInput *mouse)
{
    WindowingInputState *input = &window->thread->desktop->input;
    WindowingMessage events[WINDOWING_MOUSE_EVENT_LIMIT];
    size_t count = 0;
    uint32_t state = mouse->buttons;
    if (key_down(input, WINDOWING_VK_SHIFT)) {
        state |= WINDOWING_MOUSE_SHIFT;
    }
    if (key_down(input, WINDOWING_VK_CONTROL)) {
        state |= WINDOWING_MOUSE_CONTROL;
    }
    if (input->mouse_x != mouse->x || input->mouse_y != mouse->y) {
        events[count++] = mouse_message(window, mouse, WINDOWING_WM_MOUSEMOVE, WINDOWING_QUEUE_MOUSE_MOVE, state, 0);
    }
    static const struct {
        uint32_t button, down, up;
    } button_events[] = {
        { WINDOWING_MOUSE_LEFT, WINDOWING_WM_LEFT_DOWN, WINDOWING_WM_LEFT_UP },
        { WINDOWING_MOUSE_RIGHT, WINDOWING_WM_RIGHT_DOWN, WINDOWING_WM_RIGHT_UP },
        { WINDOWING_MOUSE_MIDDLE, WINDOWING_WM_MIDDLE_DOWN, WINDOWING_WM_MIDDLE_UP }
    };
    for (size_t index = 0; index < sizeof(button_events) / sizeof(button_events[0]); ++index) {
        uint32_t button = button_events[index].button;
        if ((input->mouse_buttons ^ mouse->buttons) & button) {
            uint32_t code = (mouse->buttons & button) ? button_events[index].down : button_events[index].up;
            events[count++] = mouse_message(window, mouse, code, WINDOWING_QUEUE_MOUSE_BUTTON, state, 0);
        }
    }
    if (mouse->wheel) {
        events[count++] = mouse_message(window, mouse, WINDOWING_WM_MOUSEWHEEL,
                                        WINDOWING_QUEUE_MOUSE_BUTTON, state, mouse->wheel);
    }
    if (mouse->horizontal_wheel) {
        events[count++] = mouse_message(window, mouse, WINDOWING_WM_MOUSEHWHEEL,
                                        WINDOWING_QUEUE_MOUSE_BUTTON, state, mouse->horizontal_wheel);
    }
    RuntimeStatus status = windowing_queue_input(window, events, count);
    if (status == RUNTIME_STATUS_OK) {
        input->mouse_x = mouse->x;
        input->mouse_y = mouse->y;
        input->mouse_buttons = mouse->buttons;
        windowing_update_shared_input(window->thread);
    }
    return status;
}

RuntimeStatus windowing_submit_mouse(RuntimeContext *context, GuestProcess *process, WindowingHandle handle,
                                     const WindowingMouseInput *mouse)
{
    if (!mouse || (mouse->buttons & ~(WINDOWING_MOUSE_LEFT | WINDOWING_MOUSE_RIGHT | WINDOWING_MOUSE_MIDDLE))) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        WindowingWindow *window = windowing_lookup_handle(guest, handle, WINDOWING_OBJECT_WINDOW);
        status = window ? enqueue_mouse(window, mouse) : RUNTIME_STATUS_NOT_FOUND;
        windowing_unlock_state(guest->state);
    }
    return status;
}

RuntimeStatus windowing_get_input(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                  WindowingInputState *out_input)
{
    if (!out_input) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status == RUNTIME_STATUS_OK) {
        WindowingThread *thread = windowing_thread_find(guest, thread_id);
        WindowingDesktop *desktop = thread ? thread->desktop : guest->desktop;
        *out_input = desktop->input;
        windowing_unlock_state(guest->state);
    }
    return status;
}
