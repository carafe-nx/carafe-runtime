#include "config_values.h"

#include <string.h>

enum {
    DEFAULT_DISPLAY_WIDTH = 1280,
    DEFAULT_DISPLAY_HEIGHT = 720,
    DEFAULT_STICK_DEADZONE_PERCENT = 5,
    DEFAULT_FSR_SHARPNESS_PERCENT = 40,
    DEFAULT_GYRO_JOYCON = 2,
    DEFAULT_GYRO_SENSITIVITY_PERCENT = 100
};

const uint32_t carafe_config_frame_limits[] = {0, 30, 40, 45, 60, 75, 90, 120};
const size_t carafe_config_frame_limit_count =
    sizeof(carafe_config_frame_limits) / sizeof(carafe_config_frame_limits[0]);

const char *const config_button_names[CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS] = {
    "A", "B", "X", "Y", "L", "R", "ZL", "ZR", "PLUS", "MINUS", "STICKL", "STICKR",
    "UP", "DOWN", "LEFT", "RIGHT", "LUP", "LDOWN", "LLEFT", "LRIGHT", "RUP", "RDOWN", "RLEFT", "RRIGHT"
};

static void default_input_bindings(CarafeConfigInput *input)
{
    static const uint16_t keyboard_codes[CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS] = {
        0x100, 0x101, 0x20, 0x46, 0x09, 0x10, 0x28, 0x26, 0x1b, 0x09, 0x11, 0x12,
        0x31, 0x32, 0x33, 0x34, 0x57, 0x53, 0x41, 0x44, 0x109, 0x10a, 0x10b, 0x10c
    };
    static const uint16_t pad_codes[CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS] = {
        2, 1, 4, 3, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24
    };
    input->keyboard_binding_count = CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS;
    input->pad_binding_count = CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS;
    for (size_t index = 0; index < CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS; ++index) {
        CarafeConfigControllerBinding *keyboard = &input->keyboard_mapping[index];
        CarafeConfigControllerBinding *pad = &input->pad_mapping[index];
        strcpy(keyboard->source, config_button_names[index]);
        strcpy(pad->source, config_button_names[index]);
        keyboard->code_count = pad->code_count = 1;
        keyboard->codes[0] = keyboard_codes[index];
        pad->codes[0] = pad_codes[index];
    }
}

RuntimeStatus config_defaults(CarafeConfig *out_config)
{
    if (out_config == NULL) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }

    memset(out_config, 0, sizeof(*out_config));
    out_config->graphics.width = DEFAULT_DISPLAY_WIDTH;
    out_config->graphics.height = DEFAULT_DISPLAY_HEIGHT;
    out_config->graphics.vsync = true;
    out_config->graphics.renderer = CARAFE_CONFIG_RENDERER_AUTO;
    out_config->graphics.upscaling = CARAFE_CONFIG_UPSCALING_FSR;
    out_config->graphics.sharpness_percent = DEFAULT_FSR_SHARPNESS_PERCENT;
    out_config->graphics.lsfg_performance = true;
    out_config->graphics.lsfg_flow = CARAFE_CONFIG_FLOW_QUARTER;
    out_config->input.mode = CARAFE_CONFIG_INPUT_CONTROLLER;
    out_config->input.keyboard_auto = true;
    out_config->input.left_deadzone_percent = DEFAULT_STICK_DEADZONE_PERCENT;
    out_config->input.right_deadzone_percent = DEFAULT_STICK_DEADZONE_PERCENT;
    out_config->input.gyro_mode = 0;
    out_config->input.gyro_button = 0;
    out_config->input.gyro_detached = false;
    out_config->input.gyro_joycon = DEFAULT_GYRO_JOYCON;
    out_config->input.gyro_sensitivity = DEFAULT_GYRO_SENSITIVITY_PERCENT;
    out_config->input.pointer_visible = 0;
    default_input_bindings(&out_config->input);
#ifdef __SWITCH__
    strcpy(out_config->save_path, "save:/");
#endif
    out_config->audio.volume_percent = CARAFE_CONFIG_MAX_PERCENT;
    out_config->logging.level = CARAFE_CONFIG_LOG_INFO;
    out_config->logging.budget_bytes = CARAFE_CONFIG_MAX_LOG_BUDGET_BYTES;
    return RUNTIME_STATUS_OK;
}

const char *config_option(const CarafeConfig *config, const char *name)
{
    if (!config || !name || config->option_count > CARAFE_CONFIG_MAX_OPTIONS)
        return NULL;
    for (size_t index = 0; index < config->option_count; ++index) {
        if (strcmp(config->options[index].name, name) == 0)
            return config->options[index].value;
    }
    return NULL;
}

const char *config_hud_expression(CarafeConfigHud mode)
{
    static const char *const expressions[] = {
        "0", "fps", "api,fps,frametimes", "version,api,devinfo,fps,memory,frametimes,compiler"
    };
    return (unsigned)mode < CARAFE_CONFIG_HUD_COUNT ? expressions[mode] : NULL;
}
