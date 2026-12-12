#include "config.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

typedef struct ConfigWriter {
    char *buffer;
    size_t capacity;
    size_t length;
    RuntimeStatus status;
} ConfigWriter;

static void write_bytes(ConfigWriter *writer, const char *bytes, size_t count)
{
    if (writer->status != RUNTIME_STATUS_OK)
        return;
    if (count > CARAFE_CONFIG_DOCUMENT_LIMIT - writer->length) {
        writer->status = RUNTIME_STATUS_LIMIT_REACHED;
        return;
    }
    if (writer->buffer && writer->length + count < writer->capacity)
        memcpy(writer->buffer + writer->length, bytes, count);
    writer->length += count;
}

static void write_text(ConfigWriter *writer, const char *text)
{
    write_bytes(writer, text, strlen(text));
}

static void write_string(ConfigWriter *writer, const char *value, size_t capacity)
{
    const char *end = memchr(value, '\0', capacity);
    if (!end) {
        writer->status = RUNTIME_STATUS_INVALID_ARGUMENT;
        return;
    }
    write_text(writer, "\"");
    for (const char *cursor = value; cursor != end; ++cursor) {
        unsigned char character = (unsigned char)*cursor;
        if (character == '\\' || character == '"') {
            write_text(writer, "\\");
        } else if (character < 0x20) {
            char escaped[sizeof("\\u0000")];
            snprintf(escaped, sizeof(escaped), "\\u%04x", (unsigned)character);
            write_text(writer, escaped);
            continue;
        }
        write_bytes(writer, cursor, 1);
    }
    write_text(writer, "\"");
}

static void write_integer(ConfigWriter *writer, uint32_t value)
{
    char text[sizeof("4294967295")];
    snprintf(text, sizeof(text), "%" PRIu32, value);
    write_text(writer, text);
}

static void write_flag(ConfigWriter *writer, bool value)
{
    write_text(writer, value ? "true" : "false");
}

static void write_choice(ConfigWriter *writer, const char *const *choices, size_t count, unsigned index)
{
    if (index >= count) {
        writer->status = RUNTIME_STATUS_INVALID_ARGUMENT;
        return;
    }
    write_string(writer, choices[index], strlen(choices[index]) + 1);
}

typedef struct ConfigMembers {
    ConfigWriter *writer;
    struct ConfigMembers *parent;
    const char *name;
    bool started;
} ConfigMembers;

static void start_member(ConfigMembers *members, const char *name)
{
    if (!members->started && members->parent) {
        start_member(members->parent, members->name);
        write_text(members->writer, "{");
    }
    if (members->started)
        write_text(members->writer, ",");
    write_string(members->writer, name, strlen(name) + 1);
    write_text(members->writer, ":");
    members->started = true;
}

static void end_members(ConfigMembers *members)
{
    if (members->started)
        write_text(members->writer, "}");
}

static bool same_string(const char *left, const char *right, size_t capacity)
{
    return strncmp(left, right, capacity) == 0;
}

#define WRITE_MEMBER(members, key, field, write_value) \
    do { \
        if (!base || base->field != config->field) { \
            start_member(members, key); \
            write_value; \
        } \
    } while (0)
#define WRITE_INTEGER(members, key, field) \
    WRITE_MEMBER(members, key, field, write_integer((members)->writer, config->field))
#define WRITE_FLAG(members, key, field) \
    WRITE_MEMBER(members, key, field, write_flag((members)->writer, config->field))
#define WRITE_CHOICE(members, key, choices, field) \
    WRITE_MEMBER(members, key, field, write_choice((members)->writer, choices, \
                 sizeof(choices) / sizeof((choices)[0]), config->field))
#define WRITE_STRING(members, key, field) \
    do { \
        if (!base || !same_string(base->field, config->field, sizeof(config->field))) { \
            start_member(members, key); \
            write_string((members)->writer, config->field, sizeof(config->field)); \
        } \
    } while (0)

