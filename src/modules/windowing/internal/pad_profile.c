#include "windowing_internal.h"

#include <limits.h>
#include <math.h>

enum {
    PAD_DIGITAL_SOURCES = 16,
    PAD_STICK_DIRECTIONS = 4,
    PAD_DIGITAL_THRESHOLD = 12000,
    PAD_AXIS_MAX = INT16_MAX,
    PAD_PERCENT_SCALE = 100,
    PAD_KEYBOARD_LIMIT = 256,
    PAD_KEY_WORD_BITS = 64,
    PAD_MOUSE_LEFT = 0x100,
    PAD_WHEEL_UP = 0x105,
    PAD_MOUSE_MOVE_UP = 0x109,
    PAD_MOUSE_MOVE_END = 0x10d
};

static const struct { const char *name; uint64_t button; } sources[WINDOWING_PAD_SOURCES] = {
    {"A", WINDOWING_SWITCH_A}, {"B", WINDOWING_SWITCH_B}, {"X", WINDOWING_SWITCH_X}, {"Y", WINDOWING_SWITCH_Y},
    {"L", WINDOWING_SWITCH_L}, {"R", WINDOWING_SWITCH_R}, {"ZL", WINDOWING_SWITCH_ZL}, {"ZR", WINDOWING_SWITCH_ZR},
    {"PLUS", WINDOWING_SWITCH_PLUS}, {"MINUS", WINDOWING_SWITCH_MINUS},
    {"STICKL", WINDOWING_SWITCH_STICK_LEFT}, {"STICKR", WINDOWING_SWITCH_STICK_RIGHT},
    {"UP", WINDOWING_SWITCH_UP}, {"DOWN", WINDOWING_SWITCH_DOWN},
    {"LEFT", WINDOWING_SWITCH_LEFT}, {"RIGHT", WINDOWING_SWITCH_RIGHT},
    {"LUP", 0}, {"LDOWN", 0}, {"LLEFT", 0}, {"LRIGHT", 0},
    {"RUP", 0}, {"RDOWN", 0}, {"RLEFT", 0}, {"RRIGHT", 0}
};

RuntimeStatus windowing_pad_source_index(const char *name, size_t *out_index)
{
    if (!name || !out_index)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    for (size_t index = 0; index < WINDOWING_PAD_SOURCES; ++index) {
        if (!strcmp(name, sources[index].name)) {
            *out_index = index;
            return RUNTIME_STATUS_OK;
        }
    }
    return RUNTIME_STATUS_NOT_FOUND;
}

static void filter_stick(int16_t *x, int16_t *y, uint32_t percent)
{
    if (!percent)
        return;
    double length = hypot(*x, *y), minimum = (double)PAD_AXIS_MAX * percent / PAD_PERCENT_SCALE;
    if (length <= minimum || percent >= PAD_PERCENT_SCALE) {
        *x = *y = 0;
        return;
    }
    double ratio = (fmin(length, PAD_AXIS_MAX) - minimum) * PAD_AXIS_MAX / ((PAD_AXIS_MAX - minimum) * length);
    *x = (int16_t)lround(*x * ratio);
    *y = (int16_t)lround(*y * ratio);
}

static WindowingSwitchPad filter_pad(const WindowingPadProfile *profile, const WindowingSwitchPad *pad)
{
    WindowingSwitchPad filtered = *pad;
    filter_stick(&filtered.left_x, &filtered.left_y, profile->left_deadzone);
    filter_stick(&filtered.right_x, &filtered.right_y, profile->right_deadzone);
    return filtered;
}

static int pad_strength(const WindowingSwitchPad *pad, size_t index)
{
    if (index < PAD_DIGITAL_SOURCES)
        return (pad->buttons & sources[index].button) ? PAD_AXIS_MAX : 0;
    const int directions[] = {pad->left_y, -(int)pad->left_y, -(int)pad->left_x, pad->left_x,
                              pad->right_y, -(int)pad->right_y, -(int)pad->right_x, pad->right_x};
    int value = directions[index - PAD_DIGITAL_SOURCES];
    return value < 0 ? 0 : value > PAD_AXIS_MAX ? PAD_AXIS_MAX : value;
}

static void update_strength(int *target, int value)
{
    if (value > *target)
        *target = value;
}

void windowing_profile_map_controller(const WindowingPadProfile *profile, WindowingSwitchPad *pad)
{
    WindowingSwitchPad filtered = filter_pad(profile, pad);
    int strengths[WINDOWING_PAD_SOURCES] = {0};
    for (size_t source = 0; source < WINDOWING_PAD_SOURCES; ++source) {
        int value = pad_strength(&filtered, source);
        for (size_t binding = 0; value && binding < WINDOWING_PAD_CHORD_CAPACITY; ++binding) {
            uint16_t target = profile->controller[source][binding];
            if (target && target <= WINDOWING_PAD_SOURCES)
                update_strength(&strengths[target - 1], value);
        }
    }
    pad->buttons = 0;
    for (size_t target = 0; target < PAD_DIGITAL_SOURCES; ++target)
        if (strengths[target] > PAD_DIGITAL_THRESHOLD)
            pad->buttons |= sources[target].button;
    const int *left = strengths + PAD_DIGITAL_SOURCES, *right = left + PAD_STICK_DIRECTIONS;
    pad->left_x = (int16_t)(left[3] - left[2]);
    pad->left_y = (int16_t)(left[0] - left[1]);
    pad->right_x = (int16_t)(right[3] - right[2]);
    pad->right_y = (int16_t)(right[0] - right[1]);
}

WindowingSwitchPad windowing_profile_map_keyboard(const WindowingPadProfile *profile, const WindowingSwitchPad *pad,
                                                  uint64_t *keys, uint32_t *buttons, uint32_t *wheels)
{
    WindowingSwitchPad filtered = filter_pad(profile, pad);
    int motion[PAD_STICK_DIRECTIONS] = {0};
    for (size_t source = 0; source < WINDOWING_PAD_SOURCES; ++source) {
        int value = pad_strength(&filtered, source);
        for (size_t binding = 0; value && binding < WINDOWING_PAD_CHORD_CAPACITY; ++binding) {
            uint16_t target = profile->keyboard[source][binding];
            if (target >= PAD_MOUSE_MOVE_UP && target < PAD_MOUSE_MOVE_END)
                update_strength(&motion[target - PAD_MOUSE_MOVE_UP], value);
            else if (!target || value <= PAD_DIGITAL_THRESHOLD)
                continue;
            else if (target < PAD_KEYBOARD_LIMIT)
                keys[target / PAD_KEY_WORD_BITS] |= UINT64_C(1) << (target % PAD_KEY_WORD_BITS);
            else if (target < PAD_WHEEL_UP)
                *buttons |= 1u << (target - PAD_MOUSE_LEFT);
            else if (target < PAD_MOUSE_MOVE_UP)
                *wheels |= 1u << (target - PAD_WHEEL_UP);
        }
    }
    return (WindowingSwitchPad){.right_x = (int16_t)(motion[3] - motion[2]),
                                .right_y = (int16_t)(motion[0] - motion[1])};
}
