#include "config.h"
#include "overlay_menu_view.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __SWITCH__
#include "file_system.h"

RuntimeStatus overlay_settings_load_startup_base(CarafeConfig *config)
{
    FILE *package = fopen(CARAFE_CONFIG_PACKAGED_PATH, "rb");
    RuntimeStatus status;
    if (package) {
        char *document = malloc(CARAFE_CONFIG_DOCUMENT_LIMIT + 1);
        if (!document) {
            fclose(package);
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        }
        size_t length = fread(document, 1, CARAFE_CONFIG_DOCUMENT_LIMIT + 1, package);
        bool read_failed = ferror(package) != 0;
        if (fclose(package) != 0 || read_failed)
            status = RUNTIME_STATUS_IO_ERROR;
        else
            status = config_parse(document, length, config);
        free(document);
    } else if (errno == ENOENT) {
        status = config_load_packaged(NULL, config);
        if (status == RUNTIME_STATUS_NOT_FOUND)
            status = config_load(CARAFE_CONFIG_FILENAME, config);
    } else {
        status = errno == EACCES || errno == EPERM ? RUNTIME_STATUS_PERMISSION_DENIED : RUNTIME_STATUS_IO_ERROR;
    }
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = file_system_mount_title_save(false);
    if (status == RUNTIME_STATUS_OK)
        return config_import_legacy("save:", config, NULL);
    return status == RUNTIME_STATUS_NOT_FOUND || status == RUNTIME_STATUS_NOT_SUPPORTED ? RUNTIME_STATUS_OK : status;
}
#endif

typedef enum MenuSetting {
    MENU_APPLY,
    MENU_DISCARD,
    MENU_FRAME_LIMIT,
    MENU_VSYNC,
    MENU_UPSCALING,
    MENU_SHARPNESS,
    MENU_HUD,
    MENU_LSFG,
    MENU_LSFG_PERFORMANCE,
    MENU_LSFG_FLOW,
    MENU_INPUT_MODE,
    MENU_LEFT_DEADZONE,
    MENU_RIGHT_DEADZONE,
    MENU_KEYBOARD_AUTO,
    MENU_LANGUAGE,
    MENU_WINDOWS,
    MENU_VERBOSE,
    MENU_PROFILE,
    MENU_TYPED_COUNT
} MenuSetting;

enum {
    MENU_LABEL_CAPACITY = 144,
    MENU_MAX_ROWS = MENU_TYPED_COUNT + CARAFE_CONFIG_MAX_OPTIONS,
    MENU_SHARPNESS_STEP = 20
};

struct OverlaySettingsMenu {
    OverlayConsoleMenu *console;
    CarafeConfig config;
    size_t count;
    size_t selected;
    const CarafeConfigOptionSpec *options[MENU_MAX_ROWS];
    MenuSetting settings[MENU_MAX_ROWS];
    char labels[MENU_MAX_ROWS][MENU_LABEL_CAPACITY];
    const char *items[MENU_MAX_ROWS];
};

static const char *const flags[] = {"Off", "On"};
static const char *const upscaling_labels[] = {"Bilinear", "FSR 1.0", "Integer"};
static const char *const hud_labels[] = {"Off", "FPS", "Compact", "Full"};
static const char *const flow_labels[] = {"Eighth", "Quarter", "Half"};
static const char *const input_labels[] = {"Controller", "Keyboard and mouse"};
static const char *const window_labels[] = {"Auto", "Framebuffer", "Compositor"};
static const char *const languages[] = {
    "auto", "en", "ru", "zh-Hans", "ja", "ko", "zh-Hant", "fr", "fr-CA", "de",
    "it", "es", "es-419", "nl", "pt", "pt-BR"
};
static const uint32_t deadzones[] = {0, 2, 5, 8, 10, 15, 20, 25};

static uint32_t cycle_index(uint32_t value, uint32_t count, bool forward)
{
    if (value >= count)
        return 0;
    if (forward)
        return value + 1 == count ? 0 : value + 1;
    return value == 0 ? count - 1 : value - 1;
}

static uint32_t cycle_number(uint32_t value, const uint32_t *choices, uint32_t count, bool forward)
{
    uint32_t index = 0;
    while (index < count && choices[index] != value)
        ++index;
    return choices[cycle_index(index, count, forward)];
}

