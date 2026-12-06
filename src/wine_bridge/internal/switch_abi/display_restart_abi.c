#include "display_restart_abi.h"
#include "display_relaunch_abi.h"

#if CARAFE_ENABLE_OVERLAY
#include <switch/services/applet.h>

#include "file_system.h"
#include "logging.h"

static RuntimeStatus restart_application(RuntimeContext *runtime, const void *payload, size_t size)
{
    FileSystemStatus status = file_system_commit_save_quiesced(runtime);
    if (status != FILE_SYSTEM_SUCCESS)
        (void)logging_write(runtime, "wine_bridge: could not commit NAND save before restart");
    RuntimeStatus log_status = logging_flush(runtime);
    if (log_status != RUNTIME_STATUS_OK && log_status != RUNTIME_STATUS_NOT_FOUND)
        (void)logging_write(runtime, "wine_bridge: could not flush runtime log before restart");
    if (status != FILE_SYSTEM_SUCCESS)
        return RUNTIME_STATUS_IO_ERROR;
    return R_SUCCEEDED(appletRestartProgram(payload, size)) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
}
#endif

RuntimeStatus wine_bridge_display_restart(RuntimeContext *runtime)
{
#if CARAFE_ENABLE_OVERLAY
    return restart_application(runtime, NULL, 0);
#else
    (void)runtime;
    return RUNTIME_STATUS_NOT_SUPPORTED;
#endif
}

RuntimeStatus wine_bridge_display_trial_restart(RuntimeContext *runtime)
{
#if CARAFE_ENABLE_OVERLAY
    const WineDisplayRelaunch launch = {.magic = WINE_DISPLAY_RELAUNCH_MAGIC, .kind = WINE_DISPLAY_RELAUNCH_TRIAL};
    return restart_application(runtime, &launch, sizeof(launch));
#else
    (void)runtime;
    return RUNTIME_STATUS_NOT_SUPPORTED;
#endif
}
