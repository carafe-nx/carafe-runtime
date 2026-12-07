#include "overlay_menu_view.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum SettingField {
    SETTING_UNSUPPORTED, SETTING_OPTION, SETTING_FRAME_LIMIT, SETTING_VSYNC, SETTING_UPSCALING,
    SETTING_SHARPNESS, SETTING_HUD, SETTING_LSFG, SETTING_LSFG_PERFORMANCE, SETTING_LSFG_FLOW,
    SETTING_MODE, SETTING_LEFT_DEADZONE, SETTING_RIGHT_DEADZONE, SETTING_KEYBOARD_AUTO,
    SETTING_WINDOWS, SETTING_RENDERER, SETTING_LANGUAGE, SETTING_VERBOSE, SETTING_PROFILE
} SettingField;

typedef struct SettingBinding {
    SettingField field;
    const CarafeConfigOptionSpec *option;
} SettingBinding;

static SettingBinding find_binding(const CarafeSetting *setting)
{
    static const struct {
        const char *key;
        CarafeFile file;
        SettingField field;
    } bindings[] = {
        {"frame-limit", CarafeFileProgram, SETTING_FRAME_LIMIT},
        {"vsync", CarafeFileProgram, SETTING_VSYNC},
        {"upscaling", CarafeFileProgram, SETTING_UPSCALING},
        {"upscaling-sharpness", CarafeFileProgram, SETTING_SHARPNESS},
        {"dxvk-hud", CarafeFileProgram, SETTING_HUD},
        {"lsfg", CarafeFileProgram, SETTING_LSFG},
        {"lsfg-performance", CarafeFileProgram, SETTING_LSFG_PERFORMANCE},
        {"lsfg-flow", CarafeFileProgram, SETTING_LSFG_FLOW},
        {"windows", CarafeFileProgram, SETTING_WINDOWS},
        {"lang", CarafeFileProgram, SETTING_LANGUAGE},
        {"d3d", CarafeFileProgram, SETTING_RENDERER},
        {"verbose", CarafeFileProgram, SETTING_VERBOSE},
        {"profile", CarafeFileProgram, SETTING_PROFILE},
        {"input-mode", CarafeFileKeys, SETTING_MODE},
        {"left-deadzone", CarafeFileKeys, SETTING_LEFT_DEADZONE},
        {"right-deadzone", CarafeFileKeys, SETTING_RIGHT_DEADZONE},
        {"keyboard-auto", CarafeFileKeys, SETTING_KEYBOARD_AUTO},
    };
    for (size_t index = 0; index < sizeof(bindings) / sizeof(*bindings); ++index)
        if (setting->file == bindings[index].file && strcmp(setting->key, bindings[index].key) == 0)
            return (SettingBinding){bindings[index].field, NULL};
    if (setting->file != CarafeFileKeys) {
        size_t count;
        const CarafeConfigOptionSpec *options = config_option_catalog(&count);
        for (size_t index = 0; index < count; ++index)
            if (strcmp(setting->key, options[index].runtime_key) == 0)
                return (SettingBinding){SETTING_OPTION, &options[index]};
    }
    return (SettingBinding){SETTING_UNSUPPORTED, NULL};
}

static const char *const upscaling[] = {"off", "fsr", "integer"};
static const char *const windows[] = {"auto", "framebuffer", "compositor"};
static const char *const flow[] = {"0.125", "0.25", "0.5"};
static const char *const renderer[] = {"-", "wined3d", "dxvk", "dxvk+vkd3d"};
static const char *const languages[] = {
    "auto", "ru", "en", "zh-Hans", "ja", "ko", "zh-Hant", "fr", "fr-CA", "de",
    "it", "es", "es-419", "nl", "pt", "pt-BR",
};

static const char *read_choice(const char *const *values, unsigned count, unsigned index)
{
    return index < count ? values[index] : NULL;
}

static int write_choice(const char *const *values, unsigned count, const char *text)
{
    for (unsigned index = 0; index < count; ++index)
        if (values[index] && strcmp(values[index], text) == 0)
            return (int)index;
    return -1;
}

#define ARRAY_COUNT(array) (sizeof(array) / sizeof(*(array)))
#define READ_CHOICE(array, index) read_choice(array, ARRAY_COUNT(array), index)
#define WRITE_CHOICE(array, value) write_choice(array, ARRAY_COUNT(array), value)

