#ifndef CARAFE_WINE_DISPLAY_RELAUNCH_ABI_H
#define CARAFE_WINE_DISPLAY_RELAUNCH_ABI_H

#include <stdint.h>

#define WINE_DISPLAY_RELAUNCH_MAGIC UINT32_C(0x43524645)

typedef enum WineDisplayRelaunchKind {
    WINE_DISPLAY_RELAUNCH_TRIAL = 1,
    WINE_DISPLAY_RELAUNCH_NATIVE_FAULT,
    WINE_DISPLAY_RELAUNCH_GUEST_FAILURE
} WineDisplayRelaunchKind;

typedef struct WineDisplayRelaunch {
    uint32_t magic;
    uint32_t kind;
    uint32_t code;
    uint32_t elapsed_seconds;
    uint64_t pc;
} WineDisplayRelaunch;

#endif
