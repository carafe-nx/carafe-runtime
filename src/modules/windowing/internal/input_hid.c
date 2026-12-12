#include "user_session_internal.h"

#include <math.h>

enum {
    WINDOWING_VK_LEFT_BUTTON = 0x01,
    WINDOWING_VK_RIGHT_BUTTON = 0x02,
    WINDOWING_VK_MIDDLE_BUTTON = 0x04,
    WINDOWING_VK_EXTRA_BUTTON1 = 0x05,
    WINDOWING_VK_EXTRA_BUTTON2 = 0x06,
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
    WINDOWING_VK_PACKET = 0xe7,
    WINDOWING_WM_SYSKEYDOWN = 0x0104,
    WINDOWING_WM_SYSKEYUP = 0x0105,
    WINDOWING_KEY_WORD_BITS = 64,
    WINDOWING_KEY_SCAN_OFFSET = 16,
    WINDOWING_KEY_EXTENDED = 1u << 24,
    WINDOWING_KEY_ALT_DOWN = 1u << 29,
    WINDOWING_KEY_PREVIOUS = 1u << 30,
    WINDOWING_KEY_HOOK_SHIFT = 24,
    WINDOWING_KEY_HOOK_INJECTED = 0x10,
    WINDOWING_MOUSE_HOOK_INJECTED = 0x01,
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
    RuntimeStatus raw_input_status;
    bool pad_changed, osk_changed;
} WindowingInputNotification;

static RuntimeStatus queue_raw_gamepad_input(WindowingState *state, const WindowingGamepad *gamepad);

static void apply_gyro_right_stick(WindowingGamepad *gamepad, float vx, float vy)
{
    static const float gyro_stick_gain = 65535.0f;
    static const float gyro_stick_min = 4600.0f;
    static const float gyro_stick_min_soft = 0.025f;
    static const float stick_max = 32767.0f;
    float gx = vx * gyro_stick_gain;
    float gy = -vy * gyro_stick_gain;
    float gmag = sqrtf(gx * gx + gy * gy);
    float vmag = sqrtf(vx * vx + vy * vy);
    float smag = sqrtf((float)gamepad->right_x * (float)gamepad->right_x +
                       (float)gamepad->right_y * (float)gamepad->right_y);
    if (gmag > 0.0f) {
        float t = vmag < gyro_stick_min_soft ? vmag / gyro_stick_min_soft : 1.0f;
        float stick_fade = smag < gyro_stick_min ? 1.0f - smag / gyro_stick_min : 0.0f;
        float boost = gyro_stick_min * t * stick_fade;
        float out_mag = boost + gmag * (stick_max - boost) / stick_max;
        float scale = out_mag / gmag;
        gx *= scale;
        gy *= scale;
    }
    int rx = (int)gamepad->right_x + (int)gx;
    int ry = (int)gamepad->right_y + (int)gy;
    if (rx > 32767)
        rx = 32767;
    else if (rx < -32767)
        rx = -32767;
    if (ry > 32767)
        ry = 32767;
    else if (ry < -32767)
        ry = -32767;
    gamepad->right_x = (int16_t)rx;
    gamepad->right_y = (int16_t)ry;
}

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
    WindowingSwitchPad mapped = *raw_pad;
    mapped.buttons = buttons;
    if (state->pad_profile_configured)
        windowing_profile_map_controller(&state->pad_profile, &mapped);
    buttons = mapped.buttons;
    for (size_t index = 0; index < sizeof(button_mapping) / sizeof(button_mapping[0]); ++index) {
        if (buttons & button_mapping[index].source) {
            out_pad->buttons |= button_mapping[index].target;
        }
    }
    out_pad->left_trigger = (buttons & WINDOWING_SWITCH_ZL) ? UINT8_MAX : 0;
    out_pad->right_trigger = (buttons & WINDOWING_SWITCH_ZR) ? UINT8_MAX : 0;
    out_pad->left_x = mapped.left_x;
    out_pad->left_y = mapped.left_y;
    out_pad->right_x = mapped.right_x;
    out_pad->right_y = mapped.right_y;
    if (!state->osk.visible && !state->keyboard_mouse_mode && state->gyro_active)
        apply_gyro_right_stick(out_pad, state->gyro_vx, state->gyro_vy);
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
        bool publish_raw = state->gamepad.connected || gamepad.connected;
        ++gamepad.packet;
        state->gamepad = gamepad;
        ++state->hid_sequence;
        state->hid_history[state->hid_sequence % WINDOWING_HID_QUEUE_MAX] = gamepad;
        notification->gamepad = gamepad;
        notification->pad_changed = true;
        if (publish_raw)
            notification->raw_input_status = queue_raw_gamepad_input(state, &gamepad);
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
    if (notification->raw_input_status != RUNTIME_STATUS_OK && observer->raw_input_failed)
        observer->raw_input_failed(observer->context, notification->raw_input_status);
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

static void clear_gyro_state(WindowingState *state)
{
    state->gyro_active = false;
    state->gyro_vx = 0.0f;
    state->gyro_vy = 0.0f;
    state->gyro_chord_held = false;
}

static void update_switch_gyro_locked(WindowingState *state, uint64_t held);

static void publish_display_sample(WindowingState *state, const WindowingDisplaySample *sample, bool poll_gyro)
{
    bool captured = false;
    WindowingDisplaySample filtered;
    if (state->pad_capture) {
        filtered = *sample;
        if (state->pad_capture(state->pad_capture_context, &filtered.pad, sample->now_ns)) {
            filtered = (WindowingDisplaySample){.now_ns = sample->now_ns, .pad = {.connected = sample->pad.connected}};
            captured = true;
        }
        sample = &filtered;
    }
    if (captured || state->osk.visible) {
        clear_gyro_state(state);
    } else if (poll_gyro) {
        update_switch_gyro_locked(state, sample->pad.buttons);
    } else {
        state->gyro_active = sample->gyro_active;
        state->gyro_vx = sample->gyro_active ? sample->gyro_vx : 0.0f;
        state->gyro_vy = sample->gyro_active ? sample->gyro_vy : 0.0f;
    }
    bool previously_visible = state->osk.visible;
    state->raw_pad = sample->pad;
    windowing_update_display_locked(state, sample);
    if (!previously_visible && state->osk.visible)
        clear_gyro_state(state);
    WindowingInputNotification notification = { .observer = state->input_observer };
    if (previously_visible != state->osk.visible) {
        notification.osk = state->osk;
        notification.osk_changed = true;
    }
    update_gamepad(state, &notification);
    windowing_unlock_state(state);
    publish_notification(&notification);
}