static const char *read_field(const CarafeConfig *config, SettingBinding binding, char *buffer)
{
    const CarafeConfigGraphics *graphics = &config->graphics;
    unsigned number;
    switch (binding.field) {
    case SETTING_UNSUPPORTED: return NULL;
    case SETTING_OPTION: return config_option(config, binding.option->name);
    case SETTING_FRAME_LIMIT:
        if (!graphics->frame_rate_limit)
            return "-";
        number = graphics->frame_rate_limit;
        break;
    case SETTING_VSYNC: number = graphics->vsync; break;
    case SETTING_UPSCALING: return READ_CHOICE(upscaling, graphics->upscaling);
    case SETTING_SHARPNESS:
        snprintf(buffer, CARAFE_VALUE_SIZE, "%u%%", graphics->sharpness_percent);
        return buffer;
    case SETTING_HUD: return config_hud_expression(graphics->hud);
    case SETTING_LSFG: number = graphics->lsfg; break;
    case SETTING_LSFG_PERFORMANCE: number = graphics->lsfg_performance; break;
    case SETTING_LSFG_FLOW: return READ_CHOICE(flow, graphics->lsfg_flow);
    case SETTING_MODE: number = config->input.mode == CARAFE_CONFIG_INPUT_CONTROLLER ? 1 : 2; break;
    case SETTING_LEFT_DEADZONE: number = config->input.left_deadzone_percent; break;
    case SETTING_RIGHT_DEADZONE: number = config->input.right_deadzone_percent; break;
    case SETTING_KEYBOARD_AUTO: number = config->input.keyboard_auto; break;
    case SETTING_WINDOWS: return config->window_output == CARAFE_CONFIG_WINDOW_AUTO ? "-" :
        READ_CHOICE(windows, config->window_output);
    case SETTING_RENDERER: return READ_CHOICE(renderer, graphics->renderer);
    case SETTING_LANGUAGE: return config->language[0] ? config->language : "auto";
    case SETTING_VERBOSE: number = config->verbose; break;
    case SETTING_PROFILE: number = config->profile; break;
    default: return NULL;
    }
    snprintf(buffer, CARAFE_VALUE_SIZE, "%u", number);
    return buffer;
}

static bool write_grouped(CarafeConfig *config, SettingField field, const char *value)
{
    CarafeConfigGraphics *graphics = &config->graphics;
    int index;
    switch (field) {
    case SETTING_UPSCALING:
        index = WRITE_CHOICE(upscaling, value);
        if (index >= 0)
            graphics->upscaling = (CarafeConfigUpscaling)index;
        return index >= 0;
    case SETTING_HUD:
        for (CarafeConfigHud hud = CARAFE_CONFIG_HUD_OFF; hud < CARAFE_CONFIG_HUD_COUNT; ++hud) {
            if (strcmp(value, config_hud_expression(hud)) == 0) {
                graphics->hud = hud;
                return true;
            }
        }
        return false;
    case SETTING_LSFG_FLOW:
        index = WRITE_CHOICE(flow, value);
        if (index >= 0)
            graphics->lsfg_flow = (CarafeConfigFlow)index;
        return index >= 0;
    case SETTING_WINDOWS:
        index = WRITE_CHOICE(windows, value);
        if (index >= 0)
            config->window_output = (CarafeConfigWindowOutput)index;
        return index >= 0;
    case SETTING_RENDERER:
        index = WRITE_CHOICE(renderer, value);
        if (index >= 0)
            graphics->renderer = (CarafeConfigRenderer)index;
        return index >= 0;
    case SETTING_LANGUAGE:
        index = WRITE_CHOICE(languages, value);
        if (index >= 0)
            snprintf(config->language, sizeof(config->language), "%s", languages[index]);
        return index >= 0;
    default: return false;
    }
}

