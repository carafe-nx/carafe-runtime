#include "unix_call_abi_internal.h"

#include "xinput.h"

#include "windowing.h"
#include "display_settings_abi.h"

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
