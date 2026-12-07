#include <stdatomic.h>
#include <stdio.h>
#include <switch/kernel/svc.h>
#include <switch/services/applet.h>

#include "file_system.h"
#include "logging.h"
#include "thread_creation_abi.h"
#if CARAFE_ENABLE_OVERLAY
#include "../display_recovery.h"
#include "display_settings_abi.h"
#include "frontend_runtime_log.h"
#endif

extern RuntimeContext *wine_bridge_active_runtime(void);
extern uint32_t wine_bridge_guest_exit_code(void);
extern void wine_nx_input_thread_stop(void) __attribute__((weak));
extern void wine_bridge_quiesce_live_settings(void);
extern int horizon_registry_flush(void);
extern uint32_t __nx_applet_exit_mode;
#ifndef __SWITCH__
extern void appletExit(void);
extern void svcExitProcess(void);
#endif

static atomic_bool leaving;

static void report_exit_error(RuntimeContext *runtime, const char *message)
{
    if (logging_write(runtime, message) != RUNTIME_STATUS_OK)
        (void)fprintf(stderr, "%s\n", message);
}

#if CARAFE_ENABLE_OVERLAY
static bool record_guest_failure(RuntimeContext *runtime, uint32_t code)
{
    enum { GUEST_ABORT_CODE = 3 };
    if ((code != GUEST_ABORT_CODE && code < UINT32_C(0x80000000)) || code == UINT32_MAX ||
        file_system_exit_requested(runtime))
        return false;
    char path[FILE_SYSTEM_PATH_CAPACITY];
    if (wine_frontend_locate_recovery(path, sizeof(path)) == RUNTIME_STATUS_OK &&
        wine_display_record_guest_failure(path, code, wine_bridge_display_elapsed_seconds()) == RUNTIME_STATUS_OK)
        return true;
    report_exit_error(runtime, "wine_bridge: could not record failed guest exit");
    return false;
}
#endif

void wine_nx_leave_process(const char *why)
{
    if (atomic_exchange(&leaving, true))
        return;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    if (wine_nx_input_thread_stop)
        wine_nx_input_thread_stop();
    wine_bridge_set_guest_thread_wait_active(false);
    wine_bridge_quiesce_live_settings();
    if (!horizon_registry_flush())
        report_exit_error(runtime, "wine_bridge: could not flush registry at guest exit");
    if (file_system_commit_save_quiesced(runtime) != FILE_SYSTEM_SUCCESS)
        report_exit_error(runtime, "wine_bridge: could not commit NAND at guest exit");
    if (file_system_set_exit_lock(runtime, false, NULL) != RUNTIME_STATUS_OK)
        report_exit_error(runtime, "wine_bridge: could not unlock applet exit");
#if CARAFE_ENABLE_OVERLAY
    bool restart = record_guest_failure(runtime, wine_bridge_guest_exit_code());
#endif
    char line[160];
    snprintf(line, sizeof(line), "[EXIT] %s", why ? why : "closing application");
    if (logging_publish(runtime, line) != RUNTIME_STATUS_OK)
        (void)fprintf(stderr, "%s\n", line);
    if (logging_flush(runtime) != RUNTIME_STATUS_OK)
        (void)fputs("wine_bridge: could not flush guest exit log\n", stderr);
#if CARAFE_ENABLE_OVERLAY
    if (restart) {
        if (R_SUCCEEDED(appletRestartProgram(NULL, 0))) {
            svcExitProcess();
            return;
        }
        if (logging_publish(runtime, "wine_bridge: could not restart for guest failure") != RUNTIME_STATUS_OK)
            (void)fputs("wine_bridge: could not restart for guest failure\n", stderr);
    }
#endif
    __nx_applet_exit_mode = 1;
    appletExit();
    svcExitProcess();
}
