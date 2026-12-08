#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "display_restart_abi.h"
#include "display_relaunch_abi.h"
#include "logging.h"
#include "save_worker.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

enum { WAIT_LIMIT_MS = 2000, NANOSECONDS_PER_MILLISECOND = 1000000, NO_MESSAGE = -1 };

typedef struct SaveLifecycleFixture {
    RuntimeContext *runtime;
    pthread_t caller;
    AppletHookCookie *hook;
    Event event;
    atomic_int message;
    atomic_uint pumps;
    atomic_uint commits;
    atomic_uint unlocks;
    unsigned log_flushes;
    unsigned log_suspends;
    unsigned log_resumes;
    unsigned restart_unlocks;
    unsigned restart_relocks;
    bool log_suspended;
    bool restart_locked;
    bool fail_restart;
    unsigned restarts;
    unsigned errors;
    bool fail_join;
    bool fail_commit;
    size_t restart_size;
    WineDisplayRelaunch relaunch;
} SaveLifecycleFixture;

static SaveLifecycleFixture *active;

void svcSleepThread(int64_t nanoseconds)
{
    struct timespec delay = {0, nanoseconds < NANOSECONDS_PER_MILLISECOND ? (long)nanoseconds :
                                                                         NANOSECONDS_PER_MILLISECOND};
    nanosleep(&delay, NULL);
}

Event *appletGetMessageEvent(void)
{
    return &active->event;
}

bool eventActive(Event *event)
{
    return event->active;
}

Result eventWait(Event *event, uint64_t timeout)
{
    CHECK(event == &active->event && timeout == 200 * NANOSECONDS_PER_MILLISECOND);
    if (atomic_load(&active->message) != NO_MESSAGE)
        return 0;
    svcSleepThread(NANOSECONDS_PER_MILLISECOND);
    return 1;
}

bool appletMainLoop(void)
{
    CHECK(!pthread_equal(pthread_self(), active->caller));
    int message = atomic_exchange(&active->message, NO_MESSAGE);
    CHECK(message != NO_MESSAGE);
    active->hook->callback((AppletHookType)message, active->hook->context);
    atomic_fetch_add(&active->pumps, 1);
    return message != AppletHookType_OnExitRequest;
}

void appletHook(AppletHookCookie *hook, void (*callback)(AppletHookType, void *), void *context)
{
    *hook = (AppletHookCookie){callback, context};
    active->hook = hook;
}

void appletUnhook(AppletHookCookie *hook)
{
    CHECK(hook == active->hook);
    active->hook = NULL;
}

AppletFocusState appletGetFocusState(void)
{
    return AppletFocusState_OutOfFocus;
}

Result appletLockExit(void)
{
    return 0;
}

Result appletUnlockExit(void)
{
    CHECK(atomic_load(&active->commits) > 0);
    atomic_fetch_add(&active->unlocks, 1);
    return 0;
}

Result appletRestartProgram(const void *payload, size_t size)
{
    CHECK(atomic_load(&active->commits) == active->restarts + 1);
    CHECK(active->log_suspended && !active->restart_locked);
    CHECK(active->log_suspends == active->restarts + 1 && active->restart_unlocks == active->restarts + 1);
    ++active->restarts;
    active->restart_size = size;
    if (size) {
        CHECK(payload && size == sizeof(active->relaunch));
        memcpy(&active->relaunch, payload, size);
    } else {
        CHECK(!payload);
    }
    return active->fail_restart ? 1 : 0;
}

int __real_pthread_join(pthread_t thread, void **result);
int __wrap_pthread_join(pthread_t thread, void **result)
{
    if (active && active->fail_join)
        return EINVAL;
    return __real_pthread_join(thread, result);
}

