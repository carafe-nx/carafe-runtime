#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "file_system_internal.h"
#include "logging.h"

static bool is_save_path(const char *path)
{
    return path && !strncmp(path, "save:/", sizeof("save:/") - 1);
}

void file_system_note_write(FileSystemState *state, const char *path, uint64_t bytes)
{
    file_system_invalidate_stats(state);
    if (!is_save_path(path))
        return;
#ifdef __SWITCH__
    state->save_last_change = armGetSystemTick();
    if (!state->save_dirty)
        state->save_dirty_since = state->save_last_change;
#endif
    state->save_dirty = true;
    state->save_dirty_bytes = bytes > UINT64_MAX - state->save_dirty_bytes
        ? UINT64_MAX : state->save_dirty_bytes + bytes;
}

void file_system_note_mutation(FileSystemState *state, const char *path)
{
    file_system_note_write(state, path, 0);
}

static bool save_writer(const FileSystemOpenFile *file)
{
    return file->descriptor >= 0 && file->descriptor_mode != O_RDONLY && is_save_path(file->path);
}

static FileSystemStatus prepare_writers(FileSystemState *state)
{
    for (FileSystemOpenFile *file = state->files; file; file = file->next) {
        if (save_writer(file)) {
            file->descriptor_offset = lseek(file->descriptor, 0, SEEK_CUR);
            if (file->descriptor_offset == (off_t)-1)
                return file_system_status_from_errno(errno);
        }
    }
    FileSystemStatus status = file_system_drain_writes(state);
    for (FileSystemOpenFile *file = state->files; file; file = file->next) {
        if (!save_writer(file))
            continue;
        if (lseek(file->descriptor, file->descriptor_offset, SEEK_SET) == (off_t)-1 &&
            status == FILE_SYSTEM_SUCCESS)
            status = file_system_status_from_errno(errno);
        if (status == FILE_SYSTEM_SUCCESS && fsync(file->descriptor))
            status = file_system_status_from_errno(errno);
    }
    return status;
}

FileSystemStatus file_system_suspend_descriptor(FileSystemOpenFile *file)
{
    if (file->descriptor < 0)
        return FILE_SYSTEM_SUCCESS;
    off_t offset = lseek(file->descriptor, 0, SEEK_CUR);
    if (offset == (off_t)-1)
        return file_system_status_from_errno(errno);
    int descriptor = file->descriptor;
    file->descriptor = -1;
    file->descriptor_offset = offset;
    file->descriptor_suspended = true;
    return close(descriptor) ? file_system_status_from_errno(errno) : FILE_SYSTEM_SUCCESS;
}