static void write_graphics(ConfigMembers *root, const CarafeConfigGraphics *config, const CarafeConfigGraphics *base)
{
    static const char *const renderers[] = {"auto", "wined3d", "dxvk", "dxvk_vkd3d"};
    static const char *const upscaling[] = {"off", "fsr", "integer"};
    static const char *const hud[] = {"off", "fps", "compact", "full"};
    static const char *const flows[] = {"eighth", "quarter", "half"};
    ConfigMembers graphics = {root->writer, root, "graphics", false};
    WRITE_INTEGER(&graphics, "width", width);
    WRITE_INTEGER(&graphics, "height", height);
    WRITE_INTEGER(&graphics, "frame_rate_limit", frame_rate_limit);
    WRITE_FLAG(&graphics, "vsync", vsync);
    WRITE_CHOICE(&graphics, "renderer", renderers, renderer);
    WRITE_CHOICE(&graphics, "upscaling", upscaling, upscaling);
    WRITE_INTEGER(&graphics, "sharpness", sharpness_percent);
    WRITE_CHOICE(&graphics, "hud", hud, hud);
    WRITE_FLAG(&graphics, "lsfg", lsfg);
    WRITE_FLAG(&graphics, "lsfgPerformance", lsfg_performance);
    WRITE_CHOICE(&graphics, "lsfgFlow", flows, lsfg_flow);
    end_members(&graphics);
}

static void write_codes(ConfigWriter *writer, const CarafeConfigControllerBinding *binding)
{
    if (binding->code_count > CARAFE_CONFIG_MAX_CHORD_CODES) {
        writer->status = RUNTIME_STATUS_INVALID_ARGUMENT;
        return;
    }
    write_text(writer, "[");
    for (uint32_t index = 0; index < binding->code_count; ++index) {
        if (index)
            write_text(writer, ",");
        write_integer(writer, binding->codes[index]);
    }
    write_text(writer, "]");
}

static const CarafeConfigControllerBinding *find_binding(const CarafeConfigControllerBinding *bindings,
                                                         uint32_t count, const char *name)
{
    for (uint32_t index = 0; index < count; ++index) {
        if (same_string(bindings[index].source, name, sizeof(bindings[index].source)))
            return &bindings[index];
    }
    return NULL;
}

static bool same_codes(const CarafeConfigControllerBinding *left, const CarafeConfigControllerBinding *right)
{
    return left && right && left->code_count == right->code_count &&
           left->code_count <= CARAFE_CONFIG_MAX_CHORD_CODES &&
           memcmp(left->codes, right->codes, left->code_count * sizeof(left->codes[0])) == 0;
}

static void write_binding_delta(ConfigMembers *input, const char *name,
                                const CarafeConfigControllerBinding *bindings, uint32_t count,
                                const CarafeConfigControllerBinding *base, uint32_t base_count)
{
    ConfigMembers members = {input->writer, input, name, false};
    for (uint32_t index = 0; index < base_count; ++index) {
        if (!find_binding(bindings, count, base[index].source)) {
            start_member(&members, base[index].source);
            write_text(input->writer, "null");
        }
    }
    for (uint32_t index = 0; index < count; ++index) {
        const CarafeConfigControllerBinding *binding = &bindings[index];
        if (!same_codes(binding, find_binding(base, base_count, binding->source))) {
            start_member(&members, binding->source);
            write_codes(input->writer, binding);
        }
    }
    end_members(&members);
}

static void write_binding_array(ConfigMembers *input, const char *name, const CarafeConfigControllerBinding *bindings,
                                uint32_t count, bool mapping)
{
    start_member(input, name);
    ConfigWriter *writer = input->writer;
    write_text(writer, mapping ? "{" : "[");
    for (uint32_t index = 0; index < count; ++index) {
        const CarafeConfigControllerBinding *binding = &bindings[index];
        if (index)
            write_text(writer, ",");
        if (!mapping)
            write_text(writer, "{\"button\":");
        write_string(writer, binding->source, sizeof(binding->source));
        write_text(writer, mapping ? ":" : ",\"codes\":");
        write_codes(writer, binding);
        if (!mapping)
            write_text(writer, "}");
    }
    write_text(writer, mapping ? "}" : "]");
}