static void change_language(CarafeConfig *config, bool forward)
{
    const uint32_t count = sizeof(languages) / sizeof(languages[0]);
    uint32_t index = 0;
    while (index < count && strcmp(languages[index], config->language) != 0)
        ++index;
    strcpy(config->language, languages[cycle_index(index, count, forward)]);
}

static void change_controls(CarafeConfig *config, MenuSetting setting, bool forward)
{
    const uint32_t deadzone_count = sizeof(deadzones) / sizeof(deadzones[0]);
    switch (setting) {
    case MENU_INPUT_MODE:
        config->input.mode = config->input.mode == CARAFE_CONFIG_INPUT_CONTROLLER
            ? CARAFE_CONFIG_INPUT_KEYBOARD_MOUSE : CARAFE_CONFIG_INPUT_CONTROLLER;
        break;
    case MENU_LEFT_DEADZONE:
        config->input.left_deadzone_percent = cycle_number(config->input.left_deadzone_percent, deadzones,
                                                            deadzone_count, forward);
        break;
    case MENU_RIGHT_DEADZONE:
        config->input.right_deadzone_percent = cycle_number(config->input.right_deadzone_percent, deadzones,
                                                             deadzone_count, forward);
        break;
    case MENU_KEYBOARD_AUTO:
        config->input.keyboard_auto = !config->input.keyboard_auto;
        break;
    default:
        break;
    }
}

static void change_setting(CarafeConfig *config, MenuSetting setting, bool forward)
{
    CarafeConfigGraphics *graphics = &config->graphics;
    switch (setting) {
    case MENU_FRAME_LIMIT:
        graphics->frame_rate_limit = cycle_number(graphics->frame_rate_limit, carafe_config_frame_limits,
                                                   (uint32_t)carafe_config_frame_limit_count, forward);
        break;
    case MENU_VSYNC: graphics->vsync = !graphics->vsync; break;
    case MENU_UPSCALING:
        graphics->upscaling = (CarafeConfigUpscaling)cycle_index(graphics->upscaling,
                                                                 CARAFE_CONFIG_UPSCALING_COUNT, forward);
        break;
    case MENU_SHARPNESS:
        graphics->sharpness_percent = MENU_SHARPNESS_STEP *
            cycle_index(graphics->sharpness_percent / MENU_SHARPNESS_STEP,
                        CARAFE_CONFIG_MAX_PERCENT / MENU_SHARPNESS_STEP + 1, forward);
        break;
    case MENU_HUD:
        graphics->hud = (CarafeConfigHud)cycle_index(graphics->hud, CARAFE_CONFIG_HUD_COUNT, forward);
        break;
    case MENU_LSFG: graphics->lsfg = !graphics->lsfg; break;
    case MENU_LSFG_PERFORMANCE: graphics->lsfg_performance = !graphics->lsfg_performance; break;
    case MENU_LSFG_FLOW:
        graphics->lsfg_flow = (CarafeConfigFlow)cycle_index(graphics->lsfg_flow, CARAFE_CONFIG_FLOW_COUNT, forward);
        break;
    case MENU_LANGUAGE: change_language(config, forward); break;
    case MENU_WINDOWS:
        config->window_output = (CarafeConfigWindowOutput)cycle_index(config->window_output,
                                                                       CARAFE_CONFIG_WINDOW_COUNT, forward);
        break;
    case MENU_VERBOSE: config->verbose = !config->verbose; break;
    case MENU_PROFILE: config->profile = !config->profile; break;
    default: change_controls(config, setting, forward); break;
    }
}

static const char *get_option_value(const CarafeConfig *config, const CarafeConfigOptionSpec *option)
{
    const char *explicit_value = config_option(config, option->name);
    return explicit_value ? explicit_value : option->values[option->default_index];
}

static RuntimeStatus change_option(CarafeConfig *config, const CarafeConfigOptionSpec *option, bool forward)
{
    const char *current = get_option_value(config, option);
    uint32_t index = 0;
    if (current) {
        while (index < option->value_count && (!option->values[index] || strcmp(current, option->values[index]) != 0))
            ++index;
    }
    const char *value = option->values[cycle_index(index, (uint32_t)option->value_count, forward)];
    return config_set_option(config, option->name, value);
}

static bool setting_visible(const CarafeConfig *config, MenuSetting setting)
{
    if (setting == MENU_SHARPNESS)
        return config->graphics.upscaling == CARAFE_CONFIG_UPSCALING_FSR;
    if (setting == MENU_LSFG_PERFORMANCE || setting == MENU_LSFG_FLOW)
        return config->graphics.lsfg;
    return true;
}