static bool write_number(CarafeConfig *config, SettingField field, const char *value)
{
    if (*value < '0' || *value > '9')
        return false;
    char *end;
    unsigned long number = strtoul(value, &end, 10);
    CarafeConfigGraphics *graphics = &config->graphics;
    if (field == SETTING_SHARPNESS) {
        if (strcmp(end, "%") != 0 || number > CARAFE_CONFIG_MAX_PERCENT)
            return false;
        graphics->sharpness_percent = (uint32_t)number;
        return true;
    }
    if (*end || number > CARAFE_CONFIG_MAX_FRAME_RATE)
        return false;
    switch (field) {
    case SETTING_FRAME_LIMIT:
        for (size_t index = 0; index < carafe_config_frame_limit_count; ++index) {
            if (carafe_config_frame_limits[index] == number) {
                graphics->frame_rate_limit = (uint32_t)number;
                return true;
            }
        }
        return false;
    case SETTING_MODE:
        if (number != 1 && number != 2)
            return false;
        config->input.mode = number == 1 ? CARAFE_CONFIG_INPUT_CONTROLLER : CARAFE_CONFIG_INPUT_KEYBOARD_MOUSE;
        return true;
    case SETTING_LEFT_DEADZONE:
    case SETTING_RIGHT_DEADZONE:
        if (number > CARAFE_CONFIG_MAX_PERCENT)
            return false;
        if (field == SETTING_LEFT_DEADZONE)
            config->input.left_deadzone_percent = (uint32_t)number;
        else
            config->input.right_deadzone_percent = (uint32_t)number;
        return true;
    default:
        if (number > 1)
            return false;
        switch (field) {
        case SETTING_VSYNC: graphics->vsync = number != 0; return true;
        case SETTING_LSFG: graphics->lsfg = number != 0; return true;
        case SETTING_LSFG_PERFORMANCE: graphics->lsfg_performance = number != 0; return true;
        case SETTING_KEYBOARD_AUTO: config->input.keyboard_auto = number != 0; return true;
        case SETTING_VERBOSE: config->verbose = number != 0; return true;
        case SETTING_PROFILE: config->profile = number != 0; return true;
        default: return false;
        }
    }
}

static RuntimeStatus write_field(CarafeConfig *config, SettingBinding binding, const char *value)
{
    if (binding.field == SETTING_OPTION)
        return config_set_option(config, binding.option->name, value && strcmp(value, "-") != 0 ? value : NULL);
    if (!value || binding.field == SETTING_UNSUPPORTED)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    if (strcmp(value, "-") == 0) {
        if (binding.field == SETTING_FRAME_LIMIT)
            value = "0";
        else if (binding.field == SETTING_WINDOWS)
            value = "auto";
    }
    return write_grouped(config, binding.field, value) || write_number(config, binding.field, value) ?
        RUNTIME_STATUS_OK : RUNTIME_STATUS_INVALID_ARGUMENT;
}

static void read_snapshot(const CarafeConfig *config, CarafeSetting *setting, int *index, char *text)
{
    char formatted[CARAFE_VALUE_SIZE];
    const char *value = read_field(config, find_binding(setting), formatted);
    *index = overlay_menu_value_index(setting, value, value != NULL);
    snprintf(text, CARAFE_VALUE_SIZE, "%s", value ? value : "");
}

static void load_chords(const CarafeConfigControllerBinding *bindings, uint32_t count, CarafeChord *out)
{
    for (uint32_t index = 0; index < count && index < CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS; ++index) {
        for (int source = 0; source < CARAFE_SOURCES; ++source) {
            if (strcmp(bindings[index].source, carafe_source_names[source]) != 0)
                continue;
            uint32_t codes = bindings[index].code_count;
            if (codes > CARAFE_CHORD_MAX)
                codes = CARAFE_CHORD_MAX;
            out[source].count = (int)codes;
            memcpy(out[source].code, bindings[index].codes, codes * sizeof(*out[source].code));
            break;
        }
    }
}

static void load_bindings(OverlayConsoleMenu *menu)
{
    const CarafeConfigInput *input = &menu->current.input;
    memset(menu->catalog->key_current, 0, sizeof(menu->catalog->key_current));
    memset(menu->catalog->pad_current, 0, sizeof(menu->catalog->pad_current));
    load_chords(input->keyboard_mapping, input->keyboard_binding_count, menu->catalog->key_current);
    load_chords(input->pad_mapping, input->pad_binding_count, menu->catalog->pad_current);
}

