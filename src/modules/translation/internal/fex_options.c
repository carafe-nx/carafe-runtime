#include <string.h>

#include "translation.h"

enum { FEX_OPTION_MAX_VALUES = 7 };

typedef struct FexOption {
    const char *name;
    unsigned int default_choice;
    const char *values[FEX_OPTION_MAX_VALUES];
} FexOption;

static const FexOption options[] = {
    {"FEX_TSOENABLED", 0, {"0", "1"}},
    {"FEX_MULTIBLOCK", 1, {"0", "1"}},
    {"FEX_MAXINST", 2, {"250", "500", "1000", "2500", "5000", "10000", "20000"}},
    {"FEX_SMCCHECKS", 0, {"none", "mtrack", "full"}},
    {"FEX_DISABLEL2CACHE", 1, {"0", "1"}},
    {"FEX_DYNAMICL1CACHE", 1, {"0", "1"}},
    {"FEX_X87REDUCEDPRECISION", 1, {"0", "1"}},
    {"FEX_VECTORTSOENABLED", 0, {"0", "1"}},
    {"FEX_MEMCPYSETTSOENABLED", 0, {"0", "1"}},
    {"FEX_HALFBARRIERTSOENABLED", 1, {"0", "1"}},
    {"FEX_STRICTINPROCESSSPLITLOCKS", 0, {"0", "1"}},
    {"FEX_KERNELUNALIGNEDATOMICBACKPATCHING", 1, {"0", "1"}},
    {"FEX_VOLATILEMETADATA", 1, {"0", "1"}},
    {"FEX_MONOHACKS", 1, {"0", "1"}},
    {"FEX_HIDEHYPERVISORBIT", 0, {"0", "1"}},
    {"FEX_SMALLTSCSCALE", 1, {"0", "1"}},
    {"FEX_HIDEHYBRID", 1, {"0", "1"}},
    {"FEX_DYNAMICL1CACHEINCREASECOUNTHEURISTIC", 2, {"50", "100", "250", "500", "1000"}},
    {"FEX_DYNAMICL1CACHEDECREASECOUNTHEURISTIC", 2, {"10", "25", "50", "100", "200"}}
};

static char ascii_lower(char character)
{
    if (character >= 'A' && character <= 'Z')
        return (char)(character + ('a' - 'A'));
    return character;
}

static int equal_value(const char *canonical, const char *value)
{
    while (*canonical && *canonical == ascii_lower(*value)) {
        ++canonical;
        ++value;
    }
    return *canonical == *value;
}

RuntimeStatus translation_resolve_fex_option(const char *name, const char *value, const char **out_value)
{
    if (!name || !out_value)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_value = NULL;
    for (size_t option_index = 0; option_index < sizeof(options) / sizeof(options[0]); ++option_index) {
        const FexOption *option = &options[option_index];
        if (strcmp(name, option->name))
            continue;
        if (!value) {
            *out_value = option->values[option->default_choice];
            return RUNTIME_STATUS_OK;
        }
        for (size_t index = 0; index < FEX_OPTION_MAX_VALUES && option->values[index]; ++index) {
            if (equal_value(option->values[index], value)) {
                *out_value = option->values[index];
                return RUNTIME_STATUS_OK;
            }
        }
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    return RUNTIME_STATUS_NOT_FOUND;
}
