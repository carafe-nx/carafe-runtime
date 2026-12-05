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

#define WRITE_STRING(writer, key, value) \
    write_text(writer, key); \
    write_string(writer, value, sizeof(value))
#define WRITE_INTEGER(writer, key, value) \
    write_text(writer, key); \
    write_integer(writer, value)
#define WRITE_FLAG(writer, key, value) \
    write_text(writer, key); \
    write_flag(writer, value)
#define WRITE_CHOICE(writer, key, choices, value) \
    write_text(writer, key); \
    write_choice(writer, choices, sizeof(choices) / sizeof((choices)[0]), value)

static void write_graphics(ConfigWriter *writer, const CarafeConfigGraphics *graphics)
{
    static const char *const renderers[] = {"auto", "wined3d", "dxvk", "dxvk_vkd3d"};
    static const char *const upscaling[] = {"off", "fsr", "integer"};
    static const char *const hud[] = {"off", "fps", "compact", "full"};
    static const char *const flows[] = {"eighth", "quarter", "half"};
    WRITE_INTEGER(writer, ",\"graphics\":{\"width\":", graphics->width);
    WRITE_INTEGER(writer, ",\"height\":", graphics->height);
    WRITE_INTEGER(writer, ",\"frame_rate_limit\":", graphics->frame_rate_limit);
    WRITE_FLAG(writer, ",\"vsync\":", graphics->vsync);
    WRITE_CHOICE(writer, ",\"renderer\":", renderers, graphics->renderer);
    WRITE_CHOICE(writer, ",\"upscaling\":", upscaling, graphics->upscaling);
    WRITE_INTEGER(writer, ",\"sharpness\":", graphics->sharpness_percent);
    WRITE_CHOICE(writer, ",\"hud\":", hud, graphics->hud);
    WRITE_FLAG(writer, ",\"lsfg\":", graphics->lsfg);
    WRITE_FLAG(writer, ",\"lsfgPerformance\":", graphics->lsfg_performance);
    WRITE_CHOICE(writer, ",\"lsfgFlow\":", flows, graphics->lsfg_flow);
    write_text(writer, "}");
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

static void write_bindings(ConfigWriter *writer, const CarafeConfigControllerBinding *bindings,
                           uint32_t count, bool legacy)
{
    if (count > CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS) {
        writer->status = RUNTIME_STATUS_INVALID_ARGUMENT;
        return;
    }
    write_text(writer, legacy ? "{" : "[");
    for (uint32_t index = 0; index < count; ++index) {
        const CarafeConfigControllerBinding *binding = &bindings[index];
        if (index)
            write_text(writer, ",");
        WRITE_STRING(writer, legacy ? "" : "{\"button\":", binding->source);
        write_text(writer, legacy ? ":" : ",\"codes\":");
        write_codes(writer, binding);
        if (!legacy)
            write_text(writer, "}");
    }
    write_text(writer, legacy ? "}" : "]");
}

static void write_input(ConfigWriter *writer, const CarafeConfigInput *input)
{
    static const char *const modes[] = {"controller", "keyboardMouse"};
    WRITE_CHOICE(writer, ",\"input\":{\"mode\":", modes, input->mode);
    WRITE_STRING(writer, ",\"profile\":", input->profile);
    WRITE_INTEGER(writer, ",\"left_deadzone_percent\":", input->left_deadzone_percent);
    WRITE_INTEGER(writer, ",\"right_deadzone_percent\":", input->right_deadzone_percent);
    WRITE_FLAG(writer, ",\"keyboardAuto\":", input->keyboard_auto);
    write_text(writer, ",\"controller_mapping\":");
    write_bindings(writer, input->controller_mapping, input->controller_binding_count, true);
    write_text(writer, ",\"keys\":");
    write_bindings(writer, input->keyboard_mapping, input->keyboard_binding_count, false);
    write_text(writer, ",\"pad\":");
    write_bindings(writer, input->pad_mapping, input->pad_binding_count, false);
    write_text(writer, "}");
}

static void write_advanced(ConfigWriter *writer, const CarafeConfig *config)
{
    static const char *const windows[] = {"auto", "framebuffer", "compositor"};
    static const char *const log_levels[] = {"off", "error", "warn", "info", "debug", "trace"};
    WRITE_CHOICE(writer, ",\"system\":{\"windows\":", windows, config->window_output);
    WRITE_FLAG(writer, "},\"debug\":{\"verbose\":", config->verbose);
    WRITE_FLAG(writer, ",\"profile\":", config->profile);
    WRITE_INTEGER(writer, "},\"audio\":{\"volume_percent\":", config->audio.volume_percent);
    WRITE_INTEGER(writer, ",\"latency_ms\":", config->audio.latency_ms);
    WRITE_CHOICE(writer, "},\"logging\":{\"level\":", log_levels, config->logging.level);
    WRITE_INTEGER(writer, ",\"budget_bytes\":", config->logging.budget_bytes);
    write_text(writer, "}");
}

static void write_launch(ConfigWriter *writer, const CarafeConfig *config)
{
    WRITE_STRING(writer, "{\"title\":", config->title);
    WRITE_STRING(writer, ",\"lang\":", config->language);
    WRITE_STRING(writer, ",\"executable_path\":", config->executable_path);
    WRITE_STRING(writer, ",\"working_directory\":", config->working_directory);
    WRITE_STRING(writer, ",\"save_path\":", config->save_path);
    WRITE_STRING(writer, ",\"overlay_path\":", config->overlay_path);
    WRITE_STRING(writer, ",\"source\":{\"folder\":", config->source_folder);
    WRITE_STRING(writer, ",\"executable\":", config->source_executable);
    write_text(writer, "},\"arguments\":[");
    for (uint32_t index = 0; index < config->argument_count; ++index) {
        WRITE_STRING(writer, index ? "," : "", config->arguments[index]);
    }
    write_text(writer, "]");
}

static void write_maps(ConfigWriter *writer, const CarafeConfig *config)
{
    write_text(writer, ",\"environment\":{");
    for (uint32_t index = 0; index < config->environment_count; ++index) {
        const CarafeConfigEnvironmentOverride *entry = &config->environment[index];
        WRITE_STRING(writer, index ? "," : "", entry->name);
        WRITE_STRING(writer, ":", entry->value);
    }
    write_text(writer, "},\"options\":{");
    for (uint32_t index = 0; index < config->option_count; ++index) {
        const CarafeConfigOption *option = &config->options[index];
        WRITE_STRING(writer, index ? "," : "", option->name);
        WRITE_STRING(writer, ":", option->value);
    }
    write_text(writer, "}");
}

RuntimeStatus config_serialize(const CarafeConfig *config, char *buffer, size_t capacity, size_t *out_length)
{
    if (!config || !out_length || config->argument_count > CARAFE_CONFIG_MAX_ARGUMENTS ||
        config->environment_count > CARAFE_CONFIG_MAX_ENVIRONMENT_OVERRIDES ||
        config->option_count > CARAFE_CONFIG_MAX_OPTIONS)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    ConfigWriter writer = {.buffer = buffer, .capacity = capacity};
    write_launch(&writer, config);
    write_graphics(&writer, &config->graphics);
    write_input(&writer, &config->input);
    write_advanced(&writer, config);
    write_maps(&writer, config);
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
