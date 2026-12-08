#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <switch/kernel/svc.h>
#include <switch/services/applet.h>

#include "display_recovery.h"
#include "file_system.h"
#include "logging.h"
#include "runtime.h"

extern void carafe_runtime_publish_guest_exit(const char *message, uint32_t code);
extern void wine_nx_leave_process(const char *why);

enum ExitEvent { PUBLISH_CODE, STOP_INPUT, RELEASE_TLS, DRAIN_SETTINGS, FLUSH_REGISTRY, COMMIT_SAVE,
                 UNLOCK_EXIT, PUBLISH_EXIT, FLUSH_LOG, CLOSE_APPLET, OPEN_SM, OPEN_APPLET_OE, OPEN_PROXY,
                 GET_SELF_CONTROLLER, REQUEST_EXIT, CLOSE_SELF_CONTROLLER, CLOSE_PROXY, CLOSE_APPLET_OE,
                 CLOSE_SM, SLEEP_HOME, EXIT_PROCESS, RESTART, SLEEP_RESTART };
enum ExitOutcome { HOME_MENU, IPC_FAILURE, RESTART_TIMEOUT, RESTART_TIMEOUT_IPC_FAILURE };
enum Session { APPLET_OE = 1, APPLICATION_PROXY, SELF_CONTROLLER };
static enum ExitEvent events[32];
static size_t count;
static jmp_buf home_wait;
static bool fail_exit_request;
static uint32_t process_handle;
static uint32_t existing_proxy;
static bool proxy_active;
static RuntimeContext *runtime;
static bool user_close;
static const char report[] = "recovery.txt";
static char marker[80];
uint32_t __nx_applet_exit_mode;

static void record(enum ExitEvent event)
{
    assert(count < sizeof(events) / sizeof(*events));
    events[count++] = event;
}

RuntimeContext *wine_bridge_active_runtime(void) { return runtime; }
void wine_nx_input_thread_stop(void) { record(STOP_INPUT); }
void wine_bridge_quiesce_live_settings(void) { record(DRAIN_SETTINGS); }
uint32_t wine_bridge_display_elapsed_seconds(void) { return 12; }

void wine_bridge_set_guest_thread_wait_active(bool active)
{
    assert(!active);
    record(RELEASE_TLS);
}

int horizon_registry_flush(void)
{
    record(FLUSH_REGISTRY);
    return 1;
}

FileSystemStatus file_system_commit_save_quiesced(RuntimeContext *context)
{
    assert(context == runtime);
    record(COMMIT_SAVE);
    return FILE_SYSTEM_SUCCESS;
}

RuntimeStatus file_system_set_exit_lock(RuntimeContext *context, bool locked, bool *previous)
{
    assert(context == runtime && !locked && !previous);
    record(UNLOCK_EXIT);
    return RUNTIME_STATUS_OK;
}

bool file_system_exit_requested(RuntimeContext *context)
{
    assert(context == runtime);
    return user_close;
}

