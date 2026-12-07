#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <switch/services/applet.h>

#include "display_recovery.h"
#include "file_system.h"
#include "logging.h"
#include "runtime.h"

extern void carafe_runtime_publish_guest_exit(const char *message, uint32_t code);
extern void wine_nx_leave_process(const char *why);

enum ExitEvent { PUBLISH_CODE, STOP_INPUT, RELEASE_TLS, DRAIN_SETTINGS, FLUSH_REGISTRY, COMMIT_SAVE,
                 UNLOCK_EXIT, PUBLISH_EXIT, FLUSH_LOG, EXIT_HOME, RESTART, EXIT_PROCESS };
static enum ExitEvent events[16];
static size_t count;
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

void appletExit(void)
{
    assert(__nx_applet_exit_mode == 1);
    record(EXIT_HOME);
}

void svcExitProcess(void) { record(EXIT_PROCESS); }

static void check_exit(uint32_t code, bool close_requested, bool restart)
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
    snprintf(marker, sizeof(marker), "[EXIT] NtTerminateProcess(self) exit_code=0x%08x", code);
    carafe_runtime_publish_guest_exit(marker, code);
    wine_nx_leave_process("the program terminated itself");
    wine_nx_leave_process("second call");
    const enum ExitEvent expected[] = {PUBLISH_CODE, STOP_INPUT, RELEASE_TLS, DRAIN_SETTINGS, FLUSH_REGISTRY,
        COMMIT_SAVE, UNLOCK_EXIT, PUBLISH_EXIT, FLUSH_LOG, restart ? RESTART : EXIT_HOME, EXIT_PROCESS};
    assert(count == sizeof(expected) / sizeof(*expected) && !memcmp(events, expected, sizeof(expected)));
    WineDisplayRelaunch recovery = {0};
    if (restart) {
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
    check_exit(0, false, false);
    check_exit(1, false, false);
    check_exit(3, false, true);
    check_exit(UINT32_C(0xc0000005), false, true);
    check_exit(UINT32_C(0xc0000005), true, false);
    return 0;
}