RuntimeStatus __real_logging_write(RuntimeContext *runtime, const char *line);
RuntimeStatus __wrap_logging_write(RuntimeContext *runtime, const char *line)
{
    if (!active || active->runtime != runtime)
        return __real_logging_write(runtime, line);
    CHECK(strstr(line, "could not join save worker") || strstr(line, "could not commit NAND save"));
    ++active->errors;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus __real_logging_flush(RuntimeContext *runtime);
RuntimeStatus __wrap_logging_flush(RuntimeContext *runtime)
{
    if (!active || active->runtime != runtime)
        return __real_logging_flush(runtime);
    CHECK(active->fail_commit && atomic_load(&active->commits) == active->log_flushes + active->restarts + 1);
    ++active->log_flushes;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus __real_logging_suspend(RuntimeContext *runtime);
RuntimeStatus __wrap_logging_suspend(RuntimeContext *runtime)
{
    if (!active || active->runtime != runtime)
        return __real_logging_suspend(runtime);
    CHECK(atomic_load(&active->commits) == active->log_suspends + 1 && !active->fail_commit);
    active->log_suspended = true;
    ++active->log_suspends;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus __real_logging_resume(RuntimeContext *runtime);
RuntimeStatus __wrap_logging_resume(RuntimeContext *runtime)
{
    if (!active || active->runtime != runtime)
        return __real_logging_resume(runtime);
    CHECK(active->log_suspended);
    active->log_suspended = false;
    ++active->log_resumes;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus __real_file_system_set_exit_lock(RuntimeContext *, bool, bool *);
RuntimeStatus __wrap_file_system_set_exit_lock(RuntimeContext *runtime, bool locked, bool *previous)
{
    if (!active || active->runtime != runtime)
        return __real_file_system_set_exit_lock(runtime, locked, previous);
    CHECK(active->log_suspended);
    if (previous)
        *previous = active->restart_locked;
    if (locked)
        ++active->restart_relocks;
    else
        ++active->restart_unlocks;
    active->restart_locked = locked;
    return RUNTIME_STATUS_OK;
}

FileSystemStatus file_system_commit_save_when_due(RuntimeContext *runtime)
{
    CHECK(runtime == active->runtime && !pthread_equal(pthread_self(), active->caller));
    return FILE_SYSTEM_SUCCESS;
}

FileSystemStatus __real_file_system_commit_save_quiesced(RuntimeContext *runtime);
FileSystemStatus __wrap_file_system_commit_save_quiesced(RuntimeContext *runtime)
{
    if (!active || active->runtime != runtime)
        return __real_file_system_commit_save_quiesced(runtime);
    atomic_fetch_add(&active->commits, 1);
    return active->fail_commit ? FILE_SYSTEM_IO_DEVICE_ERROR : FILE_SYSTEM_SUCCESS;
}

static void dispatch_applet_message(AppletHookType message, unsigned pump_count)
{
    atomic_store(&active->message, message);
    unsigned waits = 0;
    while (atomic_load(&active->pumps) < pump_count) {
        CHECK(++waits < WAIT_LIMIT_MS);
        svcSleepThread(NANOSECONDS_PER_MILLISECOND);
    }
}

void test_periodic_sd_flush(RuntimeContext *runtime, int descriptor, off_t size)
{
    SaveLifecycleFixture fixture = {.runtime = runtime, .caller = pthread_self(), .event = {true}};
    active = &fixture;
    atomic_store(&fixture.message, NO_MESSAGE);
    FileSystemSaveWorker worker = {0};
    CHECK(file_system_start_save_worker(&worker, runtime) == RUNTIME_STATUS_OK);
    struct stat info;
    for (unsigned waits = 0;; ++waits) {
        CHECK(!fstat(descriptor, &info));
        if (info.st_size == size)
            break;
        CHECK(waits < WAIT_LIMIT_MS);
        svcSleepThread(NANOSECONDS_PER_MILLISECOND);
    }
    file_system_stop_save_worker(&worker);
    active = NULL;
}

void test_save_lifecycle(RuntimeContext *runtime)
{
    SaveLifecycleFixture fixture = {.runtime = runtime, .caller = pthread_self(), .event = {true}};
    active = &fixture;
    atomic_store(&fixture.message, NO_MESSAGE);
    FileSystemSaveWorker worker = {0};
    CHECK(file_system_start_save_worker(&worker, runtime) == RUNTIME_STATUS_OK);
    dispatch_applet_message(AppletHookType_OnFocusState, 1);
    CHECK(!atomic_load(&worker.exit_requested) && atomic_load(&fixture.commits) == 1);
    dispatch_applet_message(AppletHookType_OnExitRequest, 2);
    CHECK(atomic_load(&worker.exit_requested));
    CHECK(atomic_load(&fixture.commits) == 2 && atomic_load(&fixture.unlocks) == 1);
    file_system_stop_save_worker(&worker);
    CHECK(atomic_load(&fixture.commits) == 3 && atomic_load(&fixture.unlocks) == 1);
    CHECK(!fixture.hook && atomic_load(&fixture.pumps) == 2);

    fixture.fail_join = true;
    CHECK(file_system_start_save_worker(&worker, runtime) == RUNTIME_STATUS_OK);
    file_system_stop_save_worker(&worker);
    CHECK(atomic_load(&worker.finished) && !fixture.hook);
    CHECK(atomic_load(&fixture.commits) == 4 && atomic_load(&fixture.unlocks) == 2);
    CHECK(fixture.errors == 1);
    CHECK(__real_pthread_join(worker.thread, NULL) == 0);
    active = NULL;
}

void test_restart_save_commit(RuntimeContext *runtime)
{
    SaveLifecycleFixture fixture = {.runtime = runtime, .restart_locked = true};
    active = &fixture;
    CHECK(wine_bridge_display_restart(runtime) == RUNTIME_STATUS_OK);
    CHECK(fixture.restart_size == 0);
    fixture.restart_locked = true;
    fixture.log_suspended = false;
    CHECK(wine_bridge_display_trial_restart(runtime) == RUNTIME_STATUS_OK);
    CHECK(fixture.restart_size == sizeof(fixture.relaunch));
    CHECK(fixture.relaunch.magic == WINE_DISPLAY_RELAUNCH_MAGIC && fixture.relaunch.kind == WINE_DISPLAY_RELAUNCH_TRIAL);
    fixture.restart_locked = true;
    fixture.log_suspended = false;
    fixture.fail_restart = true;
    CHECK(wine_bridge_display_trial_restart(runtime) == RUNTIME_STATUS_IO_ERROR);
    CHECK(fixture.restart_locked && !fixture.log_suspended && fixture.restart_relocks == 1 && fixture.log_resumes == 1);
    fixture.fail_commit = true;
    CHECK(wine_bridge_display_restart(runtime) == RUNTIME_STATUS_IO_ERROR);
    CHECK(wine_bridge_display_trial_restart(runtime) == RUNTIME_STATUS_IO_ERROR);
    CHECK(fixture.restarts == 3 && fixture.log_suspends == 3 && fixture.log_flushes == 2 && fixture.errors == 2);
    active = NULL;
}
