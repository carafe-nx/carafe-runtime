#ifndef CARAFE_CONFIG_VALUES_H
#define CARAFE_CONFIG_VALUES_H

#include "config.h"

extern const char *const config_button_names[CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS];
const CarafeConfigOptionSpec *config_find_option_spec(const char *name);
bool config_option_value_valid(const CarafeConfigOptionSpec *specification, const char *value);
#ifdef __SWITCH__
RuntimeStatus config_load_title_base(const char *path, CarafeConfig *out_config);
#endif

#endif
