#ifndef CARAFE_WINE_LOCK_WAIT_ABI_H
#define CARAFE_WINE_LOCK_WAIT_ABI_H

#include <stdbool.h>
#include <stdint.h>
#include "module.h"

#if CARAFE_ENABLE_ORCHESTRATOR
void wine_bridge_track_lock_wait_thread(RuntimeContext *runtime, GuestProcess *process, uint32_t guest_tid,
                                        bool main_thread);
void wine_bridge_untrack_lock_wait_thread(void);
RuntimeStatus wine_bridge_set_fixed_thread_affinity(uint32_t core_mask);
bool wine_bridge_suppress_lock_wait_tracking(bool suppress);
#endif

#endif
