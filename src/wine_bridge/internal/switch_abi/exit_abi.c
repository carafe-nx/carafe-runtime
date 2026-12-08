#include <stdatomic.h>
#include <stdio.h>
#include <switch/kernel/svc.h>
#include <switch/services/applet.h>
#ifdef __SWITCH__
#include <switch/runtime/env.h>
#include <switch/services/sm.h>
#endif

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
enum { CMD_OPEN_APPLICATION_PROXY = 0, CMD_GET_SELF_CONTROLLER = 1, CMD_EXIT = 0 };

#ifdef __SWITCH__
static Result dispatch_applet_command(Service *session, uint32_t command, Handle process, Service *child)
{
    const uint64_t reserved = 0;
    const bool send_process = process != INVALID_HANDLE;
    return serviceDispatchImpl(session, command, send_process ? &reserved : NULL,
        send_process ? sizeof(reserved) : 0, NULL, 0, (SfDispatchParams){
            .in_send_pid = send_process,
            .in_num_handles = send_process,
            .in_handles = { process },
            .out_num_objects = child != NULL,
            .out_objects = child
        });
}
#else
typedef uint32_t Service;
typedef uint32_t Handle;
#define INVALID_HANDLE UINT32_C(0)
#define CUR_PROCESS_HANDLE UINT32_C(0xffff8001)
extern Result smInitialize(void);
extern void smExit(void);
extern Result smGetService(Service *service, const char *name);
extern void serviceClose(Service *service);
extern Handle envGetOwnProcessHandle(void);
extern Result dispatch_applet_command(Service *session, uint32_t command, Handle process, Service *child);
extern Service *appletGetServiceSession_Proxy(void);
extern bool serviceIsActive(Service *service);
extern void svcExitProcess(void);
#endif

static atomic_bool leaving;

static Result request_exit_on_proxy(Service *proxy)
{
    Service self_controller;
    Result result = dispatch_applet_command(proxy, CMD_GET_SELF_CONTROLLER, INVALID_HANDLE, &self_controller);
    if (R_SUCCEEDED(result)) {
        result = dispatch_applet_command(&self_controller, CMD_EXIT, INVALID_HANDLE, NULL);
        serviceClose(&self_controller);
    }
    return result;
}

static Result request_application_exit(Service *applet_oe)
{
    Service proxy;
    Handle process = envGetOwnProcessHandle();
    Result result = dispatch_applet_command(applet_oe, CMD_OPEN_APPLICATION_PROXY,
        process == INVALID_HANDLE ? CUR_PROCESS_HANDLE : process, &proxy);
    if (R_FAILED(result))
        return result;
    result = request_exit_on_proxy(&proxy);
    serviceClose(&proxy);
    return result;
}

static Result request_home_menu_exit(void)
{
    Service *proxy = appletGetServiceSession_Proxy();
    if (proxy && serviceIsActive(proxy))
        return request_exit_on_proxy(proxy);
    Result result = smInitialize();
    if (R_FAILED(result))
        return result;
    Service applet_oe;
    result = smGetService(&applet_oe, "appletOE");
    if (R_SUCCEEDED(result)) {
        result = request_application_exit(&applet_oe);
        serviceClose(&applet_oe);
    }
    smExit();
    return result;
}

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
            const int64_t restart_wait_ns = INT64_C(10000000000);
            svcSleepThread(restart_wait_ns);
        } else if (logging_publish(runtime, "wine_bridge: could not restart for guest failure") != RUNTIME_STATUS_OK) {
            (void)fputs("wine_bridge: could not restart for guest failure\n", stderr);
        }
    }
#endif
    if (R_FAILED(request_home_menu_exit())) {
        svcExitProcess();
        return;
    }
    for (;;)
        svcSleepThread(INT64_MAX);
}
