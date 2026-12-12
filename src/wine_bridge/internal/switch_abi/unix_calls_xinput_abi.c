#include "unix_call_abi_internal.h"

#include <math.h>

#include "xinput.h"

#include "windowing.h"
#include "display_settings_abi.h"

extern int wine_nx_gyro_aim(float *vx, float *vy);

typedef struct XInputStateArguments {
    DWORD index;
    DWORD connected;
    XINPUT_STATE state;
} XInputStateArguments;

typedef struct XInputVibrationArguments {
    DWORD index;
    DWORD connected;
    XINPUT_VIBRATION vibration;
} XInputVibrationArguments;

_Static_assert(sizeof(XInputStateArguments) == 24 && offsetof(XInputStateArguments, state) == 8,
               "Native and WoW64 XInput state");
_Static_assert(sizeof(XInputVibrationArguments) == 12, "Native and WoW64 XInput vibration");

static RuntimeStatus read_gamepad(DWORD index, WindowingGamepad *gamepad)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    if (!runtime)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    if (index == 0) {
        RuntimeStatus status = windowing_poll_switch_pad(runtime);
        if (status != RUNTIME_STATUS_OK)
            return status;
        wine_bridge_display_settings_poll(runtime);
    }
    return windowing_get_gamepad(runtime, index, gamepad);
}

static void apply_gyro_right_stick(XINPUT_GAMEPAD *gamepad)
{
    static const float gyro_stick_gain = 65535.0f;
    static const float gyro_stick_min = 4600.0f;
    static const float gyro_stick_min_soft = 0.025f;
    static const float stick_max = 32767.0f;
    float vx = 0.0f;
    float vy = 0.0f;
    if (!wine_nx_gyro_aim(&vx, &vy))
        return;
    float gx = vx * gyro_stick_gain;
    float gy = -vy * gyro_stick_gain;
    float gmag = sqrtf(gx * gx + gy * gy);
    float vmag = sqrtf(vx * vx + vy * vy);
    float smag = sqrtf((float)gamepad->sThumbRX * (float)gamepad->sThumbRX +
                       (float)gamepad->sThumbRY * (float)gamepad->sThumbRY);
    if (gmag > 0.0f) {
        float t = vmag < gyro_stick_min_soft ? vmag / gyro_stick_min_soft : 1.0f;
        float stick_fade = smag < gyro_stick_min ? 1.0f - smag / gyro_stick_min : 0.0f;
        float boost = gyro_stick_min * t * stick_fade;
        float out_mag = boost + gmag * (stick_max - boost) / stick_max;
        float scale = out_mag / gmag;
        gx *= scale;
        gy *= scale;
    }
    int rx = (int)gamepad->sThumbRX + (int)gx;
    int ry = (int)gamepad->sThumbRY + (int)gy;
    if (rx > 32767)
        rx = 32767;
    else if (rx < -32767)
        rx = -32767;
    if (ry > 32767)
        ry = 32767;
    else if (ry < -32767)
        ry = -32767;
    gamepad->sThumbRX = (SHORT)rx;
    gamepad->sThumbRY = (SHORT)ry;
}

static NTSTATUS xinput_get_state(void *arguments)
{
    XInputStateArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->connected = FALSE;
    WindowingGamepad gamepad;
    RuntimeStatus status = read_gamepad(request->index, &gamepad);
    if (status == RUNTIME_STATUS_OK && gamepad.connected) {
        request->connected = TRUE;
        request->state = (XINPUT_STATE){
            .dwPacketNumber = gamepad.packet,
            .Gamepad = { gamepad.buttons, gamepad.left_trigger, gamepad.right_trigger,
                         gamepad.left_x, gamepad.left_y, gamepad.right_x, gamepad.right_y }
        };
        apply_gyro_right_stick(&request->state.Gamepad);
    }
    return (NTSTATUS)wine_bridge_runtime_to_ntstatus(status);
}

static NTSTATUS xinput_set_state(void *arguments)
{
    XInputVibrationArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    WindowingGamepad gamepad;
    RuntimeStatus status = read_gamepad(request->index, &gamepad);
    request->connected = status == RUNTIME_STATUS_OK && gamepad.connected;
    return (NTSTATUS)wine_bridge_runtime_to_ntstatus(status);
}

const unixlib_entry_t wine_nx_xinput_unix_funcs[] = { xinput_get_state, xinput_set_state };
const unixlib_entry_t wine_nx_xinput_wow64_unix_funcs[] = { xinput_get_state, xinput_set_state };
const unsigned int wine_nx_xinput_unix_count = ENTRY_COUNT(wine_nx_xinput_unix_funcs);
const unsigned int wine_nx_xinput_wow64_unix_count = ENTRY_COUNT(wine_nx_xinput_wow64_unix_funcs);
