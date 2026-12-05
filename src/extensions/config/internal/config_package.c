#include "config_values.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    PACKAGE_LINE_CAPACITY = 4096,
    PACKAGE_STICK_LIMIT = 25,
    PACKAGE_LAST_KEYBOARD_MOUSE_CODE = 0x10c
};

static const char packaged_drive[] = "sdmc:/switch/wine/drive_c/";

static bool horizontal_space(char character)
{
    return character == ' ' || character == '\t';
}

static char *trim(char *text)
{
    while (horizontal_space(*text))
        ++text;
    size_t length = strlen(text);
    while (length && horizontal_space(text[length - 1]))
        text[--length] = '\0';
    return text;
}

static RuntimeStatus read_line(FILE *file, char *line, size_t capacity)
{
    if (!fgets(line, (int)capacity, file))
        return ferror(file) ? RUNTIME_STATUS_IO_ERROR : RUNTIME_STATUS_NOT_FOUND;
    size_t length = strcspn(line, "\r\n");
    if (line[length] == '\0' && !feof(file))
        return RUNTIME_STATUS_LIMIT_REACHED;
    line[length] = '\0';
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus open_package_file(const char *root, const char *relative, FILE **out_file)
{
    char path[2 * CARAFE_CONFIG_PATH_CAPACITY];
    int length = snprintf(path, sizeof(path), "%s/%s", root, relative);
    if (length < 0 || (size_t)length >= sizeof(path))
        return RUNTIME_STATUS_LIMIT_REACHED;
    *out_file = fopen(path, "rb");
    if (*out_file)
        return RUNTIME_STATUS_OK;
    return errno == ENOENT ? RUNTIME_STATUS_NOT_FOUND : RUNTIME_STATUS_IO_ERROR;
}

static RuntimeStatus package_first_line(const char *root, const char *relative, char *line, size_t capacity)
{
    FILE *file;
    RuntimeStatus status = open_package_file(root, relative, &file);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = read_line(file, line, capacity);
    if (fclose(file) != 0 && status == RUNTIME_STATUS_OK)
        return RUNTIME_STATUS_IO_ERROR;
    return status;
}

static RuntimeStatus append_character(char **output, const char *end, char value)
{
    if (*output == end)
        return RUNTIME_STATUS_LIMIT_REACHED;
    *(*output)++ = value;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus command_argument(const char **line, char *output, size_t capacity)
{
    const char *cursor = *line;
    while (horizontal_space(*cursor))
        ++cursor;
    if (!*cursor)
        return RUNTIME_STATUS_NOT_FOUND;
    const char *end = output + capacity - 1;
    bool quoted = false;
    while (*cursor && (quoted || !horizontal_space(*cursor))) {
        size_t backslashes = 0;
        while (*cursor == '\\') {
            ++cursor;
            ++backslashes;
        }
        bool before_quote = *cursor == '"';
        size_t literal_count = before_quote ? backslashes / 2 : backslashes;
        while (literal_count--) {
            RuntimeStatus status = append_character(&output, end, '\\');
            if (status != RUNTIME_STATUS_OK)
                return status;
        }
        if (before_quote && backslashes % 2 == 0) {
            quoted = !quoted;
            ++cursor;
        } else if (*cursor && (quoted || !horizontal_space(*cursor))) {
            RuntimeStatus status = append_character(&output, end, *cursor++);
            if (status != RUNTIME_STATUS_OK)
                return status;
        }
    }
    if (quoted)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *output = '\0';
    *line = cursor;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus parse_arguments(const char *line, CarafeConfig *config)
{
    for (size_t index = 0; index < CARAFE_CONFIG_MAX_ARGUMENTS; ++index) {
        RuntimeStatus status = command_argument(&line, config->arguments[index], sizeof(config->arguments[index]));
        if (status != RUNTIME_STATUS_OK)
            return status == RUNTIME_STATUS_NOT_FOUND ? RUNTIME_STATUS_OK : status;
        ++config->argument_count;
    }
    while (horizontal_space(*line))
        ++line;
    return *line ? RUNTIME_STATUS_LIMIT_REACHED : RUNTIME_STATUS_OK;
}

static bool valid_game_path(const char *path)
{
    const char *relative = path + sizeof(packaged_drive) - 1;
    if (strncmp(path, packaged_drive, sizeof(packaged_drive) - 1) != 0 || !*relative)
        return false;
    while (*relative) {
        size_t length = strcspn(relative, "/\\:");
        if (!length || (length == 1 && relative[0] == '.') ||
            (length == 2 && relative[0] == '.' && relative[1] == '.'))
            return false;
        if (!relative[length])
            return true;
        if (relative[length] != '/')
            return false;
        relative += length + 1;
    }
    return false;
}

static RuntimeStatus read_game_path(const char *root, CarafeConfig *config)
{
    char line[PACKAGE_LINE_CAPACITY];
    RuntimeStatus status = package_first_line(root, "carafe/argv", line, sizeof(line));
    if (status != RUNTIME_STATUS_OK)
        return status;
    const char *argument = line;
    char launcher[CARAFE_CONFIG_PATH_CAPACITY];
    status = command_argument(&argument, launcher, sizeof(launcher));
    if (status == RUNTIME_STATUS_OK)
        status = command_argument(&argument, config->executable_path, sizeof(config->executable_path));
    if (status != RUNTIME_STATUS_OK)
        return status == RUNTIME_STATUS_NOT_FOUND ? RUNTIME_STATUS_INVALID_ARGUMENT : status;
    return valid_game_path(config->executable_path) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_INVALID_ARGUMENT;
}

static RuntimeStatus companion_path(const char *game, const char *suffix, char *path, size_t capacity)
{
    const char *relative = game + sizeof("sdmc:/") - 1;
    size_t length = strlen(relative);
    if (length >= sizeof(".exe") - 1) {
        const char *extension = relative + length - (sizeof(".exe") - 1);
        if (extension[0] == '.' && (extension[1] == 'e' || extension[1] == 'E') &&
            (extension[2] == 'x' || extension[2] == 'X') && (extension[3] == 'e' || extension[3] == 'E'))
            length -= sizeof(".exe") - 1;
    }
    int written = snprintf(path, capacity, "%.*s%s", (int)length, relative, suffix);
    return written >= 0 && (size_t)written < capacity ? RUNTIME_STATUS_OK : RUNTIME_STATUS_LIMIT_REACHED;
}

static bool parse_number(const char *value, uint32_t maximum, uint32_t *out_value)
{
    if (*value < '0' || *value > '9')
        return false;
    char *end;
    unsigned long number = strtoul(value, &end, 10);
    if (*end || number > maximum)
        return false;
    *out_value = (uint32_t)number;
    return true;
}

static uint32_t choice_index(const char *value, const char *const *choices, uint32_t count, uint32_t fallback)
{
    for (uint32_t index = 0; index < count; ++index) {
        if (strcmp(choices[index], value) == 0)
            return index;
    }
    return fallback;
}

static void set_program_option(CarafeConfig *config, const char *key, const char *value)
{
    size_t count;
    const CarafeConfigOptionSpec *catalog = config_option_catalog(&count);
    for (size_t index = 0; index < count; ++index) {
        if (strcmp(catalog[index].runtime_key, key) == 0 && config_option_value_valid(&catalog[index], value)) {
            (void)config_set_option(config, catalog[index].name, value);
            return;
        }
    }
}

static void assign_program_setting(CarafeConfig *config, const char *key, const char *value)
{
    static const char *const upscaling[] = {"off", "fsr", "integer"};
    static const char *const flows[] = {"0.125", "0.25", "0.5"};
    static const char *const windows[] = {"auto", "framebuffer", "compositor"};
    static const char *const sharpness[] = {"0%", "20%", "40%", "60%", "80%", "100%"};
    CarafeConfigGraphics *graphics = &config->graphics;
    if (strcmp(key, "frame-limit") == 0) {
        uint32_t rate;
        if (parse_number(value, CARAFE_CONFIG_MAX_FRAME_RATE, &rate)) {
            for (size_t index = 0; index < carafe_config_frame_limit_count; ++index) {
                if (carafe_config_frame_limits[index] == rate)
                    graphics->frame_rate_limit = rate;
            }
        }
    } else if (strcmp(key, "upscaling") == 0) {
        graphics->upscaling = (CarafeConfigUpscaling)choice_index(value, upscaling, CARAFE_CONFIG_UPSCALING_COUNT,
                                                                 graphics->upscaling);
    } else if (strcmp(key, "upscaling-sharpness") == 0) {
        enum { SHARPNESS_STEP = 20 };
        graphics->sharpness_percent = SHARPNESS_STEP * choice_index(value, sharpness,
            sizeof(sharpness) / sizeof(sharpness[0]), graphics->sharpness_percent / SHARPNESS_STEP);
    } else if (strcmp(key, "dxvk-hud") == 0) {
        for (CarafeConfigHud hud = CARAFE_CONFIG_HUD_OFF; hud < CARAFE_CONFIG_HUD_COUNT; ++hud) {
            if (strcmp(value, config_hud_expression(hud)) == 0)
                graphics->hud = hud;
        }
    } else if (strcmp(key, "lsfg-flow") == 0) {
        graphics->lsfg_flow = (CarafeConfigFlow)choice_index(value, flows, CARAFE_CONFIG_FLOW_COUNT, graphics->lsfg_flow);
    } else if (strcmp(key, "windows") == 0) {
        config->window_output = (CarafeConfigWindowOutput)choice_index(value, windows, CARAFE_CONFIG_WINDOW_COUNT,
                                                                       config->window_output);
    } else if (strcmp(key, "d3d") == 0 && strcmp(value, "dxvk+vkd3d") == 0) {
        graphics->renderer = CARAFE_CONFIG_RENDERER_DXVK_VKD3D;
    } else {
        set_program_option(config, key, value);
        uint32_t flag;
        if (!parse_number(value, 1, &flag))
            return;
        if (strcmp(key, "vsync") == 0)
            graphics->vsync = flag != 0;
        else if (strcmp(key, "lsfg") == 0)
            graphics->lsfg = flag != 0;
        else if (strcmp(key, "lsfg-performance") == 0)
            graphics->lsfg_performance = flag != 0;
        else if (strcmp(key, "verbose") == 0)
            config->verbose = flag != 0;
        else if (strcmp(key, "profile") == 0)
            config->profile = flag != 0;
    }
}

static bool parse_chord(const char *value, uint16_t limit, CarafeConfigControllerBinding *binding)
{
    binding->code_count = 0;
    if (strcmp(value, "none") == 0)
        return true;
    while (*value) {
        if (binding->code_count == CARAFE_CONFIG_MAX_CHORD_CODES || *value < '0' || *value > '9')
            return false;
        char *end;
        unsigned long code = strtoul(value, &end, 0);
        if (end == value || code == 0 || code > limit)
            return false;
        for (uint32_t index = 0; index < binding->code_count; ++index) {
            if (binding->codes[index] == code)
                return false;
        }
        binding->codes[binding->code_count++] = (uint16_t)code;
        if (*end == '\0')
            return true;
        if (*end != '+')
            return false;
        value = end + 1;
    }
    return false;
}

static void assign_binding(CarafeConfigControllerBinding *bindings, uint32_t count, uint16_t limit,
                           const char *source, const char *value)
{
    for (uint32_t index = 0; index < count; ++index) {
        if (strcmp(bindings[index].source, source) != 0)
            continue;
        CarafeConfigControllerBinding candidate = bindings[index];
        if (parse_chord(value, limit, &candidate))
            bindings[index] = candidate;
        return;
    }
}

static void assign_input_setting(CarafeConfig *config, const char *key, const char *value)
{
    CarafeConfigInput *input = &config->input;
    uint32_t number;
    if (strncmp(key, "key.", sizeof("key.") - 1) == 0) {
        assign_binding(input->keyboard_mapping, input->keyboard_binding_count, PACKAGE_LAST_KEYBOARD_MOUSE_CODE,
                       key + sizeof("key.") - 1, value);
    } else if (strncmp(key, "pad.", sizeof("pad.") - 1) == 0) {
        assign_binding(input->pad_mapping, input->pad_binding_count, CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS,
                       key + sizeof("pad.") - 1, value);
    } else if (strcmp(key, "input-mode") == 0 && parse_number(value, 2, &number) && number != 0) {
        input->mode = number == 1 ? CARAFE_CONFIG_INPUT_CONTROLLER : CARAFE_CONFIG_INPUT_KEYBOARD_MOUSE;
    } else if (strcmp(key, "keyboard-auto") == 0 && parse_number(value, 1, &number)) {
        input->keyboard_auto = number != 0;
    } else if (strcmp(key, "left-deadzone") == 0 && parse_number(value, PACKAGE_STICK_LIMIT, &number)) {
        input->left_deadzone_percent = number;
    } else if (strcmp(key, "right-deadzone") == 0 && parse_number(value, PACKAGE_STICK_LIMIT, &number)) {
        input->right_deadzone_percent = number;
    }
}

typedef void (*PackageSettingReader)(CarafeConfig *config, const char *key, const char *value);

static RuntimeStatus read_companion(const char *root, const char *suffix, CarafeConfig *config,
                                    PackageSettingReader read_setting)
{
    char path[CARAFE_CONFIG_PATH_CAPACITY];
    RuntimeStatus status = companion_path(config->executable_path, suffix, path, sizeof(path));
    if (status != RUNTIME_STATUS_OK)
        return status;
    FILE *file;
    status = open_package_file(root, path, &file);
    if (status != RUNTIME_STATUS_OK)
        return status == RUNTIME_STATUS_NOT_FOUND ? RUNTIME_STATUS_OK : status;
    char line[PACKAGE_LINE_CAPACITY];
    size_t bytes = 0;
    while ((status = read_line(file, line, sizeof(line))) == RUNTIME_STATUS_OK) {
        bytes += strlen(line) + 1;
        if (bytes > CARAFE_CONFIG_DOCUMENT_LIMIT) {
            status = RUNTIME_STATUS_LIMIT_REACHED;
            break;
        }
        char *value = strchr(line, '=');
        if (!value)
            continue;
        *value++ = '\0';
        read_setting(config, trim(line), trim(value));
    }
    if (fclose(file) != 0)
        return RUNTIME_STATUS_IO_ERROR;
    return status == RUNTIME_STATUS_NOT_FOUND ? RUNTIME_STATUS_OK : status;
}

static RuntimeStatus load_package(const char *root, CarafeConfig *config)
{
    RuntimeStatus status = read_game_path(root, config);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = package_first_line(root, "carafe/title", config->title, sizeof(config->title));
    if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND)
        return status;
    status = read_companion(root, ".wine-nx.txt", config, assign_program_setting);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = read_companion(root, ".keys.txt", config, assign_input_setting);
    if (status != RUNTIME_STATUS_OK)
        return status;
    char path[CARAFE_CONFIG_PATH_CAPACITY];
    status = companion_path(config->executable_path, ".args.txt", path, sizeof(path));
    if (status != RUNTIME_STATUS_OK)
        return status;
    char line[PACKAGE_LINE_CAPACITY];
    status = package_first_line(root, path, line, sizeof(line));
    if (status == RUNTIME_STATUS_OK)
        return parse_arguments(line, config);
    return status == RUNTIME_STATUS_NOT_FOUND ? RUNTIME_STATUS_OK : status;
}

RuntimeStatus config_load_packaged(const char *romfs_root, CarafeConfig *out_config)
{
    if (config_defaults(out_config) != RUNTIME_STATUS_OK || (romfs_root && !*romfs_root))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RuntimeStatus status = load_package(romfs_root ? romfs_root : "romfs:", out_config);
    if (status != RUNTIME_STATUS_OK)
        config_defaults(out_config);
    return status;
}