static bool field_supports_live_change(SettingField field)
{
    switch (field) {
    case SETTING_FRAME_LIMIT:
    case SETTING_VSYNC:
    case SETTING_UPSCALING:
    case SETTING_SHARPNESS:
    case SETTING_HUD:
    case SETTING_MODE:
    case SETTING_LEFT_DEADZONE:
    case SETTING_RIGHT_DEADZONE:
    case SETTING_KEYBOARD_AUTO:
        return true;
    default:
        return false;
    }
}

void overlay_console_menu_merge_live(const OverlayConsoleMenu *menu, CarafeConfig *config)
{
    const CarafeConfig *staged = &menu->current;
    for (int index = 0; index < menu->catalog->setting_count; ++index) {
        const CarafeSetting *setting = &menu->catalog->settings[index];
        if (!setting->now)
            continue;
        switch (find_binding(setting).field) {
        case SETTING_FRAME_LIMIT: config->graphics.frame_rate_limit = staged->graphics.frame_rate_limit; break;
        case SETTING_VSYNC: config->graphics.vsync = staged->graphics.vsync; break;
        case SETTING_UPSCALING: config->graphics.upscaling = staged->graphics.upscaling; break;
        case SETTING_SHARPNESS: config->graphics.sharpness_percent = staged->graphics.sharpness_percent; break;
        case SETTING_HUD: config->graphics.hud = staged->graphics.hud; break;
        case SETTING_MODE: config->input.mode = staged->input.mode; break;
        case SETTING_LEFT_DEADZONE: config->input.left_deadzone_percent = staged->input.left_deadzone_percent; break;
        case SETTING_RIGHT_DEADZONE: config->input.right_deadzone_percent = staged->input.right_deadzone_percent; break;
        case SETTING_KEYBOARD_AUTO: config->input.keyboard_auto = staged->input.keyboard_auto; break;
        default: break;
        }
    }
    config->input.keyboard_binding_count = staged->input.keyboard_binding_count;
    config->input.pad_binding_count = staged->input.pad_binding_count;
    memcpy(config->input.keyboard_mapping, staged->input.keyboard_mapping, sizeof(config->input.keyboard_mapping));
    memcpy(config->input.pad_mapping, staged->input.pad_mapping, sizeof(config->input.pad_mapping));
}

RuntimeStatus overlay_console_menu_create(const CarafeConfig *base, const CarafeConfig *start,
                                           CarafeCatalog *catalog, OverlayMenuFailure failure, bool restart_available,
                                           OverlayConsoleMenu **out_menu)
{
    OverlayConsoleMenu *menu = calloc(1, sizeof(*menu));
    if (!menu)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    const CarafeFailure failures[] = {
        [OVERLAY_MENU_FAILURE_NONE] = CarafeKindNone,
        [OVERLAY_MENU_FAILURE_CRASH] = CarafeKindCrash,
        [OVERLAY_MENU_FAILURE_MEMORY] = CarafeKindMemory,
        [OVERLAY_MENU_FAILURE_THREADS] = CarafeKindThreads,
    };
    menu->catalog = catalog;
    menu->base = *base;
    menu->start = *start;
    menu->current = *start;
    menu->language = overlay_ui_language_index(start->language[0] ? start->language : overlay_system_language());
    menu->group = -1;
    menu->pad_focus = STRIP_MAX;
    menu->trial = true;
    menu->restart_available = restart_available;
    menu->failure = failures[failure];
    (void)overlay_cover_load(NULL, &menu->cover);
    for (int index = 0; index < catalog->setting_count; ++index) {
        CarafeSetting *setting = &catalog->settings[index];
        char base_text[CARAFE_VALUE_SIZE];
        SettingBinding binding = find_binding(setting);
        setting->supported = binding.field != SETTING_UNSUPPORTED;
        setting->now = setting->now && field_supports_live_change(binding.field);
        read_snapshot(base, setting, &setting->base, base_text);
        read_snapshot(start, setting, &setting->start, setting->start_text);
        setting->current = setting->start;
        memcpy(setting->current_text, setting->start_text, sizeof(setting->current_text));
    }
    load_bindings(menu);
    *out_menu = menu;
    return RUNTIME_STATUS_OK;
}

