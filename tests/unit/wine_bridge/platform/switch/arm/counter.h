#ifndef TEST_WINE_BRIDGE_COUNTER_H
#define TEST_WINE_BRIDGE_COUNTER_H

#include <stdint.h>

uint64_t armGetSystemTick(void);
uint64_t armTicksToNs(uint64_t ticks);

#endif