RuntimeStatus logging_publish(RuntimeContext *context, const char *line)
{
    assert(context == runtime);
    if (!strcmp(line, marker))
        record(PUBLISH_CODE);
    else {
        assert(!strcmp(line, "[EXIT] the program terminated itself"));
        record(PUBLISH_EXIT);
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus logging_write(RuntimeContext *context, const char *line)
{
    (void)context;
    fprintf(stderr, "%s\n", line);
    abort();
}

RuntimeStatus logging_flush(RuntimeContext *context)
{
    assert(context == runtime);
    record(FLUSH_LOG);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus wine_frontend_locate_recovery(char *path, size_t capacity)
{
    assert(capacity >= sizeof(report));
    memcpy(path, report, sizeof(report));
    return RUNTIME_STATUS_OK;
}

Result appletRestartProgram(const void *payload, size_t size)
{
    assert(!payload && !size && !__nx_applet_exit_mode);
    record(RESTART);
    return 0;
}

uint32_t *appletGetServiceSession_Proxy(void)
{
    return proxy_active ? &existing_proxy : NULL;
}

bool serviceIsActive(uint32_t *service)
{
    return service && *service != 0;
}

void appletExit(void)
{
    abort();
}

Result smInitialize(void)
{
    record(OPEN_SM);
    return 0;
}

Result smGetService(uint32_t *service, const char *name)
{
    assert(!strcmp(name, "appletOE"));
    *service = APPLET_OE;
    record(OPEN_APPLET_OE);
    return 0;
}

uint32_t envGetOwnProcessHandle(void)
{
    return process_handle;
}

Result dispatch_applet_command(uint32_t *session, uint32_t command, uint32_t process, uint32_t *child)
{
    switch (*session) {
    case APPLET_OE:
        assert(command == 0 && process == (process_handle ? process_handle : UINT32_C(0xffff8001)) && child);
        *child = APPLICATION_PROXY;
        record(OPEN_PROXY);
        return 0;
    case APPLICATION_PROXY:
        assert(command == 1 && !process && child);
        *child = SELF_CONTROLLER;
        record(GET_SELF_CONTROLLER);
        return 0;
    case SELF_CONTROLLER:
        assert(command == 0 && !process && !child);
        record(REQUEST_EXIT);
        return fail_exit_request ? 1 : 0;
    default:
        abort();
    }
}

void serviceClose(uint32_t *service)
{
    switch (*service) {
    case SELF_CONTROLLER: record(CLOSE_SELF_CONTROLLER); break;
    case APPLICATION_PROXY: record(CLOSE_PROXY); break;
    case APPLET_OE: record(CLOSE_APPLET_OE); break;
    default: abort();
    }
    *service = 0;
}

void smExit(void) { record(CLOSE_SM); }

void svcSleepThread(int64_t nanoseconds)
{
    if (nanoseconds == INT64_C(10000000000)) {
        record(SLEEP_RESTART);
        return;
    }
    assert(nanoseconds == INT64_MAX);
    record(SLEEP_HOME);
    if (count >= 2 && events[count - 2] == SLEEP_HOME)
        longjmp(home_wait, 1);
}

void svcExitProcess(void) { record(EXIT_PROCESS); }

static void check_exit_events(enum ExitOutcome outcome)
{
    const enum ExitEvent shutdown[] = {PUBLISH_CODE, STOP_INPUT, RELEASE_TLS, DRAIN_SETTINGS,
        FLUSH_REGISTRY, COMMIT_SAVE, UNLOCK_EXIT, PUBLISH_EXIT, FLUSH_LOG};
    size_t offset = sizeof(shutdown) / sizeof(*shutdown);
    assert(count >= offset && !memcmp(events, shutdown, sizeof(shutdown)));
    if (outcome == RESTART_TIMEOUT || outcome == RESTART_TIMEOUT_IPC_FAILURE) {
        assert(count >= offset + 2 && events[offset] == RESTART && events[offset + 1] == SLEEP_RESTART);
        offset += 2;
    }
    if (proxy_active) {
        const enum ExitEvent exit_request[] = {GET_SELF_CONTROLLER, REQUEST_EXIT, CLOSE_SELF_CONTROLLER};
        size_t request_count = sizeof(exit_request) / sizeof(*exit_request);
        assert(count >= offset + request_count && !memcmp(events + offset, exit_request, sizeof(exit_request)));
        offset += request_count;
    } else {
        const enum ExitEvent exit_request[] = {OPEN_SM, OPEN_APPLET_OE, OPEN_PROXY, GET_SELF_CONTROLLER,
            REQUEST_EXIT, CLOSE_SELF_CONTROLLER, CLOSE_PROXY, CLOSE_APPLET_OE, CLOSE_SM};
        size_t request_count = sizeof(exit_request) / sizeof(*exit_request);
        assert(count >= offset + request_count && !memcmp(events + offset, exit_request, sizeof(exit_request)));
        offset += request_count;
    }
    if (fail_exit_request)
        assert(count == offset + 1 && events[offset] == EXIT_PROCESS);
    else
        assert(count == offset + 2 && events[offset] == SLEEP_HOME && events[offset + 1] == SLEEP_HOME);
}

static void check_exit(uint32_t code, bool close_requested, bool active_proxy, enum ExitOutcome outcome)
{
    pid_t child = fork();
    assert(child >= 0);
    if (child) {
        int status;
        assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        return;
    }
    char directory[] = "/tmp/carafe-exit-XXXXXX";
    assert(mkdtemp(directory) && chdir(directory) == 0);
    assert(runtime_create(&runtime) == RUNTIME_STATUS_OK);
    user_close = close_requested;
    proxy_active = active_proxy;
    existing_proxy = active_proxy ? APPLICATION_PROXY : 0;
    fail_exit_request = outcome == IPC_FAILURE || outcome == RESTART_TIMEOUT_IPC_FAILURE;
    process_handle = close_requested ? 0 : UINT32_C(0x1234);
    snprintf(marker, sizeof(marker), "[EXIT] NtTerminateProcess(self) exit_code=0x%08x", code);
    carafe_runtime_publish_guest_exit(marker, code);
    if (setjmp(home_wait) == 0)
        wine_nx_leave_process("the program terminated itself");
    wine_nx_leave_process("second call");
    check_exit_events(outcome);
    assert(!__nx_applet_exit_mode);
    WineDisplayRelaunch recovery = {0};
    if (outcome == RESTART_TIMEOUT || outcome == RESTART_TIMEOUT_IPC_FAILURE) {
        assert(wine_display_take_recovery(report, &recovery) == RUNTIME_STATUS_OK);
        assert(recovery.kind == WINE_DISPLAY_RELAUNCH_GUEST_FAILURE && recovery.code == code &&
               recovery.elapsed_seconds == 12);
    } else
        assert(wine_display_take_recovery(report, &recovery) == RUNTIME_STATUS_NOT_FOUND);
    assert(runtime_destroy(runtime) == RUNTIME_STATUS_OK && chdir("/") == 0 && rmdir(directory) == 0);
    exit(EXIT_SUCCESS);
}

int main(void)
{
    check_exit(0, false, true, HOME_MENU);
    check_exit(1, false, true, HOME_MENU);
    check_exit(0, false, true, IPC_FAILURE);
    check_exit(0, false, false, HOME_MENU);
    check_exit(0, false, false, IPC_FAILURE);
    check_exit(3, false, true, RESTART_TIMEOUT);
    check_exit(UINT32_C(0xc0000005), false, true, RESTART_TIMEOUT_IPC_FAILURE);
    check_exit(UINT32_C(0xc0000005), true, true, HOME_MENU);
    return 0;
}