static const char *choice_label(const char *const *labels, unsigned count, unsigned index)
{
    return index < count ? labels[index] : "?";
}

#define CHOICE_LABEL(labels, index) choice_label(labels, sizeof(labels) / sizeof((labels)[0]), index)

static void format_setting(const CarafeConfig *config, MenuSetting setting, char *label, size_t capacity)
{
    static const char *const titles[MENU_TYPED_COUNT] = {
        [MENU_APPLY] = "Apply settings and resume", [MENU_DISCARD] = "Discard changes and resume",
        [MENU_FRAME_LIMIT] = "Frame limit", [MENU_VSYNC] = "VSync", [MENU_UPSCALING] = "Upscaling",
        [MENU_SHARPNESS] = "FSR sharpness", [MENU_HUD] = "HUD", [MENU_LSFG] = "Frame generation",
        [MENU_LSFG_PERFORMANCE] = "Frame generation performance", [MENU_LSFG_FLOW] = "Optical flow",
        [MENU_INPUT_MODE] = "Input mode", [MENU_LEFT_DEADZONE] = "Left stick deadzone",
        [MENU_RIGHT_DEADZONE] = "Right stick deadzone", [MENU_KEYBOARD_AUTO] = "Automatic keyboard",
        [MENU_LANGUAGE] = "Language", [MENU_WINDOWS] = "Window output", [MENU_VERBOSE] = "Verbose traces",
        [MENU_PROFILE] = "Profiler"
    };
    const CarafeConfigGraphics *graphics = &config->graphics;
    const CarafeConfigInput *input = &config->input;
    const char *value = NULL;
    char number[sizeof("4294967295%")];
    switch (setting) {
    case MENU_FRAME_LIMIT:
        if (graphics->frame_rate_limit) {
            snprintf(number, sizeof(number), "%" PRIu32, graphics->frame_rate_limit);
            value = number;
        } else {
            value = "Unlimited";
        }
        break;
    case MENU_VSYNC: value = flags[graphics->vsync]; break;
    case MENU_UPSCALING: value = CHOICE_LABEL(upscaling_labels, graphics->upscaling); break;
    case MENU_SHARPNESS:
        snprintf(number, sizeof(number), "%" PRIu32 "%%", graphics->sharpness_percent);
        value = number;
        break;
    case MENU_HUD: value = CHOICE_LABEL(hud_labels, graphics->hud); break;
    case MENU_LSFG: value = flags[graphics->lsfg]; break;
    case MENU_LSFG_PERFORMANCE: value = flags[graphics->lsfg_performance]; break;
    case MENU_LSFG_FLOW: value = CHOICE_LABEL(flow_labels, graphics->lsfg_flow); break;
    case MENU_INPUT_MODE: value = CHOICE_LABEL(input_labels, input->mode); break;
    case MENU_LEFT_DEADZONE:
    case MENU_RIGHT_DEADZONE: {
        uint32_t deadzone = setting == MENU_LEFT_DEADZONE ? input->left_deadzone_percent : input->right_deadzone_percent;
        snprintf(number, sizeof(number), "%" PRIu32 "%%", deadzone);
        value = number;
        break;
    }
    case MENU_KEYBOARD_AUTO: value = flags[input->keyboard_auto]; break;
    case MENU_LANGUAGE: value = config->language[0] ? config->language : "Auto"; break;
    case MENU_WINDOWS: value = CHOICE_LABEL(window_labels, config->window_output); break;
    case MENU_VERBOSE: value = flags[config->verbose]; break;
    case MENU_PROFILE: value = flags[config->profile]; break;
    default: break;
    }
    snprintf(label, capacity, "%s%s%s", titles[setting], value ? "  " : "", value ? value : "");
}

static bool option_is_enabled(const CarafeConfig *config, const char *name, bool default_enabled)
{
    const char *value = config_option(config, name);
    return value ? strcmp(value, "1") == 0 : default_enabled;
}

static bool option_visible(const CarafeConfig *config, const CarafeConfigOptionSpec *option)
{
    const char *name = option->name;
    if (strcmp(name, "fex-vector-tso") == 0 || strcmp(name, "fex-memcpy-tso") == 0 ||
        strcmp(name, "fex-half-barrier") == 0)
        return option_is_enabled(config, "fex-tso", false);
    if (strcmp(name, "fex-l1-increase") == 0 || strcmp(name, "fex-l1-decrease") == 0)
        return option_is_enabled(config, "fex-l1", true);
    return true;
}

