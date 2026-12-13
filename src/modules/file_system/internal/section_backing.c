#ifndef __SWITCH__
#define _DEFAULT_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef __SWITCH__
#include <switch.h>
#else
#include <sys/mman.h>
#endif

#include "file_system_internal.h"
#include "game_pak.h"
#include "logging.h"
#include "memory.h"

struct FileSystemSectionBacking {
    FileSystemSectionBacking *next;
    FileSystemIdentity identity;
    char *path;
    size_t size;
    bool writable;
#ifdef __SWITCH__
    unsigned char *source;
    bool aliased;
#else
    int descriptor;
#endif
};

bool file_system_has_section(const FileSystemState *state, const FileSystemOpenFile *file)
{
    for (const FileSystemSectionBacking *section = state->sections; section; section = section->next) {
        if (section->identity.valid && file->identity.valid) {
            if (file_system_identity_equal(section->identity, file->identity))
                return true;
        } else if (file_system_utf8_equal(section->path, file->path)) {
            return true;
        }
    }
    return false;
}

bool file_system_section_stat_is_live(const FileSystemState *state, const char *path, const struct stat *info)
{
    if (!state->writable_section_count || !strncmp(path, "romfs:/", sizeof("romfs:/") - 1))
        return false;
    FileSystemIdentity identity = file_system_identity(info);
    for (const FileSystemSectionBacking *section = state->sections; section; section = section->next) {
        if (section->writable && (file_system_identity_equal(section->identity, identity) ||
            file_system_utf8_equal(section->path, path)))
            return true;
    }
    return false;
}

#ifdef __SWITCH__

enum {
    FILE_SYSTEM_SVC_SET_PROCESS_PERMISSION = 0x73,
    FILE_SYSTEM_SVC_MAP_PROCESS_CODE = 0x77,
    FILE_SYSTEM_SVC_UNMAP_PROCESS_CODE = 0x78
};

static bool section_alias_available(void)
{
    return envGetOwnProcessHandle() != INVALID_HANDLE &&
        envIsSyscallHinted(FILE_SYSTEM_SVC_SET_PROCESS_PERMISSION) &&
        envIsSyscallHinted(FILE_SYSTEM_SVC_MAP_PROCESS_CODE) &&
        envIsSyscallHinted(FILE_SYSTEM_SVC_UNMAP_PROCESS_CODE);
}

