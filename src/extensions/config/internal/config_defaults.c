#include "config.h"

#include <string.h>

enum {
    DEFAULT_DISPLAY_WIDTH = 1280,
    DEFAULT_DISPLAY_HEIGHT = 720,
    DEFAULT_STICK_DEADZONE_PERCENT = 15
};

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
    out_config->input.mode = CARAFE_CONFIG_INPUT_CONTROLLER;
    out_config->input.left_deadzone_percent = DEFAULT_STICK_DEADZONE_PERCENT;
    out_config->input.right_deadzone_percent = DEFAULT_STICK_DEADZONE_PERCENT;
    out_config->audio.volume_percent = CARAFE_CONFIG_MAX_PERCENT;
    out_config->logging.level = CARAFE_CONFIG_LOG_INFO;
    out_config->logging.budget_bytes = CARAFE_CONFIG_MAX_LOG_BUDGET_BYTES;
    return RUNTIME_STATUS_OK;
}