static void rebuild_menu(OverlaySettingsMenu *menu)
{
    menu->count = 0;
    for (MenuSetting setting = MENU_APPLY; setting < MENU_TYPED_COUNT; ++setting) {
        if (!setting_visible(&menu->config, setting))
            continue;
        size_t row = menu->count++;
        menu->settings[row] = setting;
        menu->options[row] = NULL;
        menu->items[row] = menu->labels[row];
        format_setting(&menu->config, setting, menu->labels[row], sizeof(menu->labels[row]));
    }
    size_t count;
    const CarafeConfigOptionSpec *catalog = config_option_catalog(&count);
    for (size_t index = 0; index < count; ++index) {
        const CarafeConfigOptionSpec *option = &catalog[index];
        if (!option_visible(&menu->config, option))
            continue;
        size_t row = menu->count++;
        const char *value = get_option_value(&menu->config, option);
        menu->options[row] = option;
        menu->settings[row] = MENU_TYPED_COUNT;
        menu->items[row] = menu->labels[row];
        snprintf(menu->labels[row], sizeof(menu->labels[row]), "%s  %s", option->runtime_key, value ? value : "Default");
    }
    if (menu->selected >= menu->count)
        menu->selected = menu->count - 1;
}

static bool config_valid(const CarafeConfig *config)
{
    return config && config->option_count <= CARAFE_CONFIG_MAX_OPTIONS &&
        memchr(config->language, '\0', sizeof(config->language)) &&
        memchr(config->title, '\0', sizeof(config->title));
}

