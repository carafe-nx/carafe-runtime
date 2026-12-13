#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "file_system_internal.h"

static bool is_save_path(const char *path)
{
    return path && !strncmp(path, "save:/", sizeof("save:/") - 1);
}

void file_system_note_save_write(FileSystemState *state, const char *path, uint64_t bytes)
{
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
    file_system_invalidate_path_stats(state, path);
    file_system_note_save_write(state, path, 0);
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
    if (file->descriptor < 0 || file->pak)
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
    bool dirty = force || file_system_times_pending();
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
        *action_status = all_states ? action(context) : file_system_commit_times(action, context);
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

RuntimeStatus file_system_set_exit_lock(RuntimeContext *runtime, bool locked, bool *previous)
{
#ifdef __SWITCH__
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        return RUNTIME_STATUS_NOT_FOUND;
    RuntimeStatus status = file_system_save_worker_set_exit_lock(&state->save_worker, locked, previous);
    file_system_unlock_state();
    return status;
#else
    (void)runtime;
    (void)locked;
    if (previous)
        *previous = false;
    return RUNTIME_STATUS_OK;
#endif
}

bool file_system_exit_requested(RuntimeContext *runtime)
{
#ifdef __SWITCH__
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        return false;
    bool requested = atomic_load(&state->save_worker.exit_requested);
    file_system_unlock_state();
    return requested;
#else
    (void)runtime;
    return false;
#endif
}

#ifdef __SWITCH__
FileSystemStatus file_system_commit_save_when_due(RuntimeContext *runtime)
{
    enum { SAVE_QUIET_NS = 1000 * 1000 * 1000, SAVE_JOURNAL_THRESHOLD = 32 * 1024 * 1024 };
    FileSystemState *state = file_system_lock_state(runtime);
    if (!state)
        return FILE_SYSTEM_INVALID_PARAMETER;
    for (FileSystemState *other = file_system_title_states_locked(); other; other = other->next) {
        if (other->staging_title_save) {
            file_system_unlock_state();
            return FILE_SYSTEM_SUCCESS;
        }
    }
    uint64_t now = armGetSystemTick();
    uint64_t generation = file_system_times_generation();
    if (generation != state->save_observed_generation && file_system_times_pending()) {
        state->save_observed_generation = generation;
        file_system_note_save_write(state, "save:/", 0);
    }
    const uint64_t max_delay_ns = UINT64_C(10000000000);
    FileSystemStatus status = FILE_SYSTEM_SUCCESS;
    if (state->save_dirty && (state->save_dirty_bytes >= SAVE_JOURNAL_THRESHOLD ||
        now - state->save_last_change >= armNsToTicks(SAVE_QUIET_NS) ||
        now - state->save_dirty_since >= armNsToTicks(max_delay_ns)))
        status = file_system_commit_mutations(state);
    file_system_unlock_state();
    return status;
}
#endif