RuntimeStatus windowing_capture_pad(RuntimeContext *runtime, WindowingPadCapture capture, void *context)
{
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(runtime, &state);
    if (status == RUNTIME_STATUS_OK) {
        state->pad_capture = capture;
        state->pad_capture_context = context;
        windowing_unlock_state(state);
    }
    return status;
}

RuntimeStatus windowing_submit_display_sample(RuntimeContext *context, const WindowingDisplaySample *sample)
{
    if (!sample)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(context, &state);
    if (status == RUNTIME_STATUS_OK)
        publish_display_sample(state, sample, false);
    return status;
}

bool windowing_gyro_pointer_active(const WindowingPadProfile *profile, bool handheld, uint64_t held_buttons,
                                   bool toggle_enabled)
{
    if (!profile)
        return false;
    uint32_t mode = __atomic_load_n(&profile->gyro_mode, __ATOMIC_RELAXED);
    bool detached = __atomic_load_n(&profile->gyro_detached, __ATOMIC_RELAXED);
    uint32_t button = __atomic_load_n(&profile->gyro_button, __ATOMIC_RELAXED);
    if (mode == 0)
        return false;
    if (detached && handheld)
        return false;
    if (mode == 2) {
        static const uint64_t buttons[] = {
            WINDOWING_SWITCH_ZL, WINDOWING_SWITCH_ZR, WINDOWING_SWITCH_L, WINDOWING_SWITCH_R,
            WINDOWING_SWITCH_STICK_LEFT, WINDOWING_SWITCH_STICK_RIGHT,
            WINDOWING_SWITCH_A, WINDOWING_SWITCH_B, WINDOWING_SWITCH_X, WINDOWING_SWITCH_Y
        };
        return (held_buttons & buttons[button % (sizeof(buttons) / sizeof(*buttons))]) != 0;
    }
    return toggle_enabled;
}

RuntimeStatus windowing_gyro_aim(RuntimeContext *context, float *out_x, float *out_y)
{
    if (!out_x || !out_y)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(context, &state);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (!state->gyro_active) {
        windowing_unlock_state(state);
        return RUNTIME_STATUS_NOT_FOUND;
    }
    *out_x = state->gyro_vx;
    *out_y = state->gyro_vy;
    windowing_unlock_state(state);
    return RUNTIME_STATUS_OK;
}

#ifdef __SWITCH__
static HidSixAxisSensorHandle gyro_handles[3];
static HidSixAxisSensorHandle gyro_handheld;
static pthread_once_t gyro_once = PTHREAD_ONCE_INIT;

static void gyro_pointer_init(void)
{
    hidGetSixAxisSensorHandles(&gyro_handles[0], 1, HidNpadIdType_No1, HidNpadStyleTag_NpadFullKey);
    hidGetSixAxisSensorHandles(&gyro_handles[1], 2, HidNpadIdType_No1, HidNpadStyleTag_NpadJoyDual);
    hidGetSixAxisSensorHandles(&gyro_handheld, 1, HidNpadIdType_Handheld, HidNpadStyleTag_NpadHandheld);
    hidStartSixAxisSensor(gyro_handles[0]);
    hidStartSixAxisSensor(gyro_handles[1]);
    hidStartSixAxisSensor(gyro_handles[2]);
    hidStartSixAxisSensor(gyro_handheld);
}

static bool gyro_read_sensor(HidSixAxisSensorHandle handle, float *out_x, float *out_y)
{
    HidSixAxisSensorState states[4];
    size_t count = hidGetSixAxisSensorStates(handle, states, 4);
    if (!count)
        return false;
    float sum_x = 0.0f;
    float sum_y = 0.0f;
    for (size_t index = 0; index < count; ++index) {
        sum_x -= states[index].angular_velocity.z;
        sum_y -= states[index].angular_velocity.x;
    }
    *out_x = sum_x / (float)count;
    *out_y = sum_y / (float)count;
    return true;
}

static bool gyro_compute_velocity(const WindowingPadProfile *profile, u32 style, u64 held, bool toggle_enabled,
                                  float *out_x, float *out_y)
{
    static const float gyro_deadzone = 0.003f;
    static const float gyro_soft = 0.015f;
    if (!windowing_gyro_pointer_active(profile, (style & HidNpadStyleTag_NpadHandheld) != 0, held, toggle_enabled))
        return false;
    pthread_once(&gyro_once, gyro_pointer_init);
    float vx = 0.0f;
    float vy = 0.0f;
    if (style & HidNpadStyleTag_NpadHandheld) {
        if (!gyro_read_sensor(gyro_handheld, &vx, &vy))
            return false;
    } else if (style & HidNpadStyleTag_NpadJoyDual) {
        uint32_t joycon = __atomic_load_n(&profile->gyro_joycon, __ATOMIC_RELAXED);
        if (joycon == 0) {
            if (!gyro_read_sensor(gyro_handles[1], &vx, &vy))
                return false;
        } else if (joycon == 1) {
            if (!gyro_read_sensor(gyro_handles[2], &vx, &vy))
                return false;
        } else {
            float lx = 0.0f;
            float ly = 0.0f;
            if (!gyro_read_sensor(gyro_handles[1], &lx, &ly) || !gyro_read_sensor(gyro_handles[2], &vx, &vy))
                return false;
            vx = (vx + lx) * 0.5f;
            vy = (vy + ly) * 0.5f;
        }
    } else if (style & HidNpadStyleTag_NpadFullKey) {
        if (!gyro_read_sensor(gyro_handles[0], &vx, &vy))
            return false;
    } else {
        return false;
    }
    float magnitude = sqrtf(vx * vx + vy * vy);
    if (magnitude < gyro_deadzone)
        return false;
    if (magnitude < gyro_soft) {
        float ramp = (magnitude - gyro_deadzone) / (gyro_soft - gyro_deadzone);
        vx *= ramp;
        vy *= ramp;
    }
    float scale = (float)__atomic_load_n(&profile->gyro_sensitivity, __ATOMIC_RELAXED) / 100.0f;
    vx *= scale;
    vy *= scale;
    if (vx == 0.0f && vy == 0.0f)
        return false;
    *out_x = vx;
    *out_y = vy;
    return true;
}
#endif

