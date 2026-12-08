#ifndef CARAFE_SAVE_WORKER_H
#define CARAFE_SAVE_WORKER_H

#include <pthread.h>
#include <stdatomic.h>
#include <switch/services/applet.h>

#include "file_system.h"

typedef struct FileSystemSaveWorker {
    RuntimeContext *runtime;
    AppletHookCookie applet_hook;
    pthread_t thread;
    atomic_bool stop_requested;
    atomic_bool finished;
    atomic_bool exit_requested;
    bool exit_locked;
    bool started;
} FileSystemSaveWorker;

RuntimeStatus file_system_start_save_worker(FileSystemSaveWorker *worker, RuntimeContext *runtime);
void file_system_stop_save_worker(FileSystemSaveWorker *worker);
RuntimeStatus file_system_save_worker_set_exit_lock(FileSystemSaveWorker *worker, bool locked, bool *previous);
FileSystemStatus file_system_commit_save_when_due(RuntimeContext *runtime);
int file_system_flush_sd_writes(void);

#endif