static RuntimeStatus make_console(const CarafeConfig *base, const CarafeConfig *start, CarafeCatalog *catalog,
                                  OverlayMenuFailure failure, bool restart_available, OverlaySettingsMenu **out_menu)
{
    OverlaySettingsMenu *menu = calloc(1, sizeof(*menu));
    if (!menu) {
        overlay_menu_catalog_destroy(catalog);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    RuntimeStatus status = overlay_console_menu_create(base, start, catalog, failure, restart_available, &menu->console);
    if (status != RUNTIME_STATUS_OK) {
        free(menu);
        overlay_menu_catalog_destroy(catalog);
        return status;
    }
    *out_menu = menu;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus overlay_settings_menu_create_catalog(const CarafeConfig *base, const CarafeConfig *start,
                                                     const char *catalog_text, size_t catalog_length,
                                                     OverlayMenuFailure failure, OverlaySettingsMenu **out_menu)
{
    if (!out_menu || !config_valid(base) || !config_valid(start) || (unsigned)failure > OVERLAY_MENU_FAILURE_THREADS)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_menu = NULL;
    CarafeCatalog *catalog;
    RuntimeStatus status = overlay_menu_catalog_parse(catalog_text, catalog_length, &catalog);
    return status == RUNTIME_STATUS_OK ? make_console(base, start, catalog, failure, true, out_menu) : status;
}

RuntimeStatus overlay_settings_menu_create(const CarafeConfig *config, OverlaySettingsMenu **out_menu)
{
    if (!out_menu || !config_valid(config))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_menu = NULL;
#ifdef __SWITCH__
    CarafeCatalog *catalog;
    RuntimeStatus status = overlay_menu_catalog_load(&catalog);
    if (status == RUNTIME_STATUS_OUT_OF_MEMORY)
        return status;
    if (status == RUNTIME_STATUS_OK) {
        CarafeConfig *base = malloc(sizeof(*base));
        if (!base) {
            overlay_menu_catalog_destroy(catalog);
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        }
        status = overlay_settings_load_startup_base(base);
        if (status == RUNTIME_STATUS_OK)
            status = make_console(base, config, catalog, OVERLAY_MENU_FAILURE_NONE, false, out_menu);
        else
            overlay_menu_catalog_destroy(catalog);
        free(base);
        return status;
    }
#endif
    *out_menu = calloc(1, sizeof(**out_menu));
    if (!*out_menu)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    (*out_menu)->config = *config;
    rebuild_menu(*out_menu);
    return RUNTIME_STATUS_OK;
}

void overlay_settings_menu_destroy(OverlaySettingsMenu *menu)
{
    if (menu)
        overlay_console_menu_destroy(menu->console);
    free(menu);
}

RuntimeStatus overlay_settings_menu_input(OverlaySettingsMenu *menu, OverlayMenuCommand command,
                                            OverlayMenuAction *out_action)
{
    if (!menu || !out_action || (unsigned)command > OVERLAY_MENU_EDIT_COMMAND)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (menu->console)
        return overlay_console_menu_input(menu->console, command, out_action);
    *out_action = OVERLAY_MENU_CONTINUE;
    if (command == OVERLAY_MENU_CANCEL || command == OVERLAY_MENU_DISCARD_COMMAND) {
        *out_action = OVERLAY_MENU_DISCARD;
        return RUNTIME_STATUS_OK;
    }
    if (command == OVERLAY_MENU_UP || command == OVERLAY_MENU_DOWN) {
        menu->selected = cycle_index((uint32_t)menu->selected, (uint32_t)menu->count, command == OVERLAY_MENU_DOWN);
        return RUNTIME_STATUS_OK;
    }
    if (command > OVERLAY_MENU_CANCEL)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    MenuSetting setting = menu->settings[menu->selected];
    if (setting == MENU_APPLY || setting == MENU_DISCARD) {
        if (command == OVERLAY_MENU_CONFIRM)
            *out_action = setting == MENU_APPLY ? OVERLAY_MENU_APPLY : OVERLAY_MENU_DISCARD;
        return RUNTIME_STATUS_OK;
    }
    bool forward = command != OVERLAY_MENU_PREVIOUS_VALUE;
    const CarafeConfigOptionSpec *option = menu->options[menu->selected];
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (option)
        status = change_option(&menu->config, option, forward);
    else
        change_setting(&menu->config, setting, forward);
    if (status == RUNTIME_STATUS_OK)
        rebuild_menu(menu);
    return status;
}

const CarafeConfig *overlay_settings_menu_config(const OverlaySettingsMenu *menu)
{
    return menu ? (menu->console ? &menu->console->current : &menu->config) : NULL;
}

RuntimeStatus overlay_settings_menu_merge_live(const OverlaySettingsMenu *menu, CarafeConfig *config)
{
    if (!menu || !config)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (!menu->console)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    overlay_console_menu_merge_live(menu->console, config);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus overlay_settings_menu_render(const OverlaySettingsMenu *menu, OverlayFont *font,
                                             OverlaySurface *surface)
{
    if (!menu)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (menu->console)
        return overlay_console_menu_render(menu->console, font, surface);
    overlay_font_select_language(font, menu->config.language[0] ? menu->config.language : overlay_system_language());
    return overlay_render_menu_with_font(surface, font, "Carafe settings", menu->items, menu->count, menu->selected);
}


RuntimeStatus overlay_settings_menu_touch(OverlaySettingsMenu *menu, int x, int y, OverlayMenuAction *out_action)
{
    if (!menu || !out_action)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_action = OVERLAY_MENU_CONTINUE;
    return menu->console ? overlay_console_menu_touch(menu->console, x, y, out_action) : RUNTIME_STATUS_NOT_SUPPORTED;
}

const CarafeConfig *overlay_settings_menu_start(const OverlaySettingsMenu *menu)
{
    return menu && menu->console ? &menu->console->start : NULL;
}

RuntimeStatus overlay_settings_menu_attach_registry(OverlaySettingsMenu *menu, RegistryStore *store,
                                                     uint64_t local_machine, uint64_t current_user)
{
    if (!menu || !store || !local_machine || !current_user)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (!menu->console)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    if (menu->console->registry)
        return RUNTIME_STATUS_ALREADY_EXISTS;
    menu->console->registry = store;
    menu->console->roots[CARAFE_REG_HIVE_MACHINE] = local_machine;
    menu->console->roots[CARAFE_REG_HIVE_USER] = current_user;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus overlay_settings_menu_apply_registry(OverlaySettingsMenu *menu)
{
    if (!menu)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return menu->console && menu->console->registry ? overlay_registry_apply(menu->console) :
        RUNTIME_STATUS_NOT_SUPPORTED;
}

RuntimeStatus overlay_settings_menu_pad(OverlaySettingsMenu *menu, unsigned held, int stick_x, int stick_y,
                                          uint64_t now_ns, OverlayMenuAction *out_action)
{
    if (!menu || !out_action)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_action = OVERLAY_MENU_CONTINUE;
    return menu->console ? overlay_console_menu_pad(menu->console, held, stick_x, stick_y, now_ns, out_action) :
        RUNTIME_STATUS_NOT_SUPPORTED;
}
