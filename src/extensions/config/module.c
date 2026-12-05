#include "config_values.h"

static const char *const config_dependencies[] = {
    "logging",
#ifdef __SWITCH__
    "file_system",
#endif
    NULL
};

const RuntimeModule carafe_config_module = {
    .name = "config",
    .dependencies = config_dependencies,
};

CARAFE_REGISTER_MODULE(carafe_config_module);