FileSystemStatus file_system_resume_descriptor(FileSystemOpenFile *file)
{
    if (!file->descriptor_suspended)
        return FILE_SYSTEM_SUCCESS;
    int descriptor = open(file->path, file->descriptor_mode);
    if (descriptor < 0)
        return file_system_status_from_errno(errno);
    if (lseek(descriptor, file->descriptor_offset, SEEK_SET) == (off_t)-1) {
        FileSystemStatus status = file_system_status_from_errno(errno);
        return close(descriptor) ? FILE_SYSTEM_IO_DEVICE_ERROR : status;
    }
    file->descriptor = descriptor;
    file->descriptor_suspended = false;
    return FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus suspend_writers(FileSystemState *state)
{
    for (FileSystemOpenFile *file = state->files; file; file = file->next) {
        if (save_writer(file)) {
            FileSystemStatus status = file_system_suspend_descriptor(file);
            if (status != FILE_SYSTEM_SUCCESS)
                return status;
        }
    }
    return FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus resume_writers(FileSystemState *state)
{
    FileSystemStatus status = FILE_SYSTEM_SUCCESS;
    for (FileSystemOpenFile *file = state->files; file; file = file->next) {
        FileSystemStatus resumed = file_system_resume_descriptor(file);
        if (status == FILE_SYSTEM_SUCCESS)
            status = resumed;
    }
    return status;
}

static FileSystemStatus run_save_action(FileSystemState *first, bool all_states, bool force,
                                       FileSystemSaveCommit action, void *context, RuntimeStatus *action_status)
{
    FileSystemStatus status = FILE_SYSTEM_SUCCESS;
    bool dirty = force;
    for (FileSystemState *state = first; state; state = all_states ? state->next : NULL) {
        dirty |= state->save_dirty;
        FileSystemStatus resumed = resume_writers(state);
        if (resumed != FILE_SYSTEM_SUCCESS)
            status = resumed;
    }
    if (status != FILE_SYSTEM_SUCCESS || !dirty)
        return status;
    for (FileSystemState *state = first; state; state = all_states ? state->next : NULL) {
        status = prepare_writers(state);
        if (status != FILE_SYSTEM_SUCCESS)
            return status;
    }
    for (FileSystemState *state = first; state && status == FILE_SYSTEM_SUCCESS;
         state = all_states ? state->next : NULL)
        status = suspend_writers(state);
    if (status == FILE_SYSTEM_SUCCESS) {
        *action_status = action ? action(context) : RUNTIME_STATUS_OK;
        if (*action_status != RUNTIME_STATUS_OK)
            status = FILE_SYSTEM_IO_DEVICE_ERROR;
        else
            for (FileSystemState *state = first; state; state = all_states ? state->next : NULL) {
                state->save_dirty = false;
                state->save_dirty_bytes = 0;
            }
    }
    for (FileSystemState *state = first; state; state = all_states ? state->next : NULL) {
        FileSystemStatus resumed = resume_writers(state);
        if (status == FILE_SYSTEM_SUCCESS)
            status = resumed;
    }
    return status;
}

FileSystemStatus file_system_commit_save_locked(FileSystemState *state, FileSystemSaveCommit commit, void *context)
{
    RuntimeStatus action_status = RUNTIME_STATUS_OK;
    return run_save_action(state, false, false, commit, context, &action_status);
}

#ifdef __SWITCH__
RuntimeStatus file_system_run_title_save_action_locked(FileSystemState *first, FileSystemSaveCommit action,
                                                      void *context, bool force)
{
    RuntimeStatus action_status = RUNTIME_STATUS_OK;
    FileSystemStatus status = run_save_action(first, true, force, action, context, &action_status);
    return action_status != RUNTIME_STATUS_OK ? action_status : file_system_status_to_runtime(status);
}
#endif

FileSystemStatus file_system_commit_mutations(FileSystemState *state)
{
#ifdef __SWITCH__
    (void)state;
    if (file_system_run_title_save_action_locked(file_system_title_states_locked(),
                                                file_system_commit_save_device, NULL, false) != RUNTIME_STATUS_OK)
        return FILE_SYSTEM_IO_DEVICE_ERROR;
    return FILE_SYSTEM_SUCCESS;
#else
    return file_system_commit_save_locked(state, NULL, NULL);
#endif
}

FileSystemStatus file_system_commit_save_quiesced(RuntimeContext *runtime)
{
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        return FILE_SYSTEM_INVALID_PARAMETER;
    FileSystemStatus status = file_system_commit_mutations(state);
    file_system_unlock_state();
    return status;
}

#ifdef __SWITCH__
enum {
    SAVE_POLL_NS = 250 * 1000 * 1000,
    SAVE_QUIET_NS = 1000 * 1000 * 1000,
    SAVE_JOURNAL_THRESHOLD = 32 * 1024 * 1024
};

static void release_exit_lock(FileSystemState *state)
{
    if (atomic_exchange(&state->save_exit_locked, false) && R_FAILED(appletUnlockExit()))
        (void)logging_write(state->runtime, "file_system: could not unlock applet exit");
}

static void report_commit_error(RuntimeContext *runtime, FileSystemStatus status)
{
    if (status != FILE_SYSTEM_SUCCESS)
        (void)logging_write(runtime, "file_system: quiesced NAND commit failed");
}

static void save_applet_hook(AppletHookType hook, void *context)
{
    FileSystemState *state = context;
    if (hook == AppletHookType_OnExitRequest || hook == AppletHookType_OnOperationMode ||
        (hook == AppletHookType_OnFocusState && appletGetFocusState() != AppletFocusState_InFocus))
        report_commit_error(state->runtime, file_system_commit_save_quiesced(state->runtime));
    if (hook == AppletHookType_OnExitRequest)
        release_exit_lock(state);
}

static void commit_when_due(RuntimeContext *runtime)
{
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        return;
    uint64_t now = armGetSystemTick();
    const uint64_t max_delay_ns = UINT64_C(10000000000);
    FileSystemStatus status = FILE_SYSTEM_SUCCESS;
    if (state->save_dirty && (state->save_dirty_bytes >= SAVE_JOURNAL_THRESHOLD ||
        now - state->save_last_change >= armNsToTicks(SAVE_QUIET_NS) ||
        now - state->save_dirty_since >= armNsToTicks(max_delay_ns)))
        status = file_system_commit_mutations(state);
    file_system_unlock_state();
    report_commit_error(runtime, status);
}

static void *save_commit_worker(void *context)
{
    FileSystemState *state = context;
    Event *messages = appletGetMessageEvent();
    while (!atomic_load(&state->save_worker_stop)) {
        if (messages && eventActive(messages)) {
            if (R_SUCCEEDED(eventWait(messages, SAVE_POLL_NS)) && !appletMainLoop())
                messages = NULL;
        } else {
            svcSleepThread(SAVE_POLL_NS);
        }
        commit_when_due(state->runtime);
    }
    return NULL;
}

RuntimeStatus file_system_start_save_worker(FileSystemState *state)
{
    atomic_init(&state->save_worker_stop, false);
    atomic_init(&state->save_exit_locked, false);
    Event *messages = appletGetMessageEvent();
    if (messages && eventActive(messages)) {
        if (R_SUCCEEDED(appletLockExit()))
            atomic_store(&state->save_exit_locked, true);
        else
            (void)logging_write(state->runtime, "file_system: could not lock applet exit");
    }
    appletHook(&state->applet_hook, save_applet_hook, state);
    if (pthread_create(&state->save_worker, NULL, save_commit_worker, state)) {
        appletUnhook(&state->applet_hook);
        release_exit_lock(state);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    state->save_worker_started = true;
    return RUNTIME_STATUS_OK;
}

void file_system_stop_save_worker(FileSystemState *state)
{
    if (!state->save_worker_started)
        return;
    atomic_store(&state->save_worker_stop, true);
    if (pthread_join(state->save_worker, NULL))
        abort();
    appletUnhook(&state->applet_hook);
    report_commit_error(state->runtime, file_system_commit_save_quiesced(state->runtime));
    release_exit_lock(state);
}
#endif
