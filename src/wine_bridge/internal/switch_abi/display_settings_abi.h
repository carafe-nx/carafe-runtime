#ifndef CARAFE_WINE_DISPLAY_SETTINGS_ABI_H
#define CARAFE_WINE_DISPLAY_SETTINGS_ABI_H

#include "wine_bridge.h"

RuntimeStatus wine_bridge_display_settings_start(RuntimeContext *runtime, const CarafeConfig *config);
void wine_bridge_display_settings_stop(RuntimeContext *runtime);
void wine_bridge_display_settings_poll(RuntimeContext *runtime);
void wine_bridge_display_settings_record_frame(void);
uint32_t wine_bridge_display_settings_generation(void);
bool wine_bridge_display_settings_draw(const GraphicsFramebuffer *frame);
const char *wine_bridge_display_settings_locale(void);

#endif
