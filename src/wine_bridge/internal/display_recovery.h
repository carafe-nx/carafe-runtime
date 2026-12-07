#ifndef CARAFE_WINE_DISPLAY_RECOVERY_H
#define CARAFE_WINE_DISPLAY_RECOVERY_H

#include <stdbool.h>

#include "status.h"
#include "switch_abi/display_relaunch_abi.h"

RuntimeStatus wine_display_record_guest_failure(const char *path, uint32_t code, uint32_t seconds);
RuntimeStatus wine_display_take_recovery(const char *path, WineDisplayRelaunch *relaunch);

#endif
