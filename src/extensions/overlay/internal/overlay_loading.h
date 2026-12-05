#ifndef CARAFE_OVERLAY_LOADING_H
#define CARAFE_OVERLAY_LOADING_H

#include "overlay.h"

RuntimeStatus overlay_open_loading(RuntimeContext *runtime);
void overlay_close_loading(RuntimeContext *runtime);
RuntimeContext *overlay_active_loading_runtime(void);

#endif
