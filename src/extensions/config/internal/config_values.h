#ifndef CARAFE_CONFIG_VALUES_H
#define CARAFE_CONFIG_VALUES_H

#include "config.h"
#include <stdio.h>

extern const char *const config_button_names[CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS];
const CarafeConfigOptionSpec *config_find_option_spec(const char *name);
bool config_option_value_valid(const CarafeConfigOptionSpec *specification, const char *value);
bool config_backend_option_valid(const char *name, const char *value);
RuntimeStatus config_read_document(FILE *file, CarafeConfig *out_config, bool override);
#ifdef __SWITCH__
RuntimeStatus config_load_title_base(const char *path, CarafeConfig *out_config);
bool config_volatile_title_root(char *root, size_t capacity);
#endif

#endif
