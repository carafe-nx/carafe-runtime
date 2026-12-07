#ifndef TEST_GRAPHICS_SWITCH_H
#define TEST_GRAPHICS_SWITCH_H

#include <stdint.h>

typedef struct NWindow NWindow;
typedef uint32_t Result;

#define R_FAILED(result) ((result) != 0)

NWindow *nwindowGetDefault(void);
Result nwindowSetDimensions(NWindow *window, uint32_t width, uint32_t height);

#endif
