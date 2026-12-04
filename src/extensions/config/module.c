#include "config.h"

static const char *const config_dependencies[] = { "logging", NULL };

const RuntimeModule carafe_config_module = {
    .name = "config",
    .dependencies = config_dependencies,
};

CARAFE_REGISTER_MODULE(carafe_config_module);
