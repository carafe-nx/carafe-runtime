#include "frontend_settings.h"
#include "graphics.h"
#include "memory.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char wide_host_variable[] = "WINE_NX_FEX_WIDE_HOST";

#if CARAFE_SWITCH_WINE_FRONTEND
extern void horizon_get_address_space_limits(void **start, void **limit);
#endif

static const char *wide_host_default(void)
{
#if CARAFE_SWITCH_WINE_FRONTEND
    void *start, *limit;
    horizon_get_address_space_limits(&start, &limit);
    return (uintptr_t)limit > MEMORY_WIDE_BASE ? "1" : "0";
#else
    return UINTPTR_MAX > UINT32_MAX ? "1" : "0";
#endif
}

#if CARAFE_ENABLE_CONFIG
static const char dll_overrides_variable[] = "WINEDLLOVERRIDES";

static bool is_fex_option(const char *name)
{
    return !strncmp(name, "FEX_", sizeof("FEX_") - 1);
}

static RuntimeStatus emit_fex_options(const CarafeConfig *config, WineFrontendEnvironmentSetting emit, void *context)
{
    size_t count;
    const CarafeConfigOptionSpec *catalog = config_option_catalog(&count);
    for (size_t index = 0; index < count; ++index) {
        const char *key = catalog[index].runtime_key;
        if (!is_fex_option(key) || config_option(config, key))
            continue;
        const char *value = config_option(config, catalog[index].name);
        if (!value)
            value = catalog[index].values[catalog[index].default_index];
        if (value) {
            RuntimeStatus status = emit(context, key, value);
            if (status != RUNTIME_STATUS_OK)
                return status;
        }
    }
    for (uint32_t index = 0; config && index < config->option_count; ++index) {
        const CarafeConfigOption *option = &config->options[index];
        if (is_fex_option(option->name)) {
            RuntimeStatus status = emit(context, option->name, option->value);
            if (status != RUNTIME_STATUS_OK)
                return status;
        }
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus set_environment_option(void *context, const char *name, const char *value)
{
    (void)context;
    return setenv(name, value, 1) ? RUNTIME_STATUS_IO_ERROR : RUNTIME_STATUS_OK;
}

static const char *renderer_dll_overrides(const CarafeConfig *config)
{
    if (!config)
        return NULL;
    for (uint32_t index = 0; index < config->environment_count; ++index) {
        if (!strcmp(config->environment[index].name, dll_overrides_variable))
            return config->environment[index].value;
    }
    switch (config->graphics.renderer) {
    case CARAFE_CONFIG_RENDERER_WINED3D: return "d3d8,d3d9,d3d10core,d3d11,dxgi=b";
    case CARAFE_CONFIG_RENDERER_DXVK: return "d3d8,d3d9,d3d10core,d3d11,dxgi=n;d3d12,d3d12core=b";
    case CARAFE_CONFIG_RENDERER_DXVK_VKD3D: return "d3d8,d3d9,d3d10core,d3d11,dxgi,d3d12,d3d12core=n";
    default: return NULL;
    }
}
#endif

static RuntimeStatus emit_compatibility_defaults(WineFrontendEnvironmentSetting emit, void *context)
{
    const struct { const char *name, *value; } defaults[] = {
        {wide_host_variable, wide_host_default()},
#if !CARAFE_ENABLE_CONFIG
        {"FEX_TSOENABLED", "0"},
        {"FEX_MULTIBLOCK", "1"},
        {"FEX_MAXINST", "1000"},
        {"FEX_SMCCHECKS", "none"},
        {"FEX_DISABLEL2CACHE", "1"},
        {"FEX_DYNAMICL1CACHE", "1"},
        {"FEX_X87REDUCEDPRECISION", "1"},
        {"FEX_VECTORTSOENABLED", "0"},
        {"FEX_MEMCPYSETTSOENABLED", "0"},
        {"FEX_HALFBARRIERTSOENABLED", "1"},
        {"FEX_STRICTINPROCESSSPLITLOCKS", "0"},
        {"FEX_KERNELUNALIGNEDATOMICBACKPATCHING", "1"},
        {"FEX_VOLATILEMETADATA", "1"},
        {"FEX_MONOHACKS", "1"},
        {"FEX_HIDEHYPERVISORBIT", "0"},
        {"FEX_SMALLTSCSCALE", "1"},
        {"FEX_HIDEHYBRID", "1"},
        {"FEX_DYNAMICL1CACHEINCREASECOUNTHEURISTIC", "250"},
        {"FEX_DYNAMICL1CACHEDECREASECOUNTHEURISTIC", "50"},
#endif
        {"FEX_X87CONVERSIONROUNDING", "1"},
        {"FEX_X87FASTSTACK", "1"},
        {"FEX_FLAGSWITHOUTFLAGM", "1"},
        {"FEX_BRIDGERETURN", "1"},
        {"FEX_JUMPTABLES", "1"},
        {"FEX_COMPACTRETURNS", "1"},
        {"FEX_SLIMRETURNPOINTS", "1"},
        {"NVK_SWITCH_CPU_WRITE_MEM_UNCACHED", "0"}
    };
    for (size_t index = 0; index < sizeof(defaults) / sizeof(*defaults); ++index) {
        const char *value = getenv(defaults[index].name);
        RuntimeStatus status = emit(context, defaults[index].name, value ? value : defaults[index].value);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus set_compatibility_default(void *context, const char *name, const char *value)
{
    (void)context;
    return setenv(name, value, 0) ? RUNTIME_STATUS_IO_ERROR : RUNTIME_STATUS_OK;
}

RuntimeStatus wine_frontend_apply_compatibility_environment(const CarafeConfig *config)
{
#if CARAFE_ENABLE_CONFIG
    if (config && (config->environment_count > CARAFE_CONFIG_MAX_ENVIRONMENT_OVERRIDES ||
                   config->option_count > CARAFE_CONFIG_MAX_OPTIONS))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
#endif
    RuntimeStatus status = emit_compatibility_defaults(set_compatibility_default, NULL);
#if CARAFE_ENABLE_CONFIG
    const char *overrides = renderer_dll_overrides(config);
    if (status == RUNTIME_STATUS_OK && overrides && setenv(dll_overrides_variable, overrides, 1))
        status = RUNTIME_STATUS_IO_ERROR;
    if (status == RUNTIME_STATUS_OK)
        status = emit_fex_options(config, set_environment_option, NULL);
    for (uint32_t index = 0; status == RUNTIME_STATUS_OK && config && index < config->environment_count; ++index) {
        const CarafeConfigEnvironmentOverride *entry = &config->environment[index];
        if ((is_fex_option(entry->name) || !strcmp(entry->name, wide_host_variable) ||
             !strcmp(entry->name, "NVK_SWITCH_CPU_WRITE_MEM_UNCACHED")) && setenv(entry->name, entry->value, 1))
            status = RUNTIME_STATUS_IO_ERROR;
    }
#else
    (void)config;
#endif
    return status;
}

#if CARAFE_ENABLE_CONFIG
typedef struct WineDxvkSettings {
    char *options;
    size_t used, capacity;
    WineFrontendEnvironmentSetting emit;
    void *context;
} WineDxvkSettings;

static RuntimeStatus emit_dxvk_setting(void *context, GraphicsDxvkTarget target, const char *name,
                                        const char *value)
{
    WineDxvkSettings *settings = context;
    if (target == GRAPHICS_DXVK_ENVIRONMENT)
        return settings->emit(settings->context, name, value);
    int length = snprintf(settings->options + settings->used, settings->capacity - settings->used,
                          "%s = %s;", name, value);
    if (length < 0 || (size_t)length >= settings->capacity - settings->used)
        return RUNTIME_STATUS_LIMIT_REACHED;
    settings->used += (size_t)length;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus emit_dxvk_options(const CarafeConfig *config, WineDxvkSettings *settings)
{
    size_t count;
    const CarafeConfigOptionSpec *catalog = config_option_catalog(&count);
    for (size_t index = 0; index < count; ++index) {
        const char *key = catalog[index].runtime_key;
        const char *value = config_option(config, catalog[index].name);
        if (!value || !strchr(key, '.') || config_option(config, key))
            continue;
        RuntimeStatus status = emit_dxvk_setting(settings, GRAPHICS_DXVK_CONFIG, key, value);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    for (uint32_t index = 0; index < config->option_count; ++index) {
        const CarafeConfigOption *option = &config->options[index];
        if (!strchr(option->name, '.'))
            continue;
        RuntimeStatus status = emit_dxvk_setting(settings, GRAPHICS_DXVK_CONFIG, option->name, option->value);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    return RUNTIME_STATUS_OK;
}
#endif

RuntimeStatus wine_frontend_emit_environment(const CarafeConfig *config,
                                             WineFrontendEnvironmentSetting emit, void *context)
{
    if (!emit)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
#if CARAFE_ENABLE_CONFIG
    if (!config) {
        RuntimeStatus status = emit_compatibility_defaults(emit, context);
        return status == RUNTIME_STATUS_OK ? emit_fex_options(NULL, emit, context) : status;
    }
    if (config->environment_count > CARAFE_CONFIG_MAX_ENVIRONMENT_OVERRIDES ||
        config->option_count > CARAFE_CONFIG_MAX_OPTIONS)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    enum { DXVK_SYSTEM_OPTIONS_RESERVE = 8,
           DXVK_OPTIONS_CAPACITY = (CARAFE_CONFIG_MAX_OPTIONS + DXVK_SYSTEM_OPTIONS_RESERVE) *
               (CARAFE_CONFIG_NAME_CAPACITY + sizeof(((CarafeConfigOption *)0)->value) + sizeof(" = ;")) };
    char *options = malloc(DXVK_OPTIONS_CAPACITY);
    if (!options)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    WineDxvkSettings settings = {options, 0, DXVK_OPTIONS_CAPACITY, emit, context};
    const GraphicsDxvkOptions defaults = {
        .shader_cache = {.enabled = true},
        .hud = config_hud_expression(config->graphics.hud),
        .frame_rate_limit = config->graphics.frame_rate_limit,
        .vsync = config->graphics.vsync
    };
    RuntimeStatus status = emit_compatibility_defaults(emit, context);
    if (status == RUNTIME_STATUS_OK && config->verbose)
        status = emit(context, "WINE_NX_VERBOSE", "1");
    const char *overrides = renderer_dll_overrides(config);
    if (status == RUNTIME_STATUS_OK && overrides)
        status = emit(context, dll_overrides_variable, overrides);
    if (status == RUNTIME_STATUS_OK)
        status = graphics_emit_system_dxvk_options(&defaults, emit_dxvk_setting, &settings);
    if (status == RUNTIME_STATUS_OK)
        status = emit_fex_options(config, emit, context);
    if (status == RUNTIME_STATUS_OK)
        status = emit_dxvk_options(config, &settings);
    if (status == RUNTIME_STATUS_OK && settings.used)
        status = emit(context, "DXVK_CONFIG", options);
    for (uint32_t index = 0; status == RUNTIME_STATUS_OK && index < config->environment_count; ++index) {
        if (strcmp(config->environment[index].name, dll_overrides_variable))
            status = emit(context, config->environment[index].name, config->environment[index].value);
    }
    free(options);
    return status;
#else
    (void)config;
    return emit_compatibility_defaults(emit, context);
#endif
}

#if CARAFE_ENABLE_CONFIG
const char *wine_frontend_locale(const char *language)
{
    static const struct { const char *configured, *locale; } languages[] = {
        {"en", "en-US"}, {"en-US", "en-US"}, {"en-GB", "en-GB"},
        {"ru", "ru-RU"}, {"ru-RU", "ru-RU"},
        {"zh-Hans", "zh-CN"}, {"zh-CN", "zh-CN"}, {"zh-Hant", "zh-TW"}, {"zh-TW", "zh-TW"},
        {"ja", "ja-JP"}, {"ja-JP", "ja-JP"}, {"ko", "ko-KR"}, {"ko-KR", "ko-KR"},
        {"fr", "fr-FR"}, {"fr-FR", "fr-FR"}, {"fr-CA", "fr-CA"}, {"de", "de-DE"}, {"de-DE", "de-DE"},
        {"it", "it-IT"}, {"it-IT", "it-IT"}, {"es", "es-ES"}, {"es-ES", "es-ES"}, {"es-MX", "es-MX"},
        {"nl", "nl-NL"}, {"nl-NL", "nl-NL"}, {"pt", "pt-PT"}, {"pt-PT", "pt-PT"}, {"pt-BR", "pt-BR"}
    };
    if (language) {
        for (size_t index = 0; index < sizeof(languages) / sizeof(*languages); ++index)
            if (!strcmp(language, languages[index].configured))
                return languages[index].locale;
    }
    return NULL;
}

static RuntimeStatus copy_pad_bindings(const CarafeConfigControllerBinding *bindings, size_t count,
                                       uint16_t (*destination)[WINDOWING_PAD_CHORD_CAPACITY], uint16_t maximum_code)
{
    if (count > CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    for (size_t index = 0; index < count; ++index) {
        const CarafeConfigControllerBinding *binding = &bindings[index];
        size_t source;
        if (windowing_pad_source_index(binding->source, &source) != RUNTIME_STATUS_OK ||
            binding->code_count > WINDOWING_PAD_CHORD_CAPACITY)
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        memset(destination[source], 0, sizeof(destination[source]));
        for (size_t code = 0; code < binding->code_count; ++code) {
            if (!binding->codes[code] || binding->codes[code] > maximum_code)
                return RUNTIME_STATUS_INVALID_ARGUMENT;
            destination[source][code] = binding->codes[code];
        }
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wine_frontend_pad_profile(const CarafeConfigInput *input, WindowingPadProfile *out_profile)
{
    if (!input || !out_profile)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    enum { LAST_KEYBOARD_MOUSE_CODE = 0x10c };
    WindowingPadProfile profile = {
        .keyboard_mouse = input->mode == CARAFE_CONFIG_INPUT_KEYBOARD_MOUSE,
        .left_deadzone = input->left_deadzone_percent, .right_deadzone = input->right_deadzone_percent,
        .gyro_mode = input->gyro_mode,
        .gyro_button = input->gyro_button,
        .gyro_joycon = input->gyro_joycon,
        .gyro_sensitivity = input->gyro_sensitivity,
        .pointer_visible = input->pointer_visible,
        .gyro_detached = input->gyro_detached
    };
    RuntimeStatus status = copy_pad_bindings(input->keyboard_mapping, input->keyboard_binding_count,
                                             profile.keyboard, LAST_KEYBOARD_MOUSE_CODE);
    if (status == RUNTIME_STATUS_OK)
        status = copy_pad_bindings(input->pad_mapping, input->pad_binding_count,
                                   profile.controller, WINDOWING_PAD_SOURCES);
    if (status == RUNTIME_STATUS_OK && input->controller_binding_count)
        status = copy_pad_bindings(input->controller_mapping, input->controller_binding_count,
                                   profile.keyboard_mouse ? profile.keyboard : profile.controller,
                                   profile.keyboard_mouse ? LAST_KEYBOARD_MOUSE_CODE : WINDOWING_PAD_SOURCES);
    if (status == RUNTIME_STATUS_OK)
        *out_profile = profile;
    return status;
}
#endif
