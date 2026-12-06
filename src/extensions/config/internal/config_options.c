#include "config_values.h"

#include <string.h>

#define OPTION(name, key, initial, ...) \
    {name, key, (const char *const[]){__VA_ARGS__}, sizeof((const char *const[]){__VA_ARGS__}) / \
     sizeof(const char *), initial}
#define FEX(name, key, initial, ...) OPTION("fex-" name, "FEX_" key, initial, __VA_ARGS__)
#define DXVK(prefix, name, ...) OPTION(prefix "-" name, prefix "." name, 0, NULL, __VA_ARGS__)
#define BOOLEAN_VALUES "True", "False"
#define AUTOMATIC_BOOLEAN "Auto", BOOLEAN_VALUES
#define MEMORY_VALUES "128", "256", "512", "768", "1024", "1536", "2048", "3072", "4096"
#define LATENCY_VALUES "0", "1", "2", "3", "4", "8", "16"
#define ANISOTROPY_VALUES "-1", "0", "2", "4", "8", "16"
#define LOD_VALUES "-2", "-1", "-0.5", "0", "0.5", "1"
#define REFRESH_VALUES "0", "30", "60", "120"

static const CarafeConfigOptionSpec catalog[] = {
    DXVK("dxvk", "maxMemoryBudget", "0", MEMORY_VALUES),
    DXVK("dxgi", "maxDeviceMemory", "0", MEMORY_VALUES),
    DXVK("dxgi", "maxSharedMemory", "0", MEMORY_VALUES),
    DXVK("d3d9", "maxAvailableMemory", MEMORY_VALUES),
    DXVK("d3d9", "textureMemory", "16", "32", "64", "100", "128", "256"),
    DXVK("dxvk", "enableMemoryDefrag", AUTOMATIC_BOOLEAN),
    DXVK("dxvk", "trackPipelineLifetime", AUTOMATIC_BOOLEAN),
    DXVK("dxgi", "maxFrameLatency", LATENCY_VALUES),
    DXVK("d3d9", "maxFrameLatency", LATENCY_VALUES),
    DXVK("dxvk", "latencySleep", AUTOMATIC_BOOLEAN),
    DXVK("dxvk", "tearFree", AUTOMATIC_BOOLEAN),
    DXVK("dxvk", "numCompilerThreads", "0", "1", "2", "3", "4", "6", "8", "12", "16"),
    DXVK("dxvk", "enableGraphicsPipelineLibrary", AUTOMATIC_BOOLEAN),
    DXVK("d3d9", "floatEmulation", AUTOMATIC_BOOLEAN, "Strict"),
    DXVK("dxvk", "lowerSinCos", AUTOMATIC_BOOLEAN),
    DXVK("d3d9", "useFP16", AUTOMATIC_BOOLEAN),
    DXVK("d3d11", "maxTessFactor", "0", "8", "16", "32", "64"),
    DXVK("d3d11", "disableMsaa", BOOLEAN_VALUES),
    DXVK("d3d11", "samplerAnisotropy", ANISOTROPY_VALUES),
    DXVK("d3d9", "samplerAnisotropy", ANISOTROPY_VALUES),
    DXVK("d3d11", "samplerLodBias", LOD_VALUES),
    DXVK("d3d9", "samplerLodBias", LOD_VALUES),
    DXVK("d3d11", "clampNegativeLodBias", BOOLEAN_VALUES),
    DXVK("d3d9", "clampNegativeLodBias", BOOLEAN_VALUES),
    DXVK("dxgi", "deferSurfaceCreation", BOOLEAN_VALUES),
    DXVK("d3d9", "deferSurfaceCreation", BOOLEAN_VALUES),
    DXVK("d3d9", "forceAspectRatio", "\"\"", "\"16:9\"", "\"4:3\"", "\"16:10\""),
    DXVK("dxgi", "forceRefreshRate", REFRESH_VALUES),
    DXVK("d3d9", "forceRefreshRate", REFRESH_VALUES),
    DXVK("d3d9", "modeCountCompatibility", BOOLEAN_VALUES),
    DXVK("d3d11", "cachedDynamicResources", "\"\"", "\"v\"", "\"i\"", "\"c\"", "\"r\"", "\"vi\"", "\"a\""),
    DXVK("d3d9", "deviceLocalConstantBuffers", AUTOMATIC_BOOLEAN),
    DXVK("d3d9", "cachedWriteOnlyBuffers", BOOLEAN_VALUES),
    DXVK("d3d9", "allowDirectBufferMapping", BOOLEAN_VALUES),
    DXVK("d3d11", "disableDirectImageMapping", BOOLEAN_VALUES),
    DXVK("d3d11", "enableContextLock", BOOLEAN_VALUES),
    DXVK("d3d11", "exposeDriverCommandLists", BOOLEAN_VALUES),
    DXVK("d3d11", "forceComputeLdsBarriers", BOOLEAN_VALUES),
    DXVK("d3d11", "forceComputeUavBarriers", BOOLEAN_VALUES),
    DXVK("d3d9", "lenientClear", BOOLEAN_VALUES),
    DXVK("d3d9", "forceSamplerTypeSpecConstants", BOOLEAN_VALUES),
    DXVK("dxvk", "enableDescriptorBuffer", AUTOMATIC_BOOLEAN),
    DXVK("dxvk", "enableDescriptorHeap", AUTOMATIC_BOOLEAN),
    DXVK("dxvk", "enableUnifiedImageLayouts", BOOLEAN_VALUES),
    DXVK("dxvk", "enableImplicitResolves", BOOLEAN_VALUES),
    DXVK("dxvk", "useRawSsbo", AUTOMATIC_BOOLEAN),
    DXVK("d3d11", "maxFeatureLevel", "9_1", "9_2", "9_3", "10_0", "10_1", "11_0", "11_1"),
    DXVK("dxgi", "hideNvidiaGpu", AUTOMATIC_BOOLEAN),
    DXVK("dxgi", "hideNvkGpu", AUTOMATIC_BOOLEAN),
    DXVK("d3d9", "hideNvidiaGpu", AUTOMATIC_BOOLEAN),
    DXVK("d3d9", "hideNvkGpu", AUTOMATIC_BOOLEAN),
    DXVK("dxvk", "shaderCompilationMethod", "\"async\"", "\"none\"", "\"dyasync\""),
    DXVK("dxvk", "skipRedundantPipelineBinds", BOOLEAN_VALUES),
    DXVK("dxvk", "frameRateMethod", "\"deviation\"", "\"reactive\"", "\"timeline\""),
    DXVK("dxvk", "frameRatePacing", "\"sleep\"", "\"sliced\"", "\"spin\"", "\"precise\""),
    FEX("tso", "TSOENABLED", 0, "0", "1"),
    FEX("x87", "X87REDUCEDPRECISION", 1, "0", "1"),
    FEX("smc", "SMCCHECKS", 0, "none", "mtrack", "full"),
    FEX("maxinst", "MAXINST", 2, "250", "500", "1000", "2500", "5000", "10000", "20000"),
    FEX("multiblock", "MULTIBLOCK", 1, "0", "1"),
    FEX("l2", "DISABLEL2CACHE", 0, "1", "0"),
    FEX("l1", "DYNAMICL1CACHE", 1, "0", "1"),
    FEX("vector-tso", "VECTORTSOENABLED", 0, "0", "1"),
    FEX("memcpy-tso", "MEMCPYSETTSOENABLED", 0, "0", "1"),
    FEX("half-barrier", "HALFBARRIERTSOENABLED", 1, "0", "1"),
    FEX("split-locks", "STRICTINPROCESSSPLITLOCKS", 0, "0", "1"),
    FEX("unaligned", "KERNELUNALIGNEDATOMICBACKPATCHING", 1, "0", "1"),
    FEX("volatile", "VOLATILEMETADATA", 1, "0", "1"),
    FEX("mono", "MONOHACKS", 1, "0", "1"),
    FEX("hypervisor", "HIDEHYPERVISORBIT", 0, "0", "1"),
    FEX("small-tsc", "SMALLTSCSCALE", 1, "0", "1"),
    FEX("hybrid", "HIDEHYBRID", 1, "0", "1"),
    FEX("l1-increase", "DYNAMICL1CACHEINCREASECOUNTHEURISTIC", 2, "50", "100", "250", "500", "1000"),
    FEX("l1-decrease", "DYNAMICL1CACHEDECREASECOUNTHEURISTIC", 2, "10", "25", "50", "100", "200"),
    FEX("call-cache", "INDIRECTCALLCACHE", 0, "0", "1"),
    FEX("x87-single", "X87SINGLEPRECISION", 0, "0", "1"),
    OPTION("orchestrator", "orchestrator", 1, "0", "1"),
    OPTION("large-pages", "large-pages", 0, "0", "1")
};

