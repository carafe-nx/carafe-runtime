#include <stdlib.h>

#include "file_system_internal.h"

FileSystemIdentity file_system_identity(const struct stat *info)
{
    return (FileSystemIdentity){
        .volume = (uint64_t)info->st_dev,
        .file = (uint64_t)info->st_ino,
        .valid = info->st_ino != 0
    };
}

bool file_system_identity_equal(FileSystemIdentity first, FileSystemIdentity second)
{
    return first.valid && second.valid && first.volume == second.volume && first.file == second.file;
}

bool file_system_same_file(const FileSystemOpenFile *first, const FileSystemOpenFile *second)
{
    if (first->route || second->route)
        return false;
    if (first->identity.valid && second->identity.valid)
        return file_system_identity_equal(first->identity, second->identity);
    return file_system_utf8_equal(first->path, second->path);
}

static uint32_t access_share_mask(uint32_t access)
{
    uint32_t share = 0;
    if (access & (FILE_SYSTEM_READ_DATA | FILE_SYSTEM_EXECUTE))
        share |= FILE_SYSTEM_SHARE_READ;
    if (access & (FILE_SYSTEM_WRITE_DATA | FILE_SYSTEM_APPEND_DATA))
        share |= FILE_SYSTEM_SHARE_WRITE;
    if (access & FILE_SYSTEM_DELETE_ACCESS)
        share |= FILE_SYSTEM_SHARE_DELETE;
    return share;
}

FileSystemStatus file_system_check_sharing(const FileSystemState *state, const FileSystemOpenFile *file)
{
    uint32_t requested = access_share_mask(file->access);
    for (const FileSystemOpenFile *opened = state->files; opened; opened = opened->next) {
        if (!file_system_same_file(opened, file))
            continue;
        if (opened->pending_delete)
            return FILE_SYSTEM_DELETE_PENDING;
        uint32_t existing = access_share_mask(opened->access);
        if (requested & ~opened->share || (requested && (existing & ~file->share)))
            return FILE_SYSTEM_SHARING_VIOLATION;
    }
    return FILE_SYSTEM_SUCCESS;
}

bool file_system_range_conflict(const FileSystemState *state, const FileSystemOpenFile *file,
                                uint64_t offset, uint64_t size, uint32_t key, bool writing, bool locking)
{
    if (!size)
        return false;
    uint64_t end = offset + size;
    for (const FileSystemOpenFile *owner = state->files; owner; owner = owner->next) {
        if (!owner->locks || !file_system_same_file(owner, file))
            continue;
        for (const FileSystemRangeLock *lock = owner->locks; lock; lock = lock->next) {
            if (offset >= lock->end || lock->start >= end)
                continue;
            bool own_key = owner == file && lock->key == key;
            if (locking ? (writing || lock->exclusive)
                        : (lock->exclusive && !own_key) || (writing && !lock->exclusive))
                return true;
        }
    }
    return false;
}

static bool valid_range(const FileSystemRequest *request)
{
    return request->arguments.range.length &&
        request->arguments.range.offset <= UINT64_MAX - request->arguments.range.length;
}

FileSystemStatus file_system_lock_range(FileSystemState *state, FileSystemOpenFile *file,
                                        const FileSystemRequest *request)
{
    if (!valid_range(request))
        return FILE_SYSTEM_INVALID_PARAMETER;
    if (!(file->access & (FILE_SYSTEM_READ_DATA | FILE_SYSTEM_WRITE_DATA | FILE_SYSTEM_APPEND_DATA)))
        return FILE_SYSTEM_ACCESS_DENIED;
    uint64_t offset = request->arguments.range.offset;
    uint64_t length = request->arguments.range.length;
    uint32_t key = request->arguments.range.key;
    bool exclusive = request->arguments.range.exclusive;
    if (file_system_range_conflict(state, file, offset, length, key, exclusive, true))
        return FILE_SYSTEM_LOCK_NOT_GRANTED;
    FileSystemRangeLock *lock = malloc(sizeof(*lock));
    if (!lock)
        return FILE_SYSTEM_NO_MEMORY;
    *lock = (FileSystemRangeLock){.next = file->locks, .start = offset, .end = offset + length,
                                 .key = key, .exclusive = exclusive};
    file->locks = lock;
    return FILE_SYSTEM_SUCCESS;
}

FileSystemStatus file_system_unlock_range(FileSystemOpenFile *file, const FileSystemRequest *request)
{
    if (!valid_range(request))
        return FILE_SYSTEM_INVALID_PARAMETER;
    uint64_t start = request->arguments.range.offset;
    uint64_t end = start + request->arguments.range.length;
    for (FileSystemRangeLock **slot = &file->locks; *slot; slot = &(*slot)->next) {
        FileSystemRangeLock *lock = *slot;
        if (lock->start == start && lock->end == end && lock->key == request->arguments.range.key) {
            *slot = lock->next;
            free(lock);
            return FILE_SYSTEM_SUCCESS;
        }
    }
    return FILE_SYSTEM_RANGE_NOT_LOCKED;
}

void file_system_release_locks(FileSystemOpenFile *file)
{
    while (file->locks) {
        FileSystemRangeLock *lock = file->locks;
        file->locks = lock->next;
        free(lock);
    }
}