static void update_switch_gyro_locked(WindowingState *state, uint64_t held)
{
#ifdef __SWITCH__
    const uint64_t gyro_chord = WINDOWING_SWITCH_STICK_LEFT | WINDOWING_SWITCH_STICK_RIGHT;
    if ((held & gyro_chord) == gyro_chord && !state->gyro_chord_held) {
        bool enabled = !__atomic_load_n(&state->gyro_enabled, __ATOMIC_RELAXED);
        __atomic_store_n(&state->gyro_enabled, enabled, __ATOMIC_RELAXED);
    }
    state->gyro_chord_held = (held & gyro_chord) == gyro_chord;
    float gyro_x = 0.0f;
    float gyro_y = 0.0f;
    bool gyro_enabled = __atomic_load_n(&state->gyro_enabled, __ATOMIC_RELAXED);
    state->gyro_active = gyro_compute_velocity(&state->pad_profile, padGetStyleSet(&state->pad), held,
                                               gyro_enabled, &gyro_x, &gyro_y);
    state->gyro_vx = gyro_x;
    state->gyro_vy = gyro_y;
#else
    (void)state;
    (void)held;
#endif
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
    u64 held = padGetButtons(&state->pad);
    HidAnalogStickState left = padGetStickPos(&state->pad, 0), right = padGetStickPos(&state->pad, 1);
    HidTouchScreenState touch = {0};
    bool touching = hidGetTouchScreenStates(&touch, 1) != 0 && touch.count > 0;
    const WindowingDisplaySample sample = {
        .pad = {held, (int16_t)left.x, (int16_t)left.y,
                (int16_t)right.x, (int16_t)right.y, padIsConnected(&state->pad)},
        .now_ns = armTicksToNs(armGetSystemTick()),
        .touch_x = touching ? (int32_t)touch.touches[0].x : 0,
        .touch_y = touching ? (int32_t)touch.touches[0].y : 0,
        .touching = touching
    };
    publish_display_sample(state, &sample, true);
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

RuntimeStatus windowing_set_pad_profile(RuntimeContext *runtime, const WindowingPadProfile *profile)
{
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(runtime, &state);
    if (status == RUNTIME_STATUS_OK) {
        uint32_t previous_pointer_visible = state->pad_profile.pointer_visible;
        state->pad_profile_configured = profile != NULL;
        if (profile) {
            state->pad_profile = *profile;
            state->keyboard_mouse_mode = profile->keyboard_mouse;
        } else {
            state->pad_profile = (WindowingPadProfile){
                .gyro_joycon = 2,
                .gyro_sensitivity = 100,
                .gyro_detached = false
            };
            state->keyboard_mouse_mode = false;
        }
        if (previous_pointer_visible != state->pad_profile.pointer_visible)
            ++state->display.generation;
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

enum {
    HID_REPORT_LEGACY_SIZE = 15,
    HID_REPORT_XBOX_SIZE = WINDOWING_HID_MAX_INPUT_SIZE,
    HID_REPORT_XBOX_ID = 1,
    HID_SIGNED_AXIS_CENTER = 32768,
    HID_LEGACY_TRIGGER_STEP = 128,
    HID_XBOX_TRIGGER_SCALE = 257,
    HID_LEGACY_HAT_SHIFT = 10,
    HID_XBOX_HAT_OFFSET = 13,
    HID_XBOX_BUTTON_OFFSET = 14
};

static const uint8_t legacy_report_descriptor[] = {
    0x05, 0x01, 0x09, 0x05, 0xa1, 0x01,
    0xa1, 0x00, 0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x26, 0xff, 0xff,
    0x46, 0xff, 0xff, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02, 0xc0,
    0xa1, 0x00, 0x09, 0x33, 0x09, 0x34, 0x81, 0x02, 0xc0,
    0xa1, 0x00, 0x09, 0x32, 0x95, 0x01, 0x81, 0x02, 0xc0,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x0a, 0x25, 0x01, 0x45, 0x01,
    0x95, 0x0a, 0x75, 0x01, 0x81, 0x02,
    0x05, 0x01, 0x09, 0x39, 0x15, 0x01, 0x25, 0x08, 0x46, 0x3b, 0x10,
    0x75, 0x04, 0x95, 0x01, 0x65, 0x0e, 0x81, 0x42,
    0x95, 0x12, 0x75, 0x01, 0x81, 0x03, 0xc0
};

static const uint8_t xbox_report_descriptor[] = {
    0x05, 0x01, 0x09, 0x05, 0xa1, 0x01, 0x09, 0x05, 0xa1, 0x00, 0x85, HID_REPORT_XBOX_ID,
    0xa1, 0x00, 0x09, 0x30, 0x09, 0x31, 0x16, 0x00, 0x80, 0x26, 0xff, 0x7f,
    0x75, 0x10, 0x95, 0x02, 0x81, 0x02, 0xc0,
    0xa1, 0x00, 0x09, 0x33, 0x09, 0x34, 0x81, 0x02, 0xc0,
    0xa1, 0x00, 0x09, 0x32, 0x15, 0x00, 0x95, 0x01, 0x81, 0x02, 0xc0,
    0xa1, 0x00, 0x09, 0x35, 0x81, 0x02, 0xc0,
    0x09, 0x39, 0x15, 0x01, 0x25, 0x08, 0x75, 0x04, 0x81, 0x42,
    0x75, 0x01, 0x95, 0x04, 0x81, 0x01,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x0e, 0x15, 0x00, 0x25, 0x01, 0x95, 0x0e, 0x81, 0x02,
    0x95, 0x02, 0x81, 0x03,
    0x06, 0x00, 0xff, 0x19, 0x01, 0x29, 0x08, 0x95, 0x08, 0x81, 0x02, 0xc0, 0xc0
};

const WindowingHidDescription *windowing_hid_description(WindowingHidProfile profile)
{
    enum { XBOX_VENDOR_ID = 0x045e, XBOX_360_PRODUCT_ID = 0x028e, XBOX_360_VERSION = 0x0114 };
    static const WindowingHidDescription profiles[] = {
        [WINDOWING_HID_LEGACY_GAMEPAD] = {legacy_report_descriptor, sizeof(legacy_report_descriptor),
            HID_REPORT_LEGACY_SIZE, XBOX_VENDOR_ID, XBOX_360_PRODUCT_ID, XBOX_360_VERSION},
        [WINDOWING_HID_XBOX_GAMEPAD] = {xbox_report_descriptor, sizeof(xbox_report_descriptor),
            HID_REPORT_XBOX_SIZE, XBOX_VENDOR_ID, XBOX_360_PRODUCT_ID, XBOX_360_VERSION}
    };
    return (unsigned)profile < sizeof(profiles) / sizeof(*profiles) ? &profiles[profile] : NULL;
}

static void store_report_word(uint8_t *report, uint16_t value)
{
    report[0] = (uint8_t)value;
    report[1] = (uint8_t)(value >> 8);
}

static void encode_hid_report(WindowingHidProfile profile, const WindowingGamepad *pad, uint8_t *report, size_t size)
{
    static const uint16_t buttons[] = {
        WINDOWING_XINPUT_A, WINDOWING_XINPUT_B, WINDOWING_XINPUT_X, WINDOWING_XINPUT_Y,
        WINDOWING_XINPUT_SHOULDER_LEFT, WINDOWING_XINPUT_SHOULDER_RIGHT, WINDOWING_XINPUT_BACK,
        WINDOWING_XINPUT_START, WINDOWING_XINPUT_STICK_LEFT, WINDOWING_XINPUT_STICK_RIGHT,
        WINDOWING_XINPUT_UP, WINDOWING_XINPUT_RIGHT, WINDOWING_XINPUT_DOWN, WINDOWING_XINPUT_LEFT
    };
    static const uint8_t hats[3][3] = {{8, 1, 2}, {7, 0, 3}, {6, 5, 4}};
    int horizontal = !!(pad->buttons & WINDOWING_XINPUT_RIGHT) - !!(pad->buttons & WINDOWING_XINPUT_LEFT);
    int vertical = !!(pad->buttons & WINDOWING_XINPUT_DOWN) - !!(pad->buttons & WINDOWING_XINPUT_UP);
    uint8_t hat = hats[vertical + 1][horizontal + 1];
    bool legacy = profile == WINDOWING_HID_LEGACY_GAMEPAD;
    uint16_t pressed = 0;
    size_t button_count = legacy ? HID_LEGACY_HAT_SHIFT : sizeof(buttons) / sizeof(*buttons);
    for (size_t index = 0; index < button_count; ++index)
        if (pad->buttons & buttons[index])
            pressed |= (uint16_t)(1u << index);
    memset(report, 0, size);
    int32_t axes[] = {pad->left_x, pad->left_y, pad->right_x, pad->right_y};
    for (size_t index = 0; index < sizeof(axes) / sizeof(*axes); ++index) {
        int32_t axis = axes[index];
        if (legacy)
            axis = index % 2 ? INT16_MAX - axis : axis + HID_SIGNED_AXIS_CENTER;
        store_report_word(report + 1 + index * sizeof(uint16_t), (uint16_t)axis);
    }
    if (legacy) {
        int32_t trigger = HID_SIGNED_AXIS_CENTER + (pad->left_trigger - pad->right_trigger) * HID_LEGACY_TRIGGER_STEP;
        store_report_word(report + 9, (uint16_t)trigger);
        store_report_word(report + 11, (uint16_t)(pressed | (hat << HID_LEGACY_HAT_SHIFT)));
    } else {
        report[0] = HID_REPORT_XBOX_ID;
        store_report_word(report + 9, (uint16_t)(pad->left_trigger * HID_XBOX_TRIGGER_SCALE / 2));
        store_report_word(report + 11, (uint16_t)(pad->right_trigger * HID_XBOX_TRIGGER_SCALE / 2));
        report[HID_XBOX_HAT_OFFSET] = hat;
        store_report_word(report + HID_XBOX_BUTTON_OFFSET, pressed);
    }
}

RuntimeStatus windowing_register_raw_input(RuntimeContext *runtime, GuestProcess *process,
                                           const WindowingRawInputRegistration registrations[WINDOWING_RAW_TYPE_COUNT])
{
    if (!registrations)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(runtime, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingRawInputRegistration replacement[WINDOWING_RAW_TYPE_COUNT] = {0};
    for (size_t type = 0; type < WINDOWING_RAW_TYPE_COUNT; ++type) {
        const WindowingRawInputRegistration *registration = &registrations[type];
        if (!registration->device)
            continue;
        WindowingWindow *window = registration->target ? lookup_user_window(guest, registration->target) : NULL;
        if (!window && (registration->target || registration->input_sink)) {
            status = RUNTIME_STATUS_INVALID_ARGUMENT;
            break;
        }
        replacement[type] = *registration;
        if (window)
            replacement[type].target = window->user_handle;
    }
    if (status == RUNTIME_STATUS_OK)
        memcpy(guest->raw_input, replacement, sizeof(replacement));
    windowing_unlock_state(guest->state);
    return status;
}

static RuntimeStatus queue_raw_report(WindowingWindow *target, WindowingMessage message,
                                      const WindowingRawInputRegistration *registration, bool focused)
{
    enum { RAW_FOREGROUND = 0, RAW_INPUT_SINK = 1 };
    message.window = target->object.handle;
    message.parameter = focused ? RAW_FOREGROUND : RAW_INPUT_SINK;
    message.raw_device = registration->device;
    return windowing_queue_raw_input(target, &message);
}

static RuntimeStatus queue_raw_desktop_input(WindowingDesktop *desktop, WindowingWindow *legacy_target,
                                             WindowingMessage message)
{
    WindowingWindow *foreground = desktop->foreground;
    for (WindowingGuest *guest = desktop->object.state->guests; guest; guest = guest->next) {
        const WindowingRawInputRegistration *registration = &guest->raw_input[message.raw_type];
        bool focused = foreground && foreground->object.guest == guest;
        if (!registration->device || (!focused && !registration->input_sink))
            continue;
        WindowingWindow *target = registration->target ? lookup_user_window(guest, registration->target) :
            legacy_target && legacy_target->object.guest == guest ? legacy_target : foreground;
        if (target && target->thread->desktop == desktop) {
            RuntimeStatus status = queue_raw_report(target, message, registration, focused);
            if (status != RUNTIME_STATUS_OK)
                return status;
        }
    }
    return RUNTIME_STATUS_OK;
}

static bool uses_legacy_input(const WindowingDesktop *desktop, WindowingRawInputType type)
{
    WindowingWindow *foreground = desktop->foreground;
    return !foreground || !foreground->object.guest->raw_input[type].no_legacy;
}

static RuntimeStatus queue_raw_gamepad_input(WindowingState *state, const WindowingGamepad *gamepad)
{
    WindowingMessage message = {.time_ms = state->clock_ms, .code = WINDOWING_WM_INPUT,
        .category = WINDOWING_QUEUE_RAW_INPUT, .input_origin = WINDOWING_INPUT_HARDWARE,
        .raw_type = WINDOWING_RAW_HID, .raw_size = HID_REPORT_LEGACY_SIZE};
    RuntimeStatus result = RUNTIME_STATUS_OK;
    bool encoded = false;
    for (WindowingGuest *guest = state->guests; guest; guest = guest->next) {
        const WindowingRawInputRegistration *registration = &guest->raw_input[WINDOWING_RAW_HID];
        if (!registration->device)
            continue;
        WindowingWindow *target = registration->target ? lookup_user_window(guest, registration->target) : NULL;
        if (!registration->target) {
            for (WindowingThread *thread = guest->threads; thread; thread = thread->next) {
                WindowingWindow *foreground = thread->desktop->foreground;
                if (foreground && foreground->object.guest == guest) {
                    target = foreground;
                    break;
                }
            }
        }
        if (!target)
            continue;
        WindowingWindow *foreground = target->thread->desktop->foreground;
        bool focused = foreground && foreground->object.guest == guest;
        if (!focused && !registration->input_sink)
            continue;
        if (!encoded) {
            encode_hid_report(WINDOWING_HID_LEGACY_GAMEPAD, gamepad, message.raw_report, message.raw_size);
            encoded = true;
        }
        RuntimeStatus status = queue_raw_report(target, message, registration, focused);
        if (result == RUNTIME_STATUS_OK && status != RUNTIME_STATUS_OK)
            result = status;
    }
    return result;
}

RuntimeStatus windowing_hid_start_reader(RuntimeContext *runtime, uint64_t *cursor)
{
    if (!cursor)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(runtime, &state);
    if (status == RUNTIME_STATUS_OK) {
        *cursor = state->hid_sequence;
        windowing_unlock_state(state);
    }
    return status;
}

bool windowing_hid_report_ready(RuntimeContext *runtime, uint64_t cursor)
{
    uint64_t latest;
    return windowing_hid_start_reader(runtime, &latest) == RUNTIME_STATUS_OK && cursor <= latest;
}

bool windowing_hid_presented(RuntimeContext *runtime)
{
    WindowingState *state;
    if (windowing_lock_state(runtime, &state) != RUNTIME_STATUS_OK)
        return false;
    bool presented = !state->keyboard_mouse_mode;
    windowing_unlock_state(state);
    return presented;
}

RuntimeStatus windowing_hid_read(RuntimeContext *runtime, WindowingHidProfile profile, uint64_t *cursor,
                                size_t queue_depth, void *report, size_t capacity)
{
    const WindowingHidDescription *description = windowing_hid_description(profile);
    if (!description || !report || (cursor && (queue_depth < WINDOWING_HID_QUEUE_MIN ||
                                                queue_depth > WINDOWING_HID_QUEUE_MAX)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (capacity < description->input_size)
        return RUNTIME_STATUS_LIMIT_REACHED;
    WindowingState *state;
    RuntimeStatus status = windowing_lock_state(runtime, &state);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingGamepad gamepad = state->gamepad;
    if (cursor && *cursor > state->hid_sequence) {
        status = RUNTIME_STATUS_BUSY;
    } else if (cursor) {
        if (state->hid_sequence - *cursor >= queue_depth)
            *cursor = state->hid_sequence - queue_depth + 1;
        gamepad = state->hid_history[*cursor % WINDOWING_HID_QUEUE_MAX];
        ++*cursor;
    }
    windowing_unlock_state(state);
    if (status == RUNTIME_STATUS_OK)
        encode_hid_report(profile, &gamepad, report, description->input_size);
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
        if (visible)
            clear_gyro_state(state);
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

static void update_key(WindowingDesktop *desktop, const WindowingKeyInput *key, uint8_t message_key)
{
    windowing_set_desktop_key(desktop, key->virtual_key, key->down);
    if (message_key != key->virtual_key) {
        uint8_t left = (uint8_t)(WINDOWING_VK_LEFT_SHIFT + (message_key - WINDOWING_VK_SHIFT) * 2);
        windowing_set_desktop_key(desktop, message_key,
                                  key_down(&desktop->input, left) || key_down(&desktop->input, (uint8_t)(left + 1)));
    }
}

typedef struct RawMouseReport {
    uint16_t flags, padding, button_flags, button_data;
    uint32_t raw_buttons;
    int32_t delta_x, delta_y;
    uint32_t information;
} RawMouseReport;

typedef struct RawKeyboardReport {
    uint16_t scan_code, flags, reserved, virtual_key;
    uint32_t message, information;
} RawKeyboardReport;

_Static_assert(sizeof(RawMouseReport) == WINDOWING_RAW_REPORT_CAPACITY && sizeof(RawKeyboardReport) == 16,
               "Raw Input report layouts");

static WindowingMessage raw_message(WindowingDesktop *desktop, const WindowingHardwareInput *hardware,
                                    WindowingRawInputType type, int32_t x, int32_t y)
{
    return (WindowingMessage){.time_ms = hardware->time ? hardware->time : desktop->object.state->clock_ms,
        .code = WINDOWING_WM_INPUT, .category = WINDOWING_QUEUE_RAW_INPUT, .x = x, .y = y,
        .input_info = hardware->info, .input_origin = hardware->origin, .raw_type = (uint8_t)type};
}

static RuntimeStatus queue_raw_keyboard(WindowingDesktop *desktop, WindowingWindow *window,
                                         const WindowingHardwareInput *hardware, uint32_t code)
{
    enum { RAW_KEY_BREAK = 1, RAW_KEY_EXTENDED = 2 };
    const WindowingKeyInput *key = &hardware->key;
    RawKeyboardReport report = {.scan_code = key->scan_code, .virtual_key = modifier_key(key->virtual_key),
        .flags = (key->down ? 0 : RAW_KEY_BREAK) | (key->extended ? RAW_KEY_EXTENDED : 0),
        .message = code, .information = (uint32_t)hardware->info};
    WindowingMessage raw = raw_message(desktop, hardware, WINDOWING_RAW_KEYBOARD,
                                        desktop->input.mouse_x, desktop->input.mouse_y);
    raw.raw_size = sizeof(report);
    memcpy(raw.raw_report, &report, sizeof(report));
    return queue_raw_desktop_input(desktop, window, raw);
}

static RuntimeStatus enqueue_key(WindowingThread *caller, WindowingWindow *window, const WindowingKeyInput *key,
                                 const WindowingHardwareInput *hardware)
{
    WindowingDesktop *desktop = caller->desktop;
    WindowingInputState *state = &desktop->input;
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
    WindowingMessage message = { .window = window ? window->object.handle : 0, .parameter = message_key, .detail = detail,
        .time_ms = desktop->object.state->clock_ms, .code = codes[system_key][key->down],
        .category = WINDOWING_QUEUE_KEY, .x = state->mouse_x, .y = state->mouse_y };
    if (hardware) {
        message.input_info = hardware->info;
        message.input_origin = hardware->origin;
        message.input_flags = (detail & (WINDOWING_KEY_EXTENDED | WINDOWING_KEY_ALT_DOWN |
                                         WINDOWING_KEY_RELEASED)) >> WINDOWING_KEY_HOOK_SHIFT;
        if (hardware->unicode_packet) {
            message.parameter = WINDOWING_VK_PACKET;
            message.detail = 1u | ((uint32_t)hardware->unicode << WINDOWING_KEY_SCAN_OFFSET);
            message.input_flags = 0;
        }
        if (hardware->origin == WINDOWING_INPUT_INJECTED)
            message.input_flags |= WINDOWING_KEY_HOOK_INJECTED;
        if (hardware->time)
            message.time_ms = hardware->time;
    }
    RuntimeStatus status = hardware && !hardware->unicode_packet ?
        queue_raw_keyboard(desktop, window, hardware, message.code) : RUNTIME_STATUS_OK;
    if (status == RUNTIME_STATUS_OK && window &&
        (!hardware || hardware->unicode_packet || uses_legacy_input(desktop, WINDOWING_RAW_KEYBOARD)))
        status = windowing_queue_input(window, &message, 1);
    if (status == RUNTIME_STATUS_OK && !(hardware && hardware->unicode_packet)) {
        update_key(desktop, key, message_key);
        windowing_update_shared_input(window ? window->thread : caller);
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
        status = window ? enqueue_key(window->thread, window, key, NULL) : RUNTIME_STATUS_NOT_FOUND;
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
        uint8_t virtual_key;
    } button_events[] = {
        { WINDOWING_MOUSE_LEFT, WINDOWING_WM_LEFT_DOWN, WINDOWING_WM_LEFT_UP, WINDOWING_VK_LEFT_BUTTON },
        { WINDOWING_MOUSE_RIGHT, WINDOWING_WM_RIGHT_DOWN, WINDOWING_WM_RIGHT_UP, WINDOWING_VK_RIGHT_BUTTON },
        { WINDOWING_MOUSE_MIDDLE, WINDOWING_WM_MIDDLE_DOWN, WINDOWING_WM_MIDDLE_UP, WINDOWING_VK_MIDDLE_BUTTON }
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
        for (size_t index = 0; index < sizeof(button_events) / sizeof(*button_events); ++index) {
            uint32_t button = button_events[index].button;
            if ((input->mouse_buttons ^ mouse->buttons) & button)
                windowing_set_desktop_key(window->thread->desktop, button_events[index].virtual_key,
                                          (mouse->buttons & button) != 0);
        }
        input->mouse_x = mouse->x;
        input->mouse_y = mouse->y;
        input->mouse_buttons = mouse->buttons;
        window->thread->desktop->cursor_changed = (uint32_t)window->object.state->clock_ms;
        windowing_update_shared_input(window->thread);
    }
    return status;
}

static int32_t clip_coordinate(int64_t value, int32_t low, int32_t high)
{
    return value < low ? low : value >= high ? high - 1 : (int32_t)value;
}

static WindowingWindow *hardware_target(WindowingThread *caller, WindowingWindow *explicit_window, bool keyboard,
                                        int32_t x, int32_t y)
{
    WindowingDesktop *desktop = caller->desktop;
    WindowingThread *foreground = windowing_resolve_input_thread(desktop->foreground ?
                                                                 desktop->foreground->thread : caller);
    if (keyboard) {
        if (explicit_window)
            return explicit_window;
        if (foreground->focus)
            return foreground->focus;
        return foreground->active ? foreground->active : desktop->foreground;
    }
    if (foreground->capture)
        return foreground->capture;
    return explicit_window ? explicit_window : windowing_pointer_target(desktop, x, y);
}

static uint32_t mouse_key_flags(const WindowingInputState *state, uint32_t buttons)
{
    if (key_down(state, WINDOWING_VK_SHIFT))
        buttons |= WINDOWING_MOUSE_SHIFT;
    if (key_down(state, WINDOWING_VK_CONTROL))
        buttons |= WINDOWING_MOUSE_CONTROL;
    return buttons;
}

static WindowingMessage hardware_mouse_event(WindowingWindow *window, const WindowingHardwareInput *hardware,
                                            WindowingMouseInput mouse, uint32_t code, uint32_t category,
                                            uint32_t buttons, int16_t data)
{
    WindowingMessage event = mouse_message(window, &mouse, code, category, buttons, data);
    event.input_info = hardware->info;
    event.input_origin = hardware->origin;
    if (hardware->origin == WINDOWING_INPUT_INJECTED)
        event.input_flags = WINDOWING_MOUSE_HOOK_INJECTED;
    if (hardware->time)
        event.time_ms = hardware->time;
    return event;
}

static RuntimeStatus send_mouse_packet(WindowingThread *caller, WindowingWindow *explicit_window,
                                       const WindowingHardwareInput *hardware)
{
    enum { MOUSE_X1 = 1, MOUSE_X2 = 2, WM_XBUTTON_DOWN = 0x020b, WM_XBUTTON_UP = 0x020c,
           RAW_MOUSE_WHEEL = 0x0400, RAW_MOUSE_HORIZONTAL_WHEEL = 0x0800 };
    static const struct {
        uint32_t flag, button, message;
        uint8_t virtual_key;
        bool down;
    } transitions[] = {
        {WINDOWING_MOUSE_LEFT_DOWN, WINDOWING_MOUSE_LEFT, WINDOWING_WM_LEFT_DOWN, WINDOWING_VK_LEFT_BUTTON, true},
        {WINDOWING_MOUSE_LEFT_UP, WINDOWING_MOUSE_LEFT, WINDOWING_WM_LEFT_UP, WINDOWING_VK_LEFT_BUTTON, false},
        {WINDOWING_MOUSE_RIGHT_DOWN, WINDOWING_MOUSE_RIGHT, WINDOWING_WM_RIGHT_DOWN, WINDOWING_VK_RIGHT_BUTTON, true},
        {WINDOWING_MOUSE_RIGHT_UP, WINDOWING_MOUSE_RIGHT, WINDOWING_WM_RIGHT_UP, WINDOWING_VK_RIGHT_BUTTON, false},
        {WINDOWING_MOUSE_MIDDLE_DOWN, WINDOWING_MOUSE_MIDDLE, WINDOWING_WM_MIDDLE_DOWN, WINDOWING_VK_MIDDLE_BUTTON, true},
        {WINDOWING_MOUSE_MIDDLE_UP, WINDOWING_MOUSE_MIDDLE, WINDOWING_WM_MIDDLE_UP, WINDOWING_VK_MIDDLE_BUTTON, false},
        {WINDOWING_MOUSE_EXTRA_DOWN, WINDOWING_MOUSE_EXTRA1, WM_XBUTTON_DOWN, WINDOWING_VK_EXTRA_BUTTON1, true},
        {WINDOWING_MOUSE_EXTRA_UP, WINDOWING_MOUSE_EXTRA1, WM_XBUTTON_UP, WINDOWING_VK_EXTRA_BUTTON1, false},
        {WINDOWING_MOUSE_EXTRA_DOWN, WINDOWING_MOUSE_EXTRA2, WM_XBUTTON_DOWN, WINDOWING_VK_EXTRA_BUTTON2, true},
        {WINDOWING_MOUSE_EXTRA_UP, WINDOWING_MOUSE_EXTRA2, WM_XBUTTON_UP, WINDOWING_VK_EXTRA_BUTTON2, false}
    };
    WindowingDesktop *desktop = caller->desktop;
    WindowingInputState next = desktop->input;
    WindowingMouseInput mouse = {.x = next.mouse_x, .y = next.mouse_y};
    uint32_t flags = hardware->flags;
    bool move = (flags & WINDOWING_MOUSE_MOVE) != 0;
    bool absolute = (flags & WINDOWING_MOUSE_ABSOLUTE) != 0;
    bool legacy = uses_legacy_input(desktop, WINDOWING_RAW_MOUSE);
    RawMouseReport report = {.information = (uint32_t)hardware->info};
    if (move) {
        if (!absolute) {
            report.delta_x = hardware->x;
            report.delta_y = hardware->y;
        } else if (desktop->has_pointed_position && !(flags & WINDOWING_MOUSE_LEFT_DOWN)) {
            report.delta_x = windowing_user_clamp_coordinate((int64_t)hardware->x - desktop->pointed_x);
            report.delta_y = windowing_user_clamp_coordinate((int64_t)hardware->y - desktop->pointed_y);
        }
        if (legacy) {
            WindowingRectangle clip = desktop->cursor_clip;
            mouse.x = clip_coordinate((absolute ? 0 : (int64_t)mouse.x) + hardware->x, clip.left, clip.right);
            mouse.y = clip_coordinate((absolute ? 0 : (int64_t)mouse.y) + hardware->y, clip.top, clip.bottom);
        }
    }
    WindowingWindow *window = hardware_target(caller, explicit_window, false, mouse.x, mouse.y);
    WindowingMessage events[sizeof(transitions) / sizeof(*transitions) + 3];
    size_t count = 0;
    uint32_t key_transitions = 0;
    if (legacy && window && move)
        events[count++] = hardware_mouse_event(window, hardware, mouse, WINDOWING_WM_MOUSEMOVE,
            WINDOWING_QUEUE_MOUSE_MOVE, mouse_key_flags(&next, next.mouse_buttons), 0);
    for (size_t index = 0; index < sizeof(transitions) / sizeof(*transitions); ++index) {
        uint32_t button = transitions[index].button;
        int16_t extra = button == WINDOWING_MOUSE_EXTRA1 ? MOUSE_X1 : button == WINDOWING_MOUSE_EXTRA2 ? MOUSE_X2 : 0;
        if (!(flags & transitions[index].flag) || (extra && !(hardware->mouse_data & (uint32_t)extra)))
            continue;
        bool down = transitions[index].down;
        next.mouse_buttons = down ? next.mouse_buttons | button : next.mouse_buttons & ~button;
        key_transitions |= UINT32_C(1) << index;
        if (legacy && window)
            events[count++] = hardware_mouse_event(window, hardware, mouse, transitions[index].message,
                WINDOWING_QUEUE_MOUSE_BUTTON, mouse_key_flags(&next, next.mouse_buttons), extra);
    }
    if (flags & WINDOWING_MOUSE_WHEEL)
        report.button_flags |= RAW_MOUSE_WHEEL;
    if (flags & WINDOWING_MOUSE_HORIZONTAL_WHEEL)
        report.button_flags |= RAW_MOUSE_HORIZONTAL_WHEEL;
    if (report.button_flags)
        report.button_data = (uint16_t)hardware->mouse_data;
    report.button_flags |= (uint16_t)key_transitions;
    if (legacy && window && (flags & WINDOWING_MOUSE_WHEEL))
        events[count++] = hardware_mouse_event(window, hardware, mouse, WINDOWING_WM_MOUSEWHEEL,
            WINDOWING_QUEUE_MOUSE_BUTTON, mouse_key_flags(&next, next.mouse_buttons), (int16_t)hardware->mouse_data);
    if (legacy && window && (flags & WINDOWING_MOUSE_HORIZONTAL_WHEEL))
        events[count++] = hardware_mouse_event(window, hardware, mouse, WINDOWING_WM_MOUSEHWHEEL,
            WINDOWING_QUEUE_MOUSE_BUTTON, mouse_key_flags(&next, next.mouse_buttons), (int16_t)hardware->mouse_data);
    WindowingMessage raw = raw_message(desktop, hardware, WINDOWING_RAW_MOUSE, mouse.x, mouse.y);
    raw.raw_size = sizeof(report);
    memcpy(raw.raw_report, &report, sizeof(report));
    RuntimeStatus status = move || report.button_flags ? queue_raw_desktop_input(desktop, window, raw) : RUNTIME_STATUS_OK;
    if (status == RUNTIME_STATUS_OK && window && count)
        status = windowing_queue_input(window, events, count);
    if (status == RUNTIME_STATUS_OK) {
        next.mouse_x = mouse.x;
        next.mouse_y = mouse.y;
        desktop->input = next;
        if (absolute) {
            desktop->pointed_x = hardware->x;
            desktop->pointed_y = hardware->y;
            desktop->has_pointed_position = true;
        }
        for (size_t index = 0; index < sizeof(transitions) / sizeof(*transitions); ++index)
            if (key_transitions & (UINT32_C(1) << index))
                windowing_set_desktop_key(desktop, transitions[index].virtual_key, transitions[index].down);
        if (move && legacy)
            desktop->cursor_changed = hardware->time ? hardware->time : (uint32_t)caller->guest->state->clock_ms;
        windowing_update_shared_input(window ? window->thread : caller);
    }
    return status;
}

RuntimeStatus windowing_send_hardware_input(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                            const WindowingHardwareInput *hardware, WindowingCursorPosition *position)
{
    if (!hardware || !position || !hardware->origin ||
        (hardware->keyboard && !hardware->unicode_packet && !hardware->key.virtual_key))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingWindow *explicit_window = lookup_user_window(guest, hardware->window);
    WindowingThread *caller;
    status = windowing_thread_get(guest, thread_id, &caller);
    if (status == RUNTIME_STATUS_OK && hardware->window &&
        (!explicit_window || explicit_window->thread->desktop != caller->desktop))
        status = RUNTIME_STATUS_NOT_FOUND;
    if (status == RUNTIME_STATUS_OK) {
        WindowingInputState *input = &caller->desktop->input;
        position->previous_x = input->mouse_x;
        position->previous_y = input->mouse_y;
        if (hardware->keyboard) {
            WindowingWindow *target = hardware_target(caller, explicit_window, true, input->mouse_x, input->mouse_y);
            status = enqueue_key(caller, target, &hardware->key, hardware);
        } else {
            status = send_mouse_packet(caller, explicit_window, hardware);
        }
        position->x = input->mouse_x;
        position->y = input->mouse_y;
    }
    windowing_unlock_state(guest->state);
    return status;
}

RuntimeStatus windowing_change_cursor(RuntimeContext *context, GuestProcess *process, uint32_t thread_id,
                                     const WindowingCursorChange *change, WindowingCursorResult *result)
{
    if (!change || !result ||
        ((change->flags & WINDOWING_CURSOR_CLIP) &&
         (change->clip.left >= change->clip.right || change->clip.top >= change->clip.bottom)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    WindowingGuest *guest;
    RuntimeStatus status = windowing_lock_guest(context, process, &guest);
    if (status != RUNTIME_STATUS_OK)
        return status;
    WindowingThread *thread;
    status = windowing_thread_get(guest, thread_id, &thread);
    if (status == RUNTIME_STATUS_OK) {
        WindowingDesktop *desktop = thread->desktop;
        WindowingInputState *input = &desktop->input;
        result->previous_handle = thread->cursor_handle;
        result->previous_count = thread->cursor_count;
        result->position.previous_x = input->mouse_x;
        result->position.previous_y = input->mouse_y;
        uint32_t flags = change->flags;
        if (flags & WINDOWING_CURSOR_HANDLE)
            thread->cursor_handle = change->handle;
        if (flags & WINDOWING_CURSOR_COUNT) {
            int64_t count = (int64_t)thread->cursor_count + change->count;
            thread->cursor_count = count > INT32_MAX ? INT32_MAX : count < INT32_MIN ? INT32_MIN : (int32_t)count;
        }
        if (flags & WINDOWING_CURSOR_CLIP)
            desktop->cursor_clip = change->clip;
        if (flags & WINDOWING_CURSOR_NO_CLIP)
            desktop->cursor_clip = (WindowingRectangle){0, 0, WINDOWING_TOUCH_WIDTH, WINDOWING_TOUCH_HEIGHT};
        if (flags & (WINDOWING_CURSOR_POSITION | WINDOWING_CURSOR_CLIP)) {
            WindowingRectangle clip = desktop->cursor_clip;
            input->mouse_x = clip_coordinate(flags & WINDOWING_CURSOR_POSITION ? change->x : input->mouse_x,
                                             clip.left, clip.right);
            input->mouse_y = clip_coordinate(flags & WINDOWING_CURSOR_POSITION ? change->y : input->mouse_y,
                                             clip.top, clip.bottom);
            desktop->cursor_changed = (uint32_t)guest->state->clock_ms;
        }
        result->position.x = input->mouse_x;
        result->position.y = input->mouse_y;
        result->clip = desktop->cursor_clip;
        result->changed = desktop->cursor_changed;
        windowing_update_shared_input(thread);
    }
    windowing_unlock_state(guest->state);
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
