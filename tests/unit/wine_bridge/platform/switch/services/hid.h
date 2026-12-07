#ifndef TEST_WINE_BRIDGE_HID_H
#define TEST_WINE_BRIDGE_HID_H

#include <stddef.h>

typedef struct HidTouchScreenState {
    int count;
    struct { int x, y; } touches[1];
} HidTouchScreenState;

size_t hidGetTouchScreenStates(HidTouchScreenState *states, size_t count);

#endif