static void write_input(ConfigMembers *root, const CarafeConfigInput *config, const CarafeConfigInput *base)
{
    static const char *const modes[] = {"controller", "keyboardMouse"};
    ConfigMembers input = {root->writer, root, "input", false};
    WRITE_CHOICE(&input, "mode", modes, mode);
    WRITE_STRING(&input, "profile", profile);
    WRITE_INTEGER(&input, "left_deadzone_percent", left_deadzone_percent);
    WRITE_INTEGER(&input, "right_deadzone_percent", right_deadzone_percent);
    WRITE_FLAG(&input, "keyboardAuto", keyboard_auto);
    WRITE_INTEGER(&input, "gyro_mode", gyro_mode);
    WRITE_INTEGER(&input, "gyro_button", gyro_button);
    WRITE_FLAG(&input, "gyro_detached", gyro_detached);
    WRITE_INTEGER(&input, "gyro_joycon", gyro_joycon);
    WRITE_INTEGER(&input, "gyro_sensitivity", gyro_sensitivity);
    WRITE_INTEGER(&input, "pointer_visible", pointer_visible);
    if (base) {
        write_binding_delta(&input, "controller_overrides", config->controller_mapping,
                            config->controller_binding_count, base->controller_mapping, base->controller_binding_count);
        write_binding_delta(&input, "key_overrides", config->keyboard_mapping,
                            config->keyboard_binding_count, base->keyboard_mapping, base->keyboard_binding_count);
        write_binding_delta(&input, "pad_overrides", config->pad_mapping,
                            config->pad_binding_count, base->pad_mapping, base->pad_binding_count);
    } else {
        write_binding_array(&input, "controller_mapping", config->controller_mapping,
                            config->controller_binding_count, true);
        write_binding_array(&input, "keys", config->keyboard_mapping, config->keyboard_binding_count, false);
        write_binding_array(&input, "pad", config->pad_mapping, config->pad_binding_count, false);
    }
    end_members(&input);
}

static void write_advanced(ConfigMembers *root, const CarafeConfig *config, const CarafeConfig *base)
{
    static const char *const windows[] = {"auto", "framebuffer", "compositor"};
    static const char *const log_levels[] = {"off", "error", "warn", "info", "debug", "trace"};
    ConfigMembers system = {root->writer, root, "system", false};
    WRITE_CHOICE(&system, "windows", windows, window_output);
    end_members(&system);
    ConfigMembers debug = {root->writer, root, "debug", false};
    WRITE_FLAG(&debug, "verbose", verbose);
    WRITE_FLAG(&debug, "profile", profile);
    end_members(&debug);
    ConfigMembers audio = {root->writer, root, "audio", false};
    WRITE_INTEGER(&audio, "volume_percent", audio.volume_percent);
    WRITE_INTEGER(&audio, "latency_ms", audio.latency_ms);
    end_members(&audio);
    ConfigMembers logging = {root->writer, root, "logging", false};
    WRITE_CHOICE(&logging, "level", log_levels, logging.level);
    WRITE_INTEGER(&logging, "budget_bytes", logging.budget_bytes);
    end_members(&logging);
}

static bool same_arguments(const CarafeConfig *left, const CarafeConfig *right)
{
    if (left->argument_count != right->argument_count)
        return false;
    for (uint32_t index = 0; index < left->argument_count; ++index) {
        if (!same_string(left->arguments[index], right->arguments[index], sizeof(left->arguments[index])))
            return false;
    }
    return true;
}

static void write_launch(ConfigMembers *root, const CarafeConfig *config, const CarafeConfig *base)
{
    WRITE_STRING(root, "title", title);
    WRITE_STRING(root, "lang", language);
    WRITE_STRING(root, "executable_path", executable_path);
    WRITE_STRING(root, "working_directory", working_directory);
    WRITE_STRING(root, "save_path", save_path);
    WRITE_STRING(root, "overlay_path", overlay_path);
    ConfigMembers source = {root->writer, root, "source", false};
    WRITE_STRING(&source, "folder", source_folder);
    WRITE_STRING(&source, "executable", source_executable);
    end_members(&source);
    if (!base || !same_arguments(base, config)) {
        start_member(root, "arguments");
        write_text(root->writer, "[");
        for (uint32_t index = 0; index < config->argument_count; ++index) {
            if (index)
                write_text(root->writer, ",");
            write_string(root->writer, config->arguments[index], sizeof(config->arguments[index]));
        }
        write_text(root->writer, "]");
    }
}

static const char *find_environment(const CarafeConfig *config, const char *name)
{
    for (uint32_t index = 0; index < config->environment_count; ++index) {
        if (same_string(config->environment[index].name, name, sizeof(config->environment[index].name)))
            return config->environment[index].value;
    }
    return NULL;
}

static void write_map_entry(ConfigMembers *map, const char *name, const char *value, size_t capacity)
{
    start_member(map, name);
    if (value)
        write_string(map->writer, value, capacity);
    else
        write_text(map->writer, "null");
}

