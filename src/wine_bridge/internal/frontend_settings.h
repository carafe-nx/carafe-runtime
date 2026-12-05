#ifndef CARAFE_WINE_FRONTEND_SETTINGS_H
#define CARAFE_WINE_FRONTEND_SETTINGS_H

#include "config.h"
#include "windowing.h"

typedef RuntimeStatus (*WineFrontendEnvironmentSetting)(void *context, const char *name, const char *value);
RuntimeStatus wine_frontend_emit_environment(const CarafeConfig *config,
                                             WineFrontendEnvironmentSetting emit, void *context);
const char *wine_frontend_locale(const char *language);
RuntimeStatus wine_frontend_pad_profile(const CarafeConfigInput *input, WindowingPadProfile *out_profile);

#endif
