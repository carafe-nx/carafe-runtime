#include "graphics_internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

enum { MAX_UINT32_DECIMAL_LENGTH = 10 };

typedef struct DxvkSetting {
    GraphicsDxvkTarget target;
    const char *name;
    const char *value;
} DxvkSetting;

RuntimeStatus graphics_configure_shader_cache(RuntimeContext *runtime, const GraphicsShaderCache *cache)
{
    if (!cache || (cache->mesa_directory && !*cache->mesa_directory))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    GraphicsEngine *engine;
    RuntimeStatus status = graphics_lock(runtime, &engine);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (engine->native_window || engine->memory_exports)
        status = RUNTIME_STATUS_BUSY;
    else if (!engine->backend.configure_shader_cache)
        status = RUNTIME_STATUS_NOT_SUPPORTED;
    else
        status = engine->backend.configure_shader_cache(engine->backend_context, cache);
    graphics_unlock();
    return status;
}

RuntimeStatus graphics_emit_system_dxvk_options(const GraphicsDxvkOptions *options,
                                                 GraphicsDxvkSetting emit, void *context)
{
    if (!options || !emit || (options->config_file && !*options->config_file) ||
        (options->shader_cache.dxvk_directory && !*options->shader_cache.dxvk_directory))
        return RUNTIME_STATUS_INVALID_ARGUMENT;

    char rate_limit[MAX_UINT32_DECIMAL_LENGTH + 1];
    int length = snprintf(rate_limit, sizeof(rate_limit), "%" PRIu32, options->frame_rate_limit);
    if (length < 0 || (size_t)length >= sizeof(rate_limit))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    const char *interval = options->vsync ? "1" : "0";
    const char *hud = options->hud && *options->hud ? options->hud : "0";
    const char *limit = options->frame_rate_limit ? rate_limit : NULL;
    const DxvkSetting settings[] = {
        {GRAPHICS_DXVK_ENVIRONMENT, "DXVK_CONFIG_FILE", options->config_file},
        {GRAPHICS_DXVK_ENVIRONMENT, "DXVK_HUD", hud},
        {GRAPHICS_DXVK_ENVIRONMENT, "DXVK_SHADER_CACHE", options->shader_cache.enabled ? "1" : "0"},
        {GRAPHICS_DXVK_ENVIRONMENT, "DXVK_SHADER_CACHE_PATH", options->shader_cache.dxvk_directory},
        {GRAPHICS_DXVK_CONFIG, "dxgi.syncInterval", interval},
        {GRAPHICS_DXVK_CONFIG, "d3d9.presentInterval", interval},
        {GRAPHICS_DXVK_CONFIG, "dxvk.enableDescriptorBuffer", strcmp(hud, "0") ? "False" : NULL},
        {GRAPHICS_DXVK_CONFIG, "dxgi.maxFrameRate", limit},
        {GRAPHICS_DXVK_CONFIG, "d3d9.maxFrameRate", limit},
        {GRAPHICS_DXVK_CONFIG, "dxvk.maxFrameRate", limit}
    };
    for (size_t index = 0; index < sizeof(settings) / sizeof(*settings); ++index) {
        if (settings[index].value) {
            RuntimeStatus status = emit(context, settings[index].target, settings[index].name, settings[index].value);
            if (status != RUNTIME_STATUS_OK)
                return status;
        }
    }
    return RUNTIME_STATUS_OK;
}

const char *graphics_system_dxvk_manifest_key(void)
{
    return "system-dxvk";
}