void overlay_console_menu_destroy(OverlayConsoleMenu *menu)
{
    if (!menu)
        return;
    overlay_registry_close(menu);
    free(menu->registry_changes);
    overlay_cover_destroy(menu->cover);
    overlay_menu_catalog_destroy(menu->catalog);
    free(menu);
}

int overlay_menu_default_index(const CarafeSetting *setting)
{
    return setting->base >= 0 ? setting->base : overlay_menu_value_index(setting, NULL, false);
}

const char *overlay_menu_value_label(const OverlayConsoleMenu *menu, const CarafeSetting *setting)
{
    if (setting->current >= 0 && setting->current < setting->value_count)
        return overlay_menu_pick(menu, setting->values[setting->current].label);
    return setting->current_text;
}

RuntimeStatus overlay_menu_store_setting(OverlayConsoleMenu *menu, CarafeSetting *setting, int value)
{
    if (!setting->supported || value < 0 || value >= setting->value_count)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    if (setting->current == value)
        return RUNTIME_STATUS_OK;
    const char *text = setting->values[value].text;
    RuntimeStatus status = write_field(&menu->current, find_binding(setting), text);
    if (status != RUNTIME_STATUS_OK)
        return status;
    setting->current = value;
    snprintf(setting->current_text, sizeof(setting->current_text), "%s", text);
    menu->changed_live |= setting->now;
    ++menu->generation;
    return status;
}

bool overlay_menu_setting_pending(const CarafeSetting *setting)
{
    return !setting->now && (setting->current != setting->start ||
        (setting->current < 0 && strcmp(setting->current_text, setting->start_text) != 0));
}

int overlay_menu_pending_count(const OverlayConsoleMenu *menu)
{
    int count = 0;
    for (int index = 0; index < menu->catalog->setting_count; ++index)
        count += overlay_menu_setting_pending(&menu->catalog->settings[index]);
    return count + menu->registry_change_count;
}

RuntimeStatus overlay_menu_store_binding(OverlayConsoleMenu *menu)
{
    CarafeConfigInput *input = &menu->current.input;
    bool pad = menu->picker_pad;
    CarafeConfigControllerBinding *bindings = pad ? input->pad_mapping : input->keyboard_mapping;
    uint32_t *count = pad ? &input->pad_binding_count : &input->keyboard_binding_count;
    const char *source = carafe_source_names[menu->picker_source];
    uint32_t index = 0;
    while (index < *count && index < CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS &&
           strcmp(bindings[index].source, source) != 0)
        ++index;
    if (index >= CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS)
        return RUNTIME_STATUS_LIMIT_REACHED;
    if (index < *count && bindings[index].code_count == (uint32_t)menu->picker_chord.count &&
        memcmp(bindings[index].codes, menu->picker_chord.code,
               bindings[index].code_count * sizeof(*bindings[index].codes)) == 0)
        return RUNTIME_STATUS_OK;
    if (index == *count)
        ++*count;
    snprintf(bindings[index].source, sizeof(bindings[index].source), "%s", source);
    bindings[index].code_count = (uint32_t)menu->picker_chord.count;
    memcpy(bindings[index].codes, menu->picker_chord.code, bindings[index].code_count * sizeof(*bindings[index].codes));
    CarafeChord *chords = pad ? menu->catalog->pad_current : menu->catalog->key_current;
    chords[menu->picker_source] = menu->picker_chord;
    menu->changed_live = true;
    ++menu->generation;
    return RUNTIME_STATUS_OK;
}

void overlay_menu_chord_label(const OverlayConsoleMenu *menu, bool pad, const CarafeChord *chord, char *out, size_t size)
{
    if (!size)
        return;
    if (chord->count == 0) {
        snprintf(out, size, "%s", overlay_menu_strings(menu)->none);
        return;
    }
    size_t used = 0;
    out[0] = '\0';
    const CarafeKey *list = pad ? menu->catalog->pads : menu->catalog->keys;
    int count = pad ? menu->catalog->pad_count : menu->catalog->key_count;
    for (int index = 0; index < chord->count && used < size; ++index) {
        char fallback[16];
        const char *label = NULL;
        for (int key = 0; key < count && !label; ++key)
            if (list[key].code == chord->code[index])
                label = overlay_menu_pick(menu, list[key].label);
        if (!label || !*label) {
            snprintf(fallback, sizeof(fallback), "0x%x", chord->code[index]);
            label = fallback;
        }
        int written = snprintf(out + used, size - used, "%s%s", index ? " + " : "", label);
        if (written < 0)
            break;
        used += (size_t)written;
    }
}

