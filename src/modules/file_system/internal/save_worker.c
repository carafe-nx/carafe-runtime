#include "save_worker.h"

#include <switch/kernel/svc.h>

#include "logging.h"

enum { SAVE_POLL_NS = 200 * 1000 * 1000, SAVE_STOP_WAIT_NS = 1000 * 1000 };

static pthread_mutex_t exit_lock_mutex = PTHREAD_MUTEX_INITIALIZER;

RuntimeStatus file_system_save_worker_set_exit_lock(FileSystemSaveWorker *worker, bool locked, bool *previous)
{
    if (pthread_mutex_lock(&exit_lock_mutex))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    if (previous)
        *previous = worker->exit_locked;
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (locked && atomic_load(&worker->exit_requested))
        status = RUNTIME_STATUS_BUSY;
    else if (worker->exit_locked != locked) {
        Result result = locked ? appletLockExit() : appletUnlockExit();
        if (R_SUCCEEDED(result))
            worker->exit_locked = locked;
        else
            status = RUNTIME_STATUS_IO_ERROR;
    }
    return pthread_mutex_unlock(&exit_lock_mutex) == 0 ? status : RUNTIME_STATUS_INTERNAL_ERROR;
}

static void release_exit_lock(FileSystemSaveWorker *worker)
{
    if (file_system_save_worker_set_exit_lock(worker, false, NULL) != RUNTIME_STATUS_OK)
        (void)logging_write(worker->runtime, "file_system: could not unlock applet exit");
}

static void report_commit_error(RuntimeContext *runtime, FileSystemStatus status)
{
    if (status != FILE_SYSTEM_SUCCESS)
        (void)logging_write(runtime, "file_system: quiesced NAND commit failed");
}

static void save_applet_hook(AppletHookType hook, void *context)
{
    FileSystemSaveWorker *worker = context;
    if (hook == AppletHookType_OnExitRequest || hook == AppletHookType_OnOperationMode ||
        (hook == AppletHookType_OnFocusState && appletGetFocusState() != AppletFocusState_InFocus))
        report_commit_error(worker->runtime, file_system_commit_save_quiesced(worker->runtime));
    if (hook == AppletHookType_OnExitRequest) {
        atomic_store(&worker->exit_requested, true);
        release_exit_lock(worker);
    }
}

static void *save_commit_worker(void *context)
{
    FileSystemSaveWorker *worker = context;
    Event *messages = appletGetMessageEvent();
    while (!atomic_load(&worker->stop_requested) && !atomic_load(&worker->exit_requested)) {
        if (messages && eventActive(messages)) {
            if (R_SUCCEEDED(eventWait(messages, SAVE_POLL_NS)) && !appletMainLoop())
                atomic_store(&worker->exit_requested, true);
        } else {
            svcSleepThread(SAVE_POLL_NS);
        }
        if (file_system_flush_sd_writes())
            (void)logging_write(worker->runtime, "file_system: SD write flush failed");
        if (!atomic_load(&worker->exit_requested))
            report_commit_error(worker->runtime, file_system_commit_save_when_due(worker->runtime));
    }
    atomic_store(&worker->finished, true);
    return NULL;
}

RuntimeStatus file_system_start_save_worker(FileSystemSaveWorker *worker, RuntimeContext *runtime)
{
    worker->runtime = runtime;
    atomic_init(&worker->stop_requested, false);
    atomic_init(&worker->finished, false);
    atomic_init(&worker->exit_requested, false);
    Event *messages = appletGetMessageEvent();
    if (messages && eventActive(messages) &&
        file_system_save_worker_set_exit_lock(worker, true, NULL) != RUNTIME_STATUS_OK)
        (void)logging_write(runtime, "file_system: could not lock applet exit");
    appletHook(&worker->applet_hook, save_applet_hook, worker);
    if (pthread_create(&worker->thread, NULL, save_commit_worker, worker)) {
        appletUnhook(&worker->applet_hook);
        release_exit_lock(worker);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    worker->started = true;
    return RUNTIME_STATUS_OK;
}

void file_system_stop_save_worker(FileSystemSaveWorker *worker)
{
    if (!worker->started)
        return;
    atomic_store(&worker->stop_requested, true);
    if (pthread_join(worker->thread, NULL)) {
        (void)logging_write(worker->runtime, "file_system: could not join save worker");
        while (!atomic_load(&worker->finished))
            svcSleepThread(SAVE_STOP_WAIT_NS);
    }
    appletUnhook(&worker->applet_hook);
    report_commit_error(worker->runtime, file_system_commit_save_quiesced(worker->runtime));
    release_exit_lock(worker);
    worker->started = false;
}
