#ifndef CARAFE_WINE_LOCK_WAIT_ABI_H
#define CARAFE_WINE_LOCK_WAIT_ABI_H

#include <stdbool.h>
#include "module.h"

#if CARAFE_ENABLE_ORCHESTRATOR
void wine_bridge_track_lock_wait_thread(RuntimeContext *runtime, GuestProcess *process, bool main_thread);
void wine_bridge_untrack_lock_wait_thread(void);
bool wine_bridge_suppress_lock_wait_tracking(bool suppress);
#endif

#endif