enum { OPTION_COUNT = sizeof(catalog) / sizeof(catalog[0]) };
_Static_assert((int)OPTION_COUNT <= (int)CARAFE_CONFIG_MAX_OPTIONS, "config option capacity");

const CarafeConfigOptionSpec *config_option_catalog(size_t *out_count)
{
    if (out_count)
        *out_count = OPTION_COUNT;
    return catalog;
}

const CarafeConfigOptionSpec *config_find_option_spec(const char *name)
{
    if (name) {
        for (size_t index = 0; index < OPTION_COUNT; ++index) {
            if (strcmp(catalog[index].name, name) == 0)
                return &catalog[index];
        }
    }
    return NULL;
}

bool config_option_value_valid(const CarafeConfigOptionSpec *specification, const char *value)
{
    if (!specification || !value)
        return false;
    for (size_t index = 0; index < specification->value_count; ++index) {
        if (specification->values[index] && strcmp(specification->values[index], value) == 0)
            return true;
    }
    return false;
}

bool config_backend_option_valid(const char *name, const char *value)
{
    static const char *const prefixes[] = {"dxvk.", "dxgi.", "d3d8.", "d3d9.", "d3d11.", "FEX_"};
    if (!name || strlen(name) >= CARAFE_CONFIG_NAME_CAPACITY)
        return false;
    for (size_t index = 0; index < sizeof(prefixes) / sizeof(*prefixes); ++index) {
        size_t length = strlen(prefixes[index]);
        if (strncmp(name, prefixes[index], length) || !name[length])
            continue;
        const char *suffix = name + length;
        if (suffix[strspn(suffix, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_")])
            return false;
        return !value || (strlen(value) < sizeof(((CarafeConfigOption *)0)->value) &&
                          !strpbrk(value, "\r\n;"));
    }
    return false;
}

RuntimeStatus config_set_option(CarafeConfig *config, const char *name, const char *value)
{
    const CarafeConfigOptionSpec *specification = config_find_option_spec(name);
    if (!config || (specification ? value && !config_option_value_valid(specification, value) :
                                   !config_backend_option_valid(name, value)) ||
        config->option_count > CARAFE_CONFIG_MAX_OPTIONS)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    uint32_t index = 0;
    while (index < config->option_count && strcmp(config->options[index].name, name) != 0)
        ++index;
    if (!value) {
        if (index < config->option_count) {
            --config->option_count;
            memmove(&config->options[index], &config->options[index + 1],
                    (config->option_count - index) * sizeof(config->options[0]));
            config->options[config->option_count] = (CarafeConfigOption){0};
        }
        return RUNTIME_STATUS_OK;
    }
    if (index == CARAFE_CONFIG_MAX_OPTIONS)
        return RUNTIME_STATUS_LIMIT_REACHED;
    CarafeConfigOption option = {0};
    strcpy(option.name, name);
    strcpy(option.value, value);
    config->options[index] = option;
    if (index == config->option_count)
        ++config->option_count;
    return RUNTIME_STATUS_OK;
}
