#ifndef CARAFE_WINE_FRONTEND_SETTINGS_H
#define CARAFE_WINE_FRONTEND_SETTINGS_H

#include "windowing.h"

typedef struct CarafeConfig CarafeConfig;
RuntimeStatus wine_frontend_apply_compatibility_environment(const CarafeConfig *config);
typedef RuntimeStatus (*WineFrontendEnvironmentSetting)(void *context, const char *name, const char *value);
RuntimeStatus wine_frontend_emit_environment(const CarafeConfig *config,
                                             WineFrontendEnvironmentSetting emit, void *context);

#if CARAFE_ENABLE_CONFIG
#include "config.h"

const char *wine_frontend_locale(const char *language);
RuntimeStatus wine_frontend_pad_profile(const CarafeConfigInput *input, WindowingPadProfile *out_profile);
#endif

#endif
