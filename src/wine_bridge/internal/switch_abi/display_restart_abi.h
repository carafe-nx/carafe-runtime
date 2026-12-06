#ifndef CARAFE_WINE_DISPLAY_RESTART_ABI_H
#define CARAFE_WINE_DISPLAY_RESTART_ABI_H

#include "module.h"

__attribute__((visibility("hidden")))
RuntimeStatus wine_bridge_display_restart(RuntimeContext *runtime);
__attribute__((visibility("hidden")))
RuntimeStatus wine_bridge_display_trial_restart(RuntimeContext *runtime);

#endif
