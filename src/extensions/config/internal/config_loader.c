#include "config_values.h"

#ifdef __SWITCH__
#include "file_system.h"
#endif
#include "json_parser.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef RuntimeStatus (*ConfigFieldReader)(JsonParser *parser, void *destination);

typedef enum ConfigFieldKind {
    CONFIG_FIELD_STRING,
    CONFIG_FIELD_BOOLEAN,
    CONFIG_FIELD_INTEGER,
    CONFIG_FIELD_CUSTOM
} ConfigFieldKind;

typedef struct ConfigField {
    const char *name;
    void *destination;
    ConfigFieldKind kind;
    union {
        size_t string_capacity;
        struct {
            uint32_t minimum;
            uint32_t maximum;
        } integer;
        ConfigFieldReader read_custom;
    } options;
    bool seen;
} ConfigField;

typedef struct ConfigChoice {
    const char *name;
    uint32_t value;
} ConfigChoice;

static RuntimeStatus read_member_name(JsonParser *parser, char *name)
{
    RuntimeStatus status = json_read_string(parser, name, CARAFE_CONFIG_NAME_CAPACITY);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (name[0] == '\0' || !json_take(parser, ':')) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus read_field_value(JsonParser *parser, const ConfigField *field)
{
    switch (field->kind) {
        case CONFIG_FIELD_STRING:
            return json_read_string(parser, field->destination, field->options.string_capacity);
        case CONFIG_FIELD_BOOLEAN:
            return json_read_boolean(parser, field->destination);
        case CONFIG_FIELD_INTEGER:
            return json_read_bounded_integer(parser, field->options.integer.minimum,
                                             field->options.integer.maximum, field->destination);
        case CONFIG_FIELD_CUSTOM:
            return field->options.read_custom(parser, field->destination);
    }
    return RUNTIME_STATUS_INTERNAL_ERROR;
}

static RuntimeStatus read_object_member(JsonParser *parser, ConfigField *fields)
{
    JsonParser start = *parser;
    char name[CARAFE_CONFIG_NAME_CAPACITY];
    RuntimeStatus status = read_member_name(parser, name);
    if (status == RUNTIME_STATUS_LIMIT_REACHED) {
        *parser = start;
        if (json_read_string(parser, NULL, 0) != RUNTIME_STATUS_OK || !json_take(parser, ':'))
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        return json_skip_value(parser);
    }
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    for (ConfigField *field = fields; field->name != NULL; ++field) {
        if (strcmp(name, field->name) != 0) {
            continue;
        }
        if (field->seen) {
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
        field->seen = true;
        return read_field_value(parser, field);
    }
    return json_skip_value(parser);
}

static RuntimeStatus read_object(JsonParser *parser, ConfigField *fields)
{
    if (!json_take(parser, '{')) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    for (uint32_t count = 0;; ++count) {
        bool has_member;
        RuntimeStatus status = json_next_entry(parser, '}', count, &has_member);
        if (status != RUNTIME_STATUS_OK || !has_member) {
            return status;
        }
        status = read_object_member(parser, fields);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
    }
}

static RuntimeStatus read_choice(JsonParser *parser, const ConfigChoice *choices, uint32_t *output)
{
    char name[CARAFE_CONFIG_NAME_CAPACITY];
    RuntimeStatus status = json_read_string(parser, name, sizeof(name));
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    for (const ConfigChoice *choice = choices; choice->name != NULL; ++choice) {
        if (strcmp(name, choice->name) == 0) {
            *output = choice->value;
            return RUNTIME_STATUS_OK;
        }
    }
    return RUNTIME_STATUS_INVALID_ARGUMENT;
}

static RuntimeStatus read_renderer(JsonParser *parser, void *destination)
{
    static const ConfigChoice choices[] = {
        { "auto", CARAFE_CONFIG_RENDERER_AUTO },
        { "wined3d", CARAFE_CONFIG_RENDERER_WINED3D },
        { "dxvk", CARAFE_CONFIG_RENDERER_DXVK },
        { "dxvk_vkd3d", CARAFE_CONFIG_RENDERER_DXVK_VKD3D },
        { 0 }
    };
    uint32_t value;
    RuntimeStatus status = read_choice(parser, choices, &value);
    if (status == RUNTIME_STATUS_OK) {
        *(CarafeConfigRenderer *)destination = (CarafeConfigRenderer)value;
    }
    return status;
}

static RuntimeStatus read_frame_limit(JsonParser *parser, void *destination)
{
    uint16_t rate;
    RuntimeStatus status = json_read_uint16(parser, &rate);
    if (status != RUNTIME_STATUS_OK)
        return status;
    for (size_t index = 0; index < carafe_config_frame_limit_count; ++index) {
        if (rate == carafe_config_frame_limits[index]) {
            *(uint32_t *)destination = rate;
            return RUNTIME_STATUS_OK;
        }
    }
    return RUNTIME_STATUS_INVALID_ARGUMENT;
}

static RuntimeStatus read_upscaling(JsonParser *parser, void *destination)
{
    static const ConfigChoice choices[] = {
        {"off", CARAFE_CONFIG_UPSCALING_OFF}, {"fsr", CARAFE_CONFIG_UPSCALING_FSR},
        {"integer", CARAFE_CONFIG_UPSCALING_INTEGER}, {0}
    };
    uint32_t value;
    RuntimeStatus status = read_choice(parser, choices, &value);
    if (status == RUNTIME_STATUS_OK)
        *(CarafeConfigUpscaling *)destination = (CarafeConfigUpscaling)value;
    return status;
}

static RuntimeStatus read_fsr(JsonParser *parser, void *destination)
{
    bool enabled;
    RuntimeStatus status = json_read_boolean(parser, &enabled);
    if (status == RUNTIME_STATUS_OK)
        *(CarafeConfigUpscaling *)destination = enabled ? CARAFE_CONFIG_UPSCALING_FSR : CARAFE_CONFIG_UPSCALING_OFF;
    return status;
}

static RuntimeStatus read_sharpness(JsonParser *parser, void *destination)
{
    enum { SHARPNESS_STEP = 20 };
    uint16_t value;
    RuntimeStatus status = json_read_uint16(parser, &value);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (value > CARAFE_CONFIG_MAX_PERCENT || value % SHARPNESS_STEP)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *(uint32_t *)destination = value;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus read_hud(JsonParser *parser, void *destination)
{
    static const ConfigChoice choices[] = {
        {"off", CARAFE_CONFIG_HUD_OFF}, {"fps", CARAFE_CONFIG_HUD_FPS},
        {"compact", CARAFE_CONFIG_HUD_COMPACT}, {"full", CARAFE_CONFIG_HUD_FULL}, {0}
    };
    uint32_t value;
    RuntimeStatus status = read_choice(parser, choices, &value);
    if (status == RUNTIME_STATUS_OK)
        *(CarafeConfigHud *)destination = (CarafeConfigHud)value;
    return status;
}

static RuntimeStatus read_flow(JsonParser *parser, void *destination)
{
    static const ConfigChoice choices[] = {
        {"eighth", CARAFE_CONFIG_FLOW_EIGHTH}, {"quarter", CARAFE_CONFIG_FLOW_QUARTER},
        {"half", CARAFE_CONFIG_FLOW_HALF}, {0}
    };
    uint32_t value;
    RuntimeStatus status = read_choice(parser, choices, &value);
    if (status == RUNTIME_STATUS_OK)
        *(CarafeConfigFlow *)destination = (CarafeConfigFlow)value;
    return status;
}

#define CONFIG_GRAPHICS_SETTINGS(graphics) \
    {"frameLimit", &(graphics)->frame_rate_limit, CONFIG_FIELD_CUSTOM, {.read_custom = read_frame_limit}, false}, \
    {"vsync", &(graphics)->vsync, CONFIG_FIELD_BOOLEAN, {0}, false}, \
    {"fsr", &(graphics)->upscaling, CONFIG_FIELD_CUSTOM, {.read_custom = read_fsr}, false}, \
    {"upscaling", &(graphics)->upscaling, CONFIG_FIELD_CUSTOM, {.read_custom = read_upscaling}, false}, \
    {"sharpness", &(graphics)->sharpness_percent, CONFIG_FIELD_CUSTOM, {.read_custom = read_sharpness}, false}, \
    {"hud", &(graphics)->hud, CONFIG_FIELD_CUSTOM, {.read_custom = read_hud}, false}, \
    {"lsfg", &(graphics)->lsfg, CONFIG_FIELD_BOOLEAN, {0}, false}, \
    {"lsfgPerformance", &(graphics)->lsfg_performance, CONFIG_FIELD_BOOLEAN, {0}, false}, \
    {"lsfgFlow", &(graphics)->lsfg_flow, CONFIG_FIELD_CUSTOM, {.read_custom = read_flow}, false}

static RuntimeStatus read_graphics(JsonParser *parser, void *destination)
{
    CarafeConfigGraphics *graphics = destination;
    ConfigField fields[] = {
        { "width", &graphics->width, CONFIG_FIELD_INTEGER,
          { .integer = { CARAFE_CONFIG_MIN_WIDTH, CARAFE_CONFIG_MAX_WIDTH } }, false },
        { "height", &graphics->height, CONFIG_FIELD_INTEGER,
          { .integer = { CARAFE_CONFIG_MIN_HEIGHT, CARAFE_CONFIG_MAX_HEIGHT } }, false },
        { "frame_rate_limit", &graphics->frame_rate_limit, CONFIG_FIELD_INTEGER,
          { .integer = { 0, CARAFE_CONFIG_MAX_FRAME_RATE } }, false },
        CONFIG_GRAPHICS_SETTINGS(graphics),
        { "renderer", &graphics->renderer, CONFIG_FIELD_CUSTOM, { .read_custom = read_renderer }, false },
        { 0 }
    };
    return read_object(parser, fields);
}

static RuntimeStatus read_input_mode(JsonParser *parser, void *destination)
{
    static const ConfigChoice choices[] = {
        { "controller", CARAFE_CONFIG_INPUT_CONTROLLER },
        { "keyboard_mouse", CARAFE_CONFIG_INPUT_KEYBOARD_MOUSE },
        { "keyboardMouse", CARAFE_CONFIG_INPUT_KEYBOARD_MOUSE },
        { 0 }
    };
    uint32_t value;
    RuntimeStatus status = read_choice(parser, choices, &value);
    if (status == RUNTIME_STATUS_OK) {
        *(CarafeConfigInputMode *)destination = (CarafeConfigInputMode)value;
    }
    return status;
}

static RuntimeStatus read_chord(JsonParser *parser, CarafeConfigControllerBinding *binding)
{
    if (!json_take(parser, '[')) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    for (;;) {
        bool has_code;
        RuntimeStatus status = json_next_entry(parser, ']', binding->code_count, &has_code);
        if (status != RUNTIME_STATUS_OK || !has_code) {
            return status;
        }
        if (binding->code_count == CARAFE_CONFIG_MAX_CHORD_CODES) {
            return RUNTIME_STATUS_LIMIT_REACHED;
        }
        status = json_read_uint16(parser, &binding->codes[binding->code_count]);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
        ++binding->code_count;
    }
}

static RuntimeStatus read_binding(JsonParser *parser, CarafeConfigInput *input)
{
    CarafeConfigControllerBinding *binding = &input->controller_mapping[input->controller_binding_count];
    *binding = (CarafeConfigControllerBinding){0};
    RuntimeStatus status = read_member_name(parser, binding->source);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    for (uint32_t index = 0; index < input->controller_binding_count; ++index) {
        if (strcmp(input->controller_mapping[index].source, binding->source) == 0) {
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
    }
    return read_chord(parser, binding);
}

static RuntimeStatus read_controller_mapping(JsonParser *parser, void *destination)
{
    CarafeConfigInput *input = destination;
    if (!json_take(parser, '{')) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    input->controller_binding_count = 0;
    for (;;) {
        bool has_binding;
        RuntimeStatus status = json_next_entry(parser, '}', input->controller_binding_count, &has_binding);
        if (status != RUNTIME_STATUS_OK || !has_binding) {
            return status;
        }
        if (input->controller_binding_count == CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS) {
            return RUNTIME_STATUS_LIMIT_REACHED;
        }
        status = read_binding(parser, input);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
        ++input->controller_binding_count;
    }
}

static RuntimeStatus read_binding_codes(JsonParser *parser, void *destination)
{
    return read_chord(parser, destination);
}

static RuntimeStatus validate_layout_binding(const CarafeConfigControllerBinding *bindings, uint32_t count,
                                             uint16_t max_code)
{
    const CarafeConfigControllerBinding *binding = &bindings[count];
    size_t button = 0;
    while (button < CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS &&
           strcmp(binding->source, config_button_names[button]) != 0)
        ++button;
    if (button == CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    for (uint32_t previous = 0; previous < count; ++previous) {
        if (strcmp(bindings[previous].source, binding->source) == 0)
            return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    for (uint32_t index = 0; index < binding->code_count; ++index) {
        uint16_t code = binding->codes[index];
        if (!code || code > max_code)
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        for (uint32_t previous = 0; previous < index; ++previous) {
            if (binding->codes[previous] == code)
                return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus read_layout(JsonParser *parser, CarafeConfigControllerBinding *bindings,
                                 uint32_t *count, uint16_t max_code)
{
    if (!json_take(parser, '['))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *count = 0;
    memset(bindings, 0, sizeof(*bindings) * CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS);
    for (;;) {
        bool more;
        RuntimeStatus status = json_next_entry(parser, ']', *count, &more);
        if (status != RUNTIME_STATUS_OK || !more)
            return status;
        if (*count == CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS)
            return RUNTIME_STATUS_LIMIT_REACHED;
        CarafeConfigControllerBinding *binding = &bindings[*count];
        ConfigField fields[] = {
            {"button", binding->source, CONFIG_FIELD_STRING, {.string_capacity = sizeof(binding->source)}, false},
            {"codes", binding, CONFIG_FIELD_CUSTOM, {.read_custom = read_binding_codes}, false}, {0}
        };
        status = read_object(parser, fields);
        if (status != RUNTIME_STATUS_OK)
            return status;
        if (!fields[0].seen || !fields[1].seen)
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        status = validate_layout_binding(bindings, *count, max_code);
        if (status != RUNTIME_STATUS_OK)
            return status;
        ++*count;
    }
}

static RuntimeStatus read_keyboard_layout(JsonParser *parser, void *destination)
{
    enum { LAST_KEYBOARD_MOUSE_CODE = 0x10c };
    CarafeConfigInput *input = destination;
    return read_layout(parser, input->keyboard_mapping, &input->keyboard_binding_count, LAST_KEYBOARD_MOUSE_CODE);
}

static RuntimeStatus read_pad_layout(JsonParser *parser, void *destination)
{
    CarafeConfigInput *input = destination;
    return read_layout(parser, input->pad_mapping, &input->pad_binding_count, CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS);
}

static RuntimeStatus read_unique_map_name(JsonParser *parser, char names[][CARAFE_CONFIG_NAME_CAPACITY],
                                           uint32_t count, uint32_t capacity)
{
    if (count == capacity)
        return RUNTIME_STATUS_LIMIT_REACHED;
    RuntimeStatus status = read_member_name(parser, names[count]);
    if (status != RUNTIME_STATUS_OK)
        return status;
    for (uint32_t index = 0; index < count; ++index) {
        if (strcmp(names[index], names[count]) == 0)
            return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus update_binding(JsonParser *parser, CarafeConfigControllerBinding *bindings,
                                     uint32_t *count, const char *name, uint16_t max_code)
{
    uint32_t index = 0;
    while (index < *count && strcmp(bindings[index].source, name) != 0)
        ++index;
    if (json_take_null(parser)) {
        if (index < *count) {
            --*count;
            memmove(&bindings[index], &bindings[index + 1], (*count - index) * sizeof(bindings[0]));
        }
        return RUNTIME_STATUS_OK;
    }
    CarafeConfigControllerBinding candidate = {0};
    strcpy(candidate.source, name);
    RuntimeStatus status = read_chord(parser, &candidate);
    if (status == RUNTIME_STATUS_OK && max_code)
        status = validate_layout_binding(&candidate, 0, max_code);
    if (status == RUNTIME_STATUS_OK) {
        if (index == CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS)
            return RUNTIME_STATUS_LIMIT_REACHED;
        if (index == *count)
            ++*count;
        bindings[index] = candidate;
    }
    return status;
}

static RuntimeStatus read_binding_delta(JsonParser *parser, CarafeConfigControllerBinding *bindings,
                                         uint32_t *count, uint16_t max_code)
{
    if (!json_take(parser, '{'))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    char names[2 * CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS][CARAFE_CONFIG_NAME_CAPACITY];
    for (uint32_t entry = 0;; ++entry) {
        bool more;
        RuntimeStatus status = json_next_entry(parser, '}', entry, &more);
        if (status != RUNTIME_STATUS_OK || !more)
            return status;
        status = read_unique_map_name(parser, names, entry, 2 * CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS);
        if (status == RUNTIME_STATUS_OK)
            status = update_binding(parser, bindings, count, names[entry], max_code);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
}

static RuntimeStatus read_controller_delta(JsonParser *parser, void *destination)
{
    CarafeConfigInput *input = destination;
    return read_binding_delta(parser, input->controller_mapping, &input->controller_binding_count, 0);
}

static RuntimeStatus read_keyboard_delta(JsonParser *parser, void *destination)
{
    enum { LAST_KEYBOARD_MOUSE_CODE = 0x10c };
    CarafeConfigInput *input = destination;
    return read_binding_delta(parser, input->keyboard_mapping, &input->keyboard_binding_count, LAST_KEYBOARD_MOUSE_CODE);
}

static RuntimeStatus read_pad_delta(JsonParser *parser, void *destination)
{
    CarafeConfigInput *input = destination;
    return read_binding_delta(parser, input->pad_mapping, &input->pad_binding_count,
                              CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS);
}

static RuntimeStatus read_deadzone(JsonParser *parser, void *destination)
{
    enum { MAX_SWITCH_STICK_DEADZONE = 25 };
    uint16_t value;
    RuntimeStatus status = json_read_uint16(parser, &value);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (value > MAX_SWITCH_STICK_DEADZONE)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *(uint32_t *)destination = value;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus read_input(JsonParser *parser, void *destination)
{
    CarafeConfigInput *input = destination;
    ConfigField fields[] = {
        { "profile", input->profile, CONFIG_FIELD_STRING, { .string_capacity = sizeof(input->profile) }, false },
        { "mode", &input->mode, CONFIG_FIELD_CUSTOM, { .read_custom = read_input_mode }, false },
        { "left_deadzone_percent", &input->left_deadzone_percent, CONFIG_FIELD_INTEGER,
          { .integer = { 0, CARAFE_CONFIG_MAX_PERCENT } }, false },
        { "right_deadzone_percent", &input->right_deadzone_percent, CONFIG_FIELD_INTEGER,
          { .integer = { 0, CARAFE_CONFIG_MAX_PERCENT } }, false },
        { "controller_mapping", input, CONFIG_FIELD_CUSTOM, { .read_custom = read_controller_mapping }, false },
        { "leftDeadzone", &input->left_deadzone_percent, CONFIG_FIELD_CUSTOM, { .read_custom = read_deadzone }, false },
        { "rightDeadzone", &input->right_deadzone_percent, CONFIG_FIELD_CUSTOM, { .read_custom = read_deadzone }, false },
        { "keyboardAuto", &input->keyboard_auto, CONFIG_FIELD_BOOLEAN, {0}, false },
        { "keys", input, CONFIG_FIELD_CUSTOM, { .read_custom = read_keyboard_layout }, false },
        { "pad", input, CONFIG_FIELD_CUSTOM, { .read_custom = read_pad_layout }, false },
        { "controller_overrides", input, CONFIG_FIELD_CUSTOM, {.read_custom = read_controller_delta}, false },
        { "key_overrides", input, CONFIG_FIELD_CUSTOM, {.read_custom = read_keyboard_delta}, false },
        { "pad_overrides", input, CONFIG_FIELD_CUSTOM, {.read_custom = read_pad_delta}, false },
        { 0 }
    };
    return read_object(parser, fields);
}

static RuntimeStatus read_audio(JsonParser *parser, void *destination)
{
    CarafeConfigAudio *audio = destination;
    ConfigField fields[] = {
        { "volume_percent", &audio->volume_percent, CONFIG_FIELD_INTEGER,
          { .integer = { 0, CARAFE_CONFIG_MAX_PERCENT } }, false },
        { "latency_ms", &audio->latency_ms, CONFIG_FIELD_INTEGER,
          { .integer = { 0, CARAFE_CONFIG_MAX_AUDIO_LATENCY_MS } }, false },
        { 0 }
    };
    return read_object(parser, fields);
}

static RuntimeStatus read_log_level(JsonParser *parser, void *destination)
{
    static const ConfigChoice choices[] = {
        { "off", CARAFE_CONFIG_LOG_OFF },
        { "error", CARAFE_CONFIG_LOG_ERROR },
        { "warn", CARAFE_CONFIG_LOG_WARN },
        { "info", CARAFE_CONFIG_LOG_INFO },
        { "debug", CARAFE_CONFIG_LOG_DEBUG },
        { "trace", CARAFE_CONFIG_LOG_TRACE },
        { 0 }
    };
    uint32_t value;
    RuntimeStatus status = read_choice(parser, choices, &value);
    if (status == RUNTIME_STATUS_OK) {
        *(CarafeConfigLogLevel *)destination = (CarafeConfigLogLevel)value;
    }
    return status;
}

static RuntimeStatus read_logging(JsonParser *parser, void *destination)
{
    CarafeConfigLogging *logging = destination;
    ConfigField fields[] = {
        { "level", &logging->level, CONFIG_FIELD_CUSTOM, { .read_custom = read_log_level }, false },
        { "budget_bytes", &logging->budget_bytes, CONFIG_FIELD_INTEGER,
          { .integer = { 0, CARAFE_CONFIG_MAX_LOG_BUDGET_BYTES } }, false },
        { 0 }
    };
    return read_object(parser, fields);
}

static RuntimeStatus read_arguments(JsonParser *parser, void *destination)
{
    CarafeConfig *config = destination;
    if (!json_take(parser, '[')) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    config->argument_count = 0;
    memset(config->arguments, 0, sizeof(config->arguments));
    for (;;) {
        bool has_argument;
        RuntimeStatus status = json_next_entry(parser, ']', config->argument_count, &has_argument);
        if (status != RUNTIME_STATUS_OK || !has_argument) {
            return status;
        }
        if (config->argument_count == CARAFE_CONFIG_MAX_ARGUMENTS) {
            return RUNTIME_STATUS_LIMIT_REACHED;
        }
        status = json_read_string(parser, config->arguments[config->argument_count], CARAFE_CONFIG_ARGUMENT_CAPACITY);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
        ++config->argument_count;
    }
}

static RuntimeStatus read_environment_override(JsonParser *parser, CarafeConfig *config)
{
    CarafeConfigEnvironmentOverride *environment = &config->environment[config->environment_count];
    RuntimeStatus status = read_member_name(parser, environment->name);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (strchr(environment->name, '=') != NULL) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    for (uint32_t index = 0; index < config->environment_count; ++index) {
        if (strcmp(config->environment[index].name, environment->name) == 0) {
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
    }
    return json_read_string(parser, environment->value, sizeof(environment->value));
}

static RuntimeStatus read_environment(JsonParser *parser, void *destination)
{
    CarafeConfig *config = destination;
    if (!json_take(parser, '{')) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    config->environment_count = 0;
    memset(config->environment, 0, sizeof(config->environment));
    for (;;) {
        bool has_override;
        RuntimeStatus status = json_next_entry(parser, '}', config->environment_count, &has_override);
        if (status != RUNTIME_STATUS_OK || !has_override) {
            return status;
        }
        if (config->environment_count == CARAFE_CONFIG_MAX_ENVIRONMENT_OVERRIDES) {
            return RUNTIME_STATUS_LIMIT_REACHED;
        }
        status = read_environment_override(parser, config);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
        ++config->environment_count;
    }
}

static RuntimeStatus update_environment(JsonParser *parser, CarafeConfig *config, const char *name)
{
    if (strchr(name, '='))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    uint32_t index = 0;
    while (index < config->environment_count && strcmp(config->environment[index].name, name) != 0)
        ++index;
    if (json_take_null(parser)) {
        if (index < config->environment_count) {
            --config->environment_count;
            memmove(&config->environment[index], &config->environment[index + 1],
                    (config->environment_count - index) * sizeof(config->environment[0]));
        }
        return RUNTIME_STATUS_OK;
    }
    if (index == CARAFE_CONFIG_MAX_ENVIRONMENT_OVERRIDES)
        return RUNTIME_STATUS_LIMIT_REACHED;
    CarafeConfigEnvironmentOverride *entry = &config->environment[index];
    RuntimeStatus status = json_read_string(parser, entry->value, sizeof(entry->value));
    if (status == RUNTIME_STATUS_OK && index == config->environment_count) {
        strcpy(entry->name, name);
        ++config->environment_count;
    }
    return status;
}

static RuntimeStatus read_environment_delta(JsonParser *parser, void *destination)
{
    if (!json_take(parser, '{'))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    char names[2 * CARAFE_CONFIG_MAX_ENVIRONMENT_OVERRIDES][CARAFE_CONFIG_NAME_CAPACITY];
    for (uint32_t count = 0;; ++count) {
        bool more;
        RuntimeStatus status = json_next_entry(parser, '}', count, &more);
        if (status != RUNTIME_STATUS_OK || !more)
            return status;
        status = read_unique_map_name(parser, names, count, 2 * CARAFE_CONFIG_MAX_ENVIRONMENT_OVERRIDES);
        if (status == RUNTIME_STATUS_OK)
            status = update_environment(parser, destination, names[count]);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
}

static RuntimeStatus read_options(JsonParser *parser, void *destination)
{
    CarafeConfig *config = destination;
    if (!json_take(parser, '{'))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    bool seen[CARAFE_CONFIG_MAX_OPTIONS] = {false};
    const CarafeConfigOptionSpec *catalog = config_option_catalog(NULL);
    for (uint32_t count = 0;; ++count) {
        bool more;
        RuntimeStatus status = json_next_entry(parser, '}', count, &more);
        if (status != RUNTIME_STATUS_OK || !more)
            return status;
        CarafeConfigOption option = {0};
        status = read_member_name(parser, option.name);
        if (status != RUNTIME_STATUS_OK)
            return status;
        bool remove = json_take_null(parser);
        if (!remove) {
            status = json_read_string(parser, option.value, sizeof(option.value));
            if (status != RUNTIME_STATUS_OK)
                return status;
        }
        const CarafeConfigOptionSpec *specification = config_find_option_spec(option.name);
        if (!specification) {
            if (config_backend_option_valid(option.name, remove ? NULL : option.value)) {
                status = config_set_option(config, option.name, remove ? NULL : option.value);
                if (status != RUNTIME_STATUS_OK)
                    return status;
            }
            continue;
        }
        size_t index = (size_t)(specification - catalog);
        if (seen[index])
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        seen[index] = true;
        if (remove || config_option_value_valid(specification, option.value)) {
            status = config_set_option(config, option.name, remove ? NULL : option.value);
            if (status != RUNTIME_STATUS_OK)
                return status;
        }
    }
}

static RuntimeStatus read_language(JsonParser *parser, void *destination)
{
    static const char *const languages[] = {
        "", "auto", "en", "en-US", "en-GB", "ru", "ru-RU", "zh-Hans", "zh-CN", "ja", "ja-JP", "ko",
        "ko-KR", "zh-Hant", "zh-TW", "fr", "fr-FR", "fr-CA", "de", "de-DE", "it", "it-IT", "es",
        "es-ES", "es-419", "es-MX", "nl", "nl-NL", "pt", "pt-PT", "pt-BR"
    };
    char *language = destination;
    RuntimeStatus status = json_read_string(parser, language, CARAFE_CONFIG_NAME_CAPACITY);
    if (status != RUNTIME_STATUS_OK)
        return status;
    for (size_t index = 0; index < sizeof(languages) / sizeof(languages[0]); ++index) {
        if (strcmp(language, languages[index]) == 0)
            return RUNTIME_STATUS_OK;
    }
    return RUNTIME_STATUS_INVALID_ARGUMENT;
}

static RuntimeStatus read_windows(JsonParser *parser, void *destination)
{
    static const ConfigChoice choices[] = {
        {"auto", CARAFE_CONFIG_WINDOW_AUTO}, {"framebuffer", CARAFE_CONFIG_WINDOW_FRAMEBUFFER},
        {"compositor", CARAFE_CONFIG_WINDOW_COMPOSITOR}, {0}
    };
    uint32_t value;
    RuntimeStatus status = read_choice(parser, choices, &value);
    if (status == RUNTIME_STATUS_OK)
        *(CarafeConfigWindowOutput *)destination = (CarafeConfigWindowOutput)value;
    return status;
}

static RuntimeStatus read_system(JsonParser *parser, void *destination)
{
    CarafeConfig *config = destination;
    ConfigField fields[] = {
        {"windows", &config->window_output, CONFIG_FIELD_CUSTOM, {.read_custom = read_windows}, false}, {0}
    };
    return read_object(parser, fields);
}

static RuntimeStatus read_debug(JsonParser *parser, void *destination)
{
    CarafeConfig *config = destination;
    ConfigField fields[] = {
        {"verbose", &config->verbose, CONFIG_FIELD_BOOLEAN, {0}, false},
        {"profile", &config->profile, CONFIG_FIELD_BOOLEAN, {0}, false}, {0}
    };
    return read_object(parser, fields);
}

static RuntimeStatus read_settings(JsonParser *parser, void *destination)
{
    CarafeConfig *config = destination;
    ConfigField fields[] = {
        CONFIG_GRAPHICS_SETTINGS(&config->graphics),
        {"graphics", &config->graphics, CONFIG_FIELD_CUSTOM, {.read_custom = read_graphics}, false},
        {"options", config, CONFIG_FIELD_CUSTOM, {.read_custom = read_options}, false},
        {"input", &config->input, CONFIG_FIELD_CUSTOM, {.read_custom = read_input}, false},
        {"system", config, CONFIG_FIELD_CUSTOM, {.read_custom = read_system}, false},
        {"debug", config, CONFIG_FIELD_CUSTOM, {.read_custom = read_debug}, false},
        {"lang", config->language, CONFIG_FIELD_CUSTOM, {.read_custom = read_language}, false}, {0}
    };
    return read_object(parser, fields);
}

static RuntimeStatus read_game_source(JsonParser *parser, void *destination)
{
    CarafeConfig *config = destination;
    ConfigField fields[] = {
        {"folder", config->source_folder, CONFIG_FIELD_STRING, {.string_capacity = sizeof(config->source_folder)}, false},
        {"executable", config->source_executable, CONFIG_FIELD_STRING,
         {.string_capacity = sizeof(config->source_executable)}, false},
        {"arguments", config, CONFIG_FIELD_CUSTOM, {.read_custom = read_arguments}, false}, {0}
    };
    return read_object(parser, fields);
}

static RuntimeStatus read_metadata(JsonParser *parser, void *destination)
{
    CarafeConfig *config = destination;
    ConfigField fields[] = {
        {"title", config->title, CONFIG_FIELD_STRING, {.string_capacity = sizeof(config->title)}, false}, {0}
    };
    return read_object(parser, fields);
}

static RuntimeStatus read_config(JsonParser *parser, CarafeConfig *config)
{
    ConfigField fields[] = {
        CONFIG_GRAPHICS_SETTINGS(&config->graphics),
        { "title", config->title, CONFIG_FIELD_STRING, { .string_capacity = sizeof(config->title) }, false },
        { "lang", config->language, CONFIG_FIELD_CUSTOM, { .read_custom = read_language }, false },
        { "exe", config->executable_path, CONFIG_FIELD_STRING,
          { .string_capacity = sizeof(config->executable_path) }, false },
        { "executable_path", config->executable_path, CONFIG_FIELD_STRING,
          { .string_capacity = CARAFE_CONFIG_PATH_CAPACITY }, false },
        { "working_directory", config->working_directory, CONFIG_FIELD_STRING,
          { .string_capacity = CARAFE_CONFIG_PATH_CAPACITY }, false },
        { "save_path", config->save_path, CONFIG_FIELD_STRING,
          { .string_capacity = CARAFE_CONFIG_PATH_CAPACITY }, false },
        { "overlay_path", config->overlay_path, CONFIG_FIELD_STRING,
          { .string_capacity = CARAFE_CONFIG_PATH_CAPACITY }, false },
        { "arguments", config, CONFIG_FIELD_CUSTOM, { .read_custom = read_arguments }, false },
        { "args", config, CONFIG_FIELD_CUSTOM, { .read_custom = read_arguments }, false },
        { "environment", config, CONFIG_FIELD_CUSTOM, { .read_custom = read_environment }, false },
        { "environment_overrides", config, CONFIG_FIELD_CUSTOM, {.read_custom = read_environment_delta}, false },
        { "options", config, CONFIG_FIELD_CUSTOM, { .read_custom = read_options }, false },
        { "graphics", &config->graphics, CONFIG_FIELD_CUSTOM, { .read_custom = read_graphics }, false },
        { "input", &config->input, CONFIG_FIELD_CUSTOM, { .read_custom = read_input }, false },
        { "audio", &config->audio, CONFIG_FIELD_CUSTOM, { .read_custom = read_audio }, false },
        { "logging", &config->logging, CONFIG_FIELD_CUSTOM, { .read_custom = read_logging }, false },
        { "settings", config, CONFIG_FIELD_CUSTOM, { .read_custom = read_settings }, false },
        { "source", config, CONFIG_FIELD_CUSTOM, { .read_custom = read_game_source }, false },
        { "metadata", config, CONFIG_FIELD_CUSTOM, { .read_custom = read_metadata }, false },
        { "system", config, CONFIG_FIELD_CUSTOM, { .read_custom = read_system }, false },
        { "debug", config, CONFIG_FIELD_CUSTOM, { .read_custom = read_debug }, false },
        { 0 }
    };
    RuntimeStatus status = read_object(parser, fields);
    if (status == RUNTIME_STATUS_OK && !json_finished(parser)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
#ifdef __SWITCH__
    if (status == RUNTIME_STATUS_OK && !config_is_switch_save_path(config->save_path))
        return RUNTIME_STATUS_PERMISSION_DENIED;
#endif
    return status;
}

RuntimeStatus config_parse(const char *json, size_t length, CarafeConfig *out_config)
{
    if (config_defaults(out_config) != RUNTIME_STATUS_OK || json == NULL) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (length > CARAFE_CONFIG_DOCUMENT_LIMIT) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    JsonParser parser = { (const unsigned char *)json, (const unsigned char *)json + length };
    RuntimeStatus status = read_config(&parser, out_config);
    if (status != RUNTIME_STATUS_OK) {
        config_defaults(out_config);
    }
    return status;
}

RuntimeStatus config_apply_override(CarafeConfig *config, const char *json, size_t length)
{
    if (!config || !json)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (length > CARAFE_CONFIG_DOCUMENT_LIMIT)
        return RUNTIME_STATUS_LIMIT_REACHED;
    CarafeConfig *candidate = malloc(sizeof(*candidate));
    if (!candidate)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    *candidate = *config;
    JsonParser parser = {(const unsigned char *)json, (const unsigned char *)json + length};
    RuntimeStatus status = read_config(&parser, candidate);
    if (status == RUNTIME_STATUS_OK)
        *config = *candidate;
    free(candidate);
    return status;
}

static RuntimeStatus read_document(FILE *file, char **document, size_t *length)
{
    const size_t read_capacity = CARAFE_CONFIG_DOCUMENT_LIMIT + 1;
    *document = malloc(read_capacity);
    if (*document == NULL) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    *length = fread(*document, 1, read_capacity, file);
    if (ferror(file)) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    if (*length > CARAFE_CONFIG_DOCUMENT_LIMIT) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus open_failure(int error)
{
    if (error == ENOENT) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    if (error == EACCES || error == EPERM) {
        return RUNTIME_STATUS_PERMISSION_DENIED;
    }
    return RUNTIME_STATUS_IO_ERROR;
}

RuntimeStatus config_read_document(FILE *file, CarafeConfig *out_config, bool override)
{
    char *document = NULL;
    size_t length = 0;
    RuntimeStatus status = read_document(file, &document, &length);
    if (status == RUNTIME_STATUS_OK) {
        status = override ? config_apply_override(out_config, document, length) :
                            config_parse(document, length, out_config);
    }
    free(document);
    return status;
}

static RuntimeStatus load_file(const char *path, CarafeConfig *out_config, bool override)
{
    FILE *file = fopen(path, "rb");
    if (!file)
        return open_failure(errno);
    RuntimeStatus status = config_read_document(file, out_config, override);
    return fclose(file) && status == RUNTIME_STATUS_OK ? RUNTIME_STATUS_IO_ERROR : status;
}

#ifdef __SWITCH__
static RuntimeStatus config_load_switch_base(const char *path, CarafeConfig *out_config)
{
    if (config_defaults(out_config) != RUNTIME_STATUS_OK)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (path && !*path)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (path)
        return load_file(path, out_config, false);
    RuntimeStatus status = load_file(CARAFE_CONFIG_PACKAGED_PATH, out_config, false);
    if (status == RUNTIME_STATUS_NOT_FOUND)
        status = config_load_packaged(NULL, out_config);
    if (status == RUNTIME_STATUS_NOT_FOUND)
        status = load_file(CARAFE_CONFIG_FILENAME, out_config, false);
    return status;
}

RuntimeStatus config_load_title_base(const char *path, CarafeConfig *out_config)
{
    RuntimeStatus status = config_load_switch_base(path, out_config);
    if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND)
        return status;
    status = file_system_mount_title_save(false);
    if (status == RUNTIME_STATUS_OK)
        return config_import_legacy("save:", out_config, NULL);
    return status == RUNTIME_STATUS_NOT_FOUND || status == RUNTIME_STATUS_NOT_SUPPORTED ?
           RUNTIME_STATUS_OK : status;
}

RuntimeStatus config_load_trial_snapshot(CarafeConfig *out_config)
{
    if (!out_config)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RuntimeStatus status = file_system_mount_title_save(false);
    if (status != RUNTIME_STATUS_OK)
        return status;
    CarafeConfig *base = malloc(sizeof(*base));
    if (!base)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    status = config_load_switch_base(NULL, base);
    if (status == RUNTIME_STATUS_OK || status == RUNTIME_STATUS_NOT_FOUND)
        status = config_import_legacy("save:", base, out_config);
    if (status == RUNTIME_STATUS_OK && !base->legacy_trial_pending)
        status = RUNTIME_STATUS_NOT_FOUND;
    free(base);
    return status;
}
#endif

RuntimeStatus config_load(const char *path, CarafeConfig *out_config)
{
#ifdef __SWITCH__
    RuntimeStatus status;
    if (!path || strcmp(path, CARAFE_CONFIG_PACKAGED_PATH) == 0) {
        status = config_load_title_base(path, out_config);
        if (status == RUNTIME_STATUS_OK)
            status = load_file(CARAFE_CONFIG_SAVE_OVERRIDE_PATH, out_config, true);
    } else {
        status = config_load_switch_base(path, out_config);
    }
#else
    if (config_defaults(out_config) != RUNTIME_STATUS_OK || (path && !*path))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RuntimeStatus status = load_file(path ? path : CARAFE_CONFIG_FILENAME, out_config, false);
#endif
    return status == RUNTIME_STATUS_NOT_FOUND ? RUNTIME_STATUS_OK : status;
}
