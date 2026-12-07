#ifndef CARAFE_WINE_DISPLAY_SETTINGS_ABI_H
#define CARAFE_WINE_DISPLAY_SETTINGS_ABI_H

#include "wine_bridge.h"
#include "display_restart_abi.h"
#include "display_relaunch_abi.h"

RuntimeStatus wine_bridge_display_settings_start(RuntimeContext *runtime, const CarafeConfig *config);
void wine_bridge_display_settings_stop(RuntimeContext *runtime);
void wine_bridge_display_settings_poll(RuntimeContext *runtime);
typedef struct RegistryStore RegistryStore;
__attribute__((visibility("hidden")))
void wine_bridge_display_settings_set_registry(RegistryStore *store);
RuntimeStatus wine_bridge_display_finish_registry_trial(bool revert);
void wine_bridge_display_settings_mark_failed(void);
__attribute__((visibility("hidden")))
bool wine_bridge_display_settings_error_menu(RuntimeContext *runtime, RuntimeStatus failure);
__attribute__((visibility("hidden")))
bool wine_bridge_display_settings_menu_visible(void);
RuntimeStatus wine_bridge_native_error_start(void);
void wine_bridge_native_error_stop(void);
void wine_bridge_native_error_report(uint32_t code, uintptr_t pc);
bool wine_bridge_display_recover_launch(const WineFrontendLaunch *launch);
void wine_bridge_display_show_recovery(const WineFrontendLaunch *launch, const WineDisplayRelaunch *relaunch,
                                       const char *log_path);
void wine_bridge_display_settings_record_frame(void);
__attribute__((visibility("hidden")))
void wine_bridge_display_settings_record_vulkan_frame(void);
__attribute__((visibility("hidden")))
void wine_bridge_display_show_error(const WineFrontendLaunch *launch, RuntimeStatus failure,
                                    uint32_t code, const char *log_path);
uint32_t wine_bridge_display_settings_generation(void);
bool wine_bridge_display_settings_draw(const GraphicsFramebuffer *frame);
const char *wine_bridge_display_settings_locale(void);
__attribute__((visibility("hidden")))
uint32_t wine_bridge_display_error_generation(void);
__attribute__((visibility("hidden")))
bool wine_bridge_display_draw_error(const GraphicsFramebuffer *frame);
__attribute__((visibility("hidden")))
uint32_t wine_bridge_display_elapsed_seconds(void);
__attribute__((visibility("hidden")))
RuntimeStatus wine_bridge_display_start_compositor(RuntimeContext *runtime);

#endif
