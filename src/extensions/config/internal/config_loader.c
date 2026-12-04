#include "config.h"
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
    char name[CARAFE_CONFIG_NAME_CAPACITY];
    RuntimeStatus status = read_member_name(parser, name);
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
    return RUNTIME_STATUS_INVALID_ARGUMENT;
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
        { "vsync", &graphics->vsync, CONFIG_FIELD_BOOLEAN, { 0 }, false },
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

static RuntimeStatus read_config(JsonParser *parser, CarafeConfig *config)
{
    ConfigField fields[] = {
        { "executable_path", config->executable_path, CONFIG_FIELD_STRING,
          { .string_capacity = CARAFE_CONFIG_PATH_CAPACITY }, false },
        { "working_directory", config->working_directory, CONFIG_FIELD_STRING,
          { .string_capacity = CARAFE_CONFIG_PATH_CAPACITY }, false },
        { "save_path", config->save_path, CONFIG_FIELD_STRING,
          { .string_capacity = CARAFE_CONFIG_PATH_CAPACITY }, false },
        { "overlay_path", config->overlay_path, CONFIG_FIELD_STRING,
          { .string_capacity = CARAFE_CONFIG_PATH_CAPACITY }, false },
        { "arguments", config, CONFIG_FIELD_CUSTOM, { .read_custom = read_arguments }, false },
        { "environment", config, CONFIG_FIELD_CUSTOM, { .read_custom = read_environment }, false },
        { "graphics", &config->graphics, CONFIG_FIELD_CUSTOM, { .read_custom = read_graphics }, false },
        { "input", &config->input, CONFIG_FIELD_CUSTOM, { .read_custom = read_input }, false },
        { "audio", &config->audio, CONFIG_FIELD_CUSTOM, { .read_custom = read_audio }, false },
        { "logging", &config->logging, CONFIG_FIELD_CUSTOM, { .read_custom = read_logging }, false },
        { 0 }
    };
    RuntimeStatus status = read_object(parser, fields);
    if (status == RUNTIME_STATUS_OK && !json_finished(parser)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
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
        return RUNTIME_STATUS_OK;
    }
    if (error == EACCES || error == EPERM) {
        return RUNTIME_STATUS_PERMISSION_DENIED;
    }
    return RUNTIME_STATUS_IO_ERROR;
}

RuntimeStatus config_load(const char *path, CarafeConfig *out_config)
{
    if (out_config == NULL) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (path == NULL) {
        path = CARAFE_CONFIG_FILENAME;
    }
    if (path[0] == '\0') {
        config_defaults(out_config);
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        RuntimeStatus status = open_failure(errno);
        config_defaults(out_config);
        return status;
    }

    char *document = NULL;
    size_t length = 0;
    RuntimeStatus status = read_document(file, &document, &length);
    if (fclose(file) != 0 && status == RUNTIME_STATUS_OK) {
        status = RUNTIME_STATUS_IO_ERROR;
    }
    if (status == RUNTIME_STATUS_OK) {
        status = config_parse(document, length, out_config);
    } else {
        config_defaults(out_config);
    }
    free(document);
    return status;
}
