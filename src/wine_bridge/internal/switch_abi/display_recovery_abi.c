#include "display_settings_abi.h"
#include "frontend_runtime_log.h"
#include "../display_recovery.h"

#if CARAFE_ENABLE_OVERLAY
#include <switch/services/applet.h>

#include "file_system.h"

static WineDisplayRelaunch take_relaunch(void)
{
    WineDisplayRelaunch launch = {0};
    AppletStorage storage;
    if (R_FAILED(appletPopLaunchParameter(&storage, AppletLaunchParameterKind_UserChannel)))
        return launch;
    s64 size;
    if (R_FAILED(appletStorageGetSize(&storage, &size)) || size != sizeof(launch) ||
        R_FAILED(appletStorageRead(&storage, 0, &launch, sizeof(launch))) ||
        launch.magic != WINE_DISPLAY_RELAUNCH_MAGIC)
        launch = (WineDisplayRelaunch){0};
    appletStorageClose(&storage);
    return launch;
}
#endif

bool wine_bridge_display_recover_launch(const WineFrontendLaunch *launch)
{
#if CARAFE_ENABLE_OVERLAY
    if (appletGetAppletType() == AppletType_None)
        return false;
    WineDisplayRelaunch relaunch = take_relaunch();
    char path[FILE_SYSTEM_PATH_CAPACITY];
    RuntimeStatus located = wine_frontend_locate_recovery(path, sizeof(path));
    if (wine_display_take_recovery(located == RUNTIME_STATUS_OK ? path : NULL, &relaunch) != RUNTIME_STATUS_OK)
        return false;
    RuntimeStatus status = wine_frontend_locate_runtime_log();
    const char *log_path = status == RUNTIME_STATUS_OK ? wine_frontend_runtime_log_path() : NULL;
    wine_bridge_display_show_recovery(launch, &relaunch, log_path);
    return true;
#else
    (void)launch;
    return false;
#endif
}
