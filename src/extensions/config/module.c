#include "config_values.h"

#ifdef __SWITCH__
static void shutdown_config(RuntimeContext *runtime)
{
    (void)runtime;
    config_unmount_save();
}
#endif

static const char *const config_dependencies[] = { "logging", NULL };

const RuntimeModule carafe_config_module = {
    .name = "config",
    .dependencies = config_dependencies,
#ifdef __SWITCH__
    .shutdown = shutdown_config,
#endif
};

CARAFE_REGISTER_MODULE(carafe_config_module);
