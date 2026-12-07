#include "display_restart_abi.h"
#include "display_relaunch_abi.h"

#if CARAFE_ENABLE_OVERLAY
#include <stdio.h>
#include <switch/services/applet.h>

#include "file_system.h"
#include "logging.h"

static RuntimeStatus restart_application(RuntimeContext *runtime, const void *payload, size_t size)
{
    FileSystemStatus status = file_system_commit_save_quiesced(runtime);
    if (status != FILE_SYSTEM_SUCCESS) {
        (void)logging_write(runtime, "wine_bridge: could not commit NAND save before restart");
        (void)logging_flush(runtime);
        return RUNTIME_STATUS_IO_ERROR;
    }
    RuntimeStatus log_status = logging_suspend(runtime);
    bool was_locked = false;
    RuntimeStatus exit_status = RUNTIME_STATUS_OK;
    if (log_status == RUNTIME_STATUS_OK || log_status == RUNTIME_STATUS_LIMIT_REACHED ||
        log_status == RUNTIME_STATUS_NOT_FOUND) {
        exit_status = file_system_set_exit_lock(runtime, false, &was_locked);
        if (exit_status == RUNTIME_STATUS_OK && R_SUCCEEDED(appletRestartProgram(payload, size)))
            return RUNTIME_STATUS_OK;
    }
    if (was_locked && exit_status == RUNTIME_STATUS_OK &&
        file_system_set_exit_lock(runtime, true, NULL) != RUNTIME_STATUS_OK)
        (void)fputs("wine_bridge: could not restore applet exit lock\n", stderr);
    RuntimeStatus resumed = logging_resume(runtime);
    if (resumed != RUNTIME_STATUS_OK && resumed != RUNTIME_STATUS_NOT_FOUND)
        (void)fputs("wine_bridge: could not reopen runtime log after restart failure\n", stderr);
    return RUNTIME_STATUS_IO_ERROR;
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