int overlay_menu_preset_current(const CarafeCatalog* catalog, const CarafeSection* section) {
    for (int p = 0; p < section->preset_count; p++) {
        const CarafePreset* preset = &section->presets[p];
        bool all = true;
        for (int i = 0; i < preset->set_count && all; i++) {
            all = catalog->settings[preset->sets[i].setting].current == preset->sets[i].value;
        }
        if (all) {
            for (int r = 0; r < section->row_count && all; r++) {
                const CarafeRow* row = &section->rows[r];
                if (row->kind != CarafeRowSetting) {
                    continue;
                }
                const CarafeSetting* s = &catalog->settings[row->index];
                bool listed = false;
                for (int i = 0; i < preset->set_count; i++) {
                    listed |= preset->sets[i].setting == row->index;
                }
                bool counted = false;
                for (int q = 0; q < section->preset_count && !counted; q++) {
                    for (int i = 0; i < section->presets[q].set_count; i++) {
                        counted |= section->presets[q].sets[i].setting == row->index;
                    }
                }
                if (counted && !listed) {
                    all = s->current == (s->default_index >= 0 ? s->default_index : 0);
                }
            }
        }
        if (all) {
            return p;
        }
    }
    return -1;
}

RuntimeStatus overlay_menu_preset_apply(OverlayConsoleMenu *menu, const CarafePreset *preset)
{
    CarafeConfig *candidate = malloc(sizeof(*candidate));
    if (!candidate)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    *candidate = menu->current;
    RuntimeStatus status = RUNTIME_STATUS_OK;
    for (int index = 0; index < preset->set_count && status == RUNTIME_STATUS_OK; ++index) {
        const CarafeSet *entry = &preset->sets[index];
        const CarafeSetting *setting = &menu->catalog->settings[entry->setting];
        status = write_field(candidate, find_binding(setting), setting->values[entry->value].text);
    }
    if (status == RUNTIME_STATUS_OK) {
        menu->current = *candidate;
        for (int index = 0; index < preset->set_count; ++index) {
            const CarafeSet *entry = &preset->sets[index];
            CarafeSetting *setting = &menu->catalog->settings[entry->setting];
            if (setting->current != entry->value) {
                menu->changed_live |= setting->now;
                ++menu->generation;
            }
            setting->current = entry->value;
            snprintf(setting->current_text, sizeof(setting->current_text), "%s", setting->values[entry->value].text);
        }
    }
    free(candidate);
    return status;
}

RuntimeStatus overlay_menu_restore(OverlayConsoleMenu *menu, bool recommended)
{
    const CarafeConfig *snapshot = recommended ? &menu->base : &menu->start;
    CarafeConfig *candidate = malloc(sizeof(*candidate));
    if (!candidate)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    *candidate = menu->current;
    RuntimeStatus status = RUNTIME_STATUS_OK;
    for (int index = 0; index < menu->catalog->setting_count && status == RUNTIME_STATUS_OK; ++index) {
        CarafeSetting *setting = &menu->catalog->settings[index];
        if (!setting->supported || (!recommended && !overlay_menu_setting_pending(setting)))
            continue;
        char formatted[CARAFE_VALUE_SIZE];
        SettingBinding binding = find_binding(setting);
        status = write_field(candidate, binding, read_field(snapshot, binding, formatted));
    }
    if (status == RUNTIME_STATUS_OK) {
        menu->current = *candidate;
        menu->registry_change_count = 0;
        if (recommended) {
            menu->current.input = snapshot->input;
            load_bindings(menu);
            menu->changed_live = true;
        }
        for (int index = 0; index < menu->catalog->setting_count; ++index) {
            CarafeSetting *setting = &menu->catalog->settings[index];
            if (setting->supported && (recommended || overlay_menu_setting_pending(setting)))
                read_snapshot(snapshot, setting, &setting->current, setting->current_text);
        }
    }
    free(candidate);
    return status;
}