static void write_maps(ConfigMembers *root, const CarafeConfig *config, const CarafeConfig *base)
{
    ConfigMembers environment = {root->writer, root, base ? "environment_overrides" : "environment", false};
    if (base) {
        for (uint32_t index = 0; index < base->environment_count; ++index) {
            const char *name = base->environment[index].name;
            if (!find_environment(config, name))
                write_map_entry(&environment, name, NULL, 0);
        }
    }
    for (uint32_t index = 0; index < config->environment_count; ++index) {
        const CarafeConfigEnvironmentOverride *entry = &config->environment[index];
        const char *initial = base ? find_environment(base, entry->name) : NULL;
        if (!initial || !same_string(initial, entry->value, sizeof(entry->value)))
            write_map_entry(&environment, entry->name, entry->value, sizeof(entry->value));
    }
    if (!base && !environment.started) {
        start_member(root, environment.name);
        write_text(root->writer, "{}");
    } else {
        end_members(&environment);
    }
    ConfigMembers options = {root->writer, root, "options", false};
    for (uint32_t index = 0; index < config->option_count; ++index) {
        const CarafeConfigOption *option = &config->options[index];
        const char *initial = base ? config_option(base, option->name) : NULL;
        if (!initial || !same_string(initial, option->value, sizeof(option->value)))
            write_map_entry(&options, option->name, option->value, sizeof(option->value));
    }
    if (base) {
        for (uint32_t index = 0; index < base->option_count; ++index) {
            const char *name = base->options[index].name;
            if (!config_option(config, name))
                write_map_entry(&options, name, NULL, 0);
        }
    }
    if (!base && !options.started) {
        start_member(root, options.name);
        write_text(root->writer, "{}");
    } else {
        end_members(&options);
    }
}

static bool valid_counts(const CarafeConfig *config)
{
    if (!config || config->argument_count > CARAFE_CONFIG_MAX_ARGUMENTS ||
        config->environment_count > CARAFE_CONFIG_MAX_ENVIRONMENT_OVERRIDES ||
        config->option_count > CARAFE_CONFIG_MAX_OPTIONS ||
        config->input.controller_binding_count > CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS ||
        config->input.keyboard_binding_count > CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS ||
        config->input.pad_binding_count > CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS)
        return false;
    for (uint32_t index = 0; index < config->environment_count; ++index) {
        if (!memchr(config->environment[index].name, '\0', sizeof(config->environment[index].name)))
            return false;
    }
    for (uint32_t index = 0; index < config->option_count; ++index) {
        if (!memchr(config->options[index].name, '\0', sizeof(config->options[index].name)))
            return false;
    }
    const CarafeConfigInput *input = &config->input;
    const CarafeConfigControllerBinding *const mappings[] = {
        input->controller_mapping, input->keyboard_mapping, input->pad_mapping
    };
    const uint32_t counts[] = {input->controller_binding_count, input->keyboard_binding_count, input->pad_binding_count};
    for (size_t mapping = 0; mapping < sizeof(mappings) / sizeof(mappings[0]); ++mapping) {
        for (uint32_t index = 0; index < counts[mapping]; ++index) {
            if (!memchr(mappings[mapping][index].source, '\0', sizeof(mappings[mapping][index].source)))
                return false;
        }
    }
    return true;
}

static RuntimeStatus serialize(const CarafeConfig *config, const CarafeConfig *base,
                               char *buffer, size_t capacity, size_t *out_length)
{
    if (!out_length || !valid_counts(config) || (base && !valid_counts(base)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    ConfigWriter writer = {.buffer = buffer, .capacity = capacity};
    ConfigMembers root = {.writer = &writer};
    write_text(&writer, "{");
    write_launch(&root, config, base);
    write_graphics(&root, &config->graphics, base ? &base->graphics : NULL);
    write_input(&root, &config->input, base ? &base->input : NULL);
    write_advanced(&root, config, base);
    write_maps(&root, config, base);
    write_text(&writer, "}\n");
    *out_length = writer.length;
    if (writer.status != RUNTIME_STATUS_OK)
        return writer.status;
    if (buffer) {
        if (capacity <= writer.length)
            return RUNTIME_STATUS_LIMIT_REACHED;
        buffer[writer.length] = '\0';
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus config_serialize(const CarafeConfig *config, char *buffer, size_t capacity, size_t *out_length)
{
    return serialize(config, NULL, buffer, capacity, out_length);
}

RuntimeStatus config_serialize_delta(const CarafeConfig *config, const CarafeConfig *base,
                                      char *buffer, size_t capacity, size_t *out_length)
{
    return base ? serialize(config, base, buffer, capacity, out_length) : RUNTIME_STATUS_INVALID_ARGUMENT;
}