static RuntimeStatus initialize_backing(FileSystemSectionBacking *backing, FileSystemOpenFile *file,
                                        size_t size, uint64_t file_size, MemoryProtection protection)
{
    if ((protection & MEMORY_PROTECTION_WRITE) || !section_alias_available())
        return RUNTIME_STATUS_NOT_SUPPORTED;
    if (size > file_size)
        return RUNTIME_STATUS_PERMISSION_DENIED;
    backing->source = memory_switch_allocate_backing(MEMORY_PAGE_SIZE, backing->size);
    if (!backing->source)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    size_t count;
    FileSystemStatus status = file_system_native_read(file->descriptor, 0, backing->source, size, &count);
    if (status != FILE_SYSTEM_SUCCESS || count != size) {
        free(backing->source);
        return status == FILE_SYSTEM_SUCCESS ? RUNTIME_STATUS_IO_ERROR : file_system_status_to_runtime(status);
    }
    memset(backing->source + size, 0, backing->size - size);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus map_backing(void *context, void *data, uint64_t address, size_t offset,
                                 size_t size, MemoryProtection protection, void **out_alias)
{
    (void)context;
    FileSystemSectionBacking *backing = data;
    *out_alias = NULL;
    if (protection == MEMORY_PROTECTION_NONE)
        return RUNTIME_STATUS_OK;
    if (backing->aliased || (protection & MEMORY_PROTECTION_WRITE))
        return RUNTIME_STATUS_NOT_SUPPORTED;
    Handle process = envGetOwnProcessHandle();
    void *source = backing->source + offset;
    if (protection & MEMORY_PROTECTION_EXECUTE)
        armDCacheFlush(source, size);
    Result result = svcMapProcessCodeMemory(process, address, (uintptr_t)source, size);
    if (R_FAILED(result))
        return RUNTIME_STATUS_IO_ERROR;
    uint32_t permission = (protection & MEMORY_PROTECTION_READ ? Perm_R : 0) |
        (protection & MEMORY_PROTECTION_EXECUTE ? Perm_X : 0);
    result = svcSetProcessMemoryPermission(process, address, size, permission);
    if (R_FAILED(result)) {
        if (R_FAILED(svcUnmapProcessCodeMemory(process, address, (uintptr_t)source, size)))
            abort();
        return RUNTIME_STATUS_IO_ERROR;
    }
    if (protection & MEMORY_PROTECTION_EXECUTE)
        armICacheInvalidate((void *)(uintptr_t)address, size);
    backing->aliased = true;
    *out_alias = source;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus unmap_backing(void *context, void *data, void *alias, uint64_t address, size_t size)
{
    (void)context;
    if (!alias)
        return RUNTIME_STATUS_OK;
    Result result = svcUnmapProcessCodeMemory(envGetOwnProcessHandle(), address, (uintptr_t)alias, size);
    if (R_FAILED(result))
        return RUNTIME_STATUS_IO_ERROR;
    ((FileSystemSectionBacking *)data)->aliased = false;
    return RUNTIME_STATUS_OK;
}

static void destroy_backing(RuntimeContext *runtime, FileSystemSectionBacking *backing)
{
    (void)runtime;
    free(backing->source);
}

#else

static RuntimeStatus initialize_backing(FileSystemSectionBacking *backing, FileSystemOpenFile *file,
                                        size_t size, uint64_t file_size, MemoryProtection protection)
{
    bool writable = (protection & MEMORY_PROTECTION_WRITE) != 0;
    if (size > file_size && !writable)
        return RUNTIME_STATUS_PERMISSION_DENIED;
    if (writable && file->pak)
        return RUNTIME_STATUS_PERMISSION_DENIED;
    backing->descriptor = file->descriptor >= 0
        ? fcntl(file->descriptor, F_DUPFD_CLOEXEC, 0)
        : game_pak_export_host_fd(file->pak, file->pak_entry_index);
    if (backing->descriptor < 0)
        return file_system_status_to_runtime(file_system_status_from_errno(errno));
    if (size > file_size && ftruncate(backing->descriptor, (off_t)size)) {
        RuntimeStatus status = file_system_status_to_runtime(file_system_status_from_errno(errno));
        if (close(backing->descriptor))
            return RUNTIME_STATUS_IO_ERROR;
        return status;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus map_backing(void *context, void *data, uint64_t address, size_t offset,
                                 size_t size, MemoryProtection protection, void **out_alias)
{
    (void)context;
    FileSystemSectionBacking *backing = data;
    int native_protection = (protection & MEMORY_PROTECTION_READ ? PROT_READ : 0) |
        (protection & MEMORY_PROTECTION_WRITE ? PROT_WRITE : 0) |
        (protection & MEMORY_PROTECTION_EXECUTE ? PROT_EXEC : 0);
    void *result = mmap((void *)(uintptr_t)address, size, native_protection, MAP_SHARED | MAP_FIXED,
                        backing->descriptor, (off_t)offset);
    if (result == MAP_FAILED)
        return file_system_status_to_runtime(file_system_status_from_errno(errno));
    *out_alias = result;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus unmap_backing(void *context, void *backing, void *alias, uint64_t address, size_t size)
{
    (void)context;
    (void)backing;
    (void)alias;
    void *result = mmap((void *)(uintptr_t)address, size, PROT_NONE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    return result == MAP_FAILED ? RUNTIME_STATUS_IO_ERROR : RUNTIME_STATUS_OK;
}

static void destroy_backing(RuntimeContext *runtime, FileSystemSectionBacking *backing)
{
    if (close(backing->descriptor))
        (void)logging_write(runtime, "file_system: failed to close a section descriptor");
}

#endif

static RuntimeStatus make_backing(FileSystemState *state, FileSystemOpenFile *file, size_t size,
                                  MemoryProtection protection, void **out_backing)
{
    struct stat info;
    if (file->descriptor >= 0) {
        if (fstat(file->descriptor, &info))
            return file_system_status_to_runtime(file_system_status_from_errno(errno));
    } else if (file->pak && !file->pak_is_dir) {
        game_pak_stat_entry(file->pak, file->pak_entry_index, &info);
    } else {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    uint64_t file_size = (uint64_t)info.st_size;
    if (size > file_size && file_system_range_conflict(state, file, file_size, size - file_size, 0, true, false))
        return RUNTIME_STATUS_BUSY;

    FileSystemSectionBacking *backing = calloc(1, sizeof(*backing));
    if (!backing)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    backing->path = strdup(file->path);
    if (!backing->path) {
        free(backing);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    backing->size = (size + MEMORY_PAGE_SIZE - 1) & ~(MEMORY_PAGE_SIZE - 1);
    RuntimeStatus status = initialize_backing(backing, file, size, file_size, protection);
    if (status != RUNTIME_STATUS_OK) {
        free(backing->path);
        free(backing);
        return status;
    }
    backing->identity = file->identity;
    backing->writable = (protection & MEMORY_PROTECTION_WRITE) != 0;
    state->writable_section_count += backing->writable;
    backing->next = state->sections;
    state->sections = backing;
    file_system_invalidate_reads(state, file);
    if (backing->writable || size > file_size)
        file_system_invalidate_file_stats(state, file->path, file->identity);
    if (size > file_size)
        file_system_note_save_write(state, file->path, 0);
    *out_backing = backing;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus acquire_backing(void *context, GuestProcess *process, ServerHandle handle, size_t size,
                                     MemoryProtection protection, void **out_backing)
{
    if (size > INT64_MAX || size > SIZE_MAX - (MEMORY_PAGE_SIZE - 1))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    FileSystemState *state = file_system_lock_state(context);
    if (!state)
        return RUNTIME_STATUS_NOT_FOUND;
    FileSystemOpenFile *file = file_system_find_open(state, process, handle);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (file && (file->descriptor >= 0 || (file->pak && !file->pak_is_dir))) {
        status = RUNTIME_STATUS_PERMISSION_DENIED;
        if ((file->access & FILE_SYSTEM_READ_DATA) &&
            (!(protection & MEMORY_PROTECTION_WRITE) || (file->access & FILE_SYSTEM_WRITE_DATA))) {
            status = file_system_status_to_runtime(file_system_drain_writes(state));
            if (status == RUNTIME_STATUS_OK)
                status = make_backing(state, file, size, protection, out_backing);
        }
    }
    file_system_unlock_state();
    return status;
}

static void release_backing(void *context, void *data)
{
    FileSystemSectionBacking *backing = data;
    FileSystemState *state = file_system_lock_state(context);
    if (state) {
        FileSystemSectionBacking **slot = &state->sections;
        while (*slot && *slot != backing)
            slot = &(*slot)->next;
        if (*slot) {
            *slot = backing->next;
            state->writable_section_count -= backing->writable;
        }
        file_system_unlock_state();
    }
    destroy_backing(context, backing);
    free(backing->path);
    free(backing);
}

RuntimeStatus file_system_register_backing(RuntimeContext *runtime)
{
    static const MemorySectionBackingOps operations = {
        .acquire = acquire_backing, .release = release_backing, .map = map_backing, .unmap = unmap_backing
    };
    return memory_register_section_backing(runtime, &operations, runtime);
}
