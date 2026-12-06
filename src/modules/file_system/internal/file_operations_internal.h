#ifndef CARAFE_FILE_OPERATIONS_INTERNAL_H
#define CARAFE_FILE_OPERATIONS_INTERNAL_H

#include "file_system_internal.h"

static inline bool file_system_access_writable(uint32_t access)
{
    return (access & (FILE_SYSTEM_WRITE_DATA | FILE_SYSTEM_APPEND_DATA)) != 0;
}

__attribute__((visibility("hidden")))
FileSystemStatus file_system_current_info_locked(FileSystemState *state, FileSystemOpenFile *file, struct stat *output);
__attribute__((visibility("hidden")))
FileSystemStatus file_system_query_path_locked(FileSystemState *state, GuestProcess *process, const char *name,
                                               FileSystemInfo *output);
__attribute__((visibility("hidden")))
FileSystemStatus file_system_read_file_locked(FileSystemState *state, FileSystemOpenFile *file,
                                              const FileSystemRequest *request, FileSystemIoResult *result);
__attribute__((visibility("hidden")))
FileSystemStatus file_system_write_file_locked(FileSystemState *state, FileSystemOpenFile *file,
                                               const FileSystemRequest *request, FileSystemIoResult *result);
__attribute__((visibility("hidden")))
FileSystemStatus file_system_seek_file_locked(FileSystemState *state, FileSystemOpenFile *file,
                                              const FileSystemRequest *request, uint64_t *output);
__attribute__((visibility("hidden")))
FileSystemStatus file_system_truncate_file_locked(FileSystemState *state, FileSystemOpenFile *file, uint64_t size);
__attribute__((visibility("hidden")))
FileSystemStatus file_system_prepare_open_locked(FileSystemState *state, GuestProcess *process,
                                                 const FileSystemOpenRequest *request,
                                                 FileSystemOpenFile **out_file, uint64_t *out_action);
__attribute__((visibility("hidden")))
FileSystemStatus file_system_destroy_open_file_locked(FileSystemOpenFile *file);
#ifdef __SWITCH__
FileSystemStatus file_system_suspend_save_file(FileSystemOpenFile *file, bool *directory_suspended);
FileSystemStatus file_system_resume_save_file(FileSystemOpenFile *file, bool directory_suspended);
#endif
__attribute__((visibility("hidden")))
FileSystemStatus file_system_rename_file_locked(FileSystemState *state, FileSystemOpenFile *file,
                                                const FileSystemRequest *request);

#endif
