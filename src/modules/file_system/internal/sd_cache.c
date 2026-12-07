#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "file_system_internal.h"

static FileSystemStatEntry *stat_slot(FileSystemState *state, const char *path)
{
    uint32_t hash = file_system_utf8_case_hash(path, UINT32_C(2166136261));
    return &state->stats[hash % FILE_SYSTEM_STAT_SLOTS];
}

static uint64_t data_generation(const char *path)
{
    if (!strncmp(path, "save:/", sizeof("save:/") - 1))
        return file_system_times_generation();
#ifdef __SWITCH__
    if (!strncmp(path, "sdmc:/", sizeof("sdmc:/") - 1))
        return file_system_sd_data_generation();
#endif
    return 0;
}

static bool matches_stat(const FileSystemStatEntry *entry, const char *path)
{
    if (!entry->path || entry->generation != file_system_tree_generation(path))
        return false;
    if (!strcmp(entry->path, path))
        return true;
    if (!entry->missing_casefolded)
        return false;
    const char *leaf = strrchr(path, '/');
    size_t parent_length = leaf ? (size_t)(leaf + 1 - path) : 0;
    return !strncmp(entry->path, path, parent_length) &&
        file_system_utf8_equal(entry->path + parent_length, path + parent_length);
}

FileSystemNativeEntryType file_system_cached_type(FileSystemState *state, const char *path, bool *missing_casefolded)
{
    FileSystemStatEntry *entry = stat_slot(state, path);
    bool hit = matches_stat(entry, path);
    if (missing_casefolded)
        *missing_casefolded = hit && entry->missing_casefolded;
    return hit ? entry->type : FILE_SYSTEM_NATIVE_ENTRY_UNKNOWN;
}

static FileSystemStatEntry *store_type(FileSystemState *state, const char *path, FileSystemNativeEntryType type,
                                       uint64_t generation)
{
    FileSystemStatEntry *entry = stat_slot(state, path);
    if (!entry->path || strcmp(entry->path, path)) {
        char *copy = strdup(path);
        if (!copy)
            return NULL;
        free(entry->path);
        entry->path = copy;
    }
    entry->type = type;
    entry->generation = generation;
    entry->has_stat = false;
    entry->missing_casefolded = false;
    return entry;
}

void file_system_cache_type(FileSystemState *state, const char *path, FileSystemNativeEntryType type,
                            bool missing_casefolded, uint64_t generation)
{
    FileSystemStatEntry *entry = store_type(state, path, type, generation);
    if (entry)
        entry->missing_casefolded = missing_casefolded;
}

int file_system_cached_stat(FileSystemState *state, const char *path, struct stat *out_info)
{
    FileSystemStatEntry *entry = stat_slot(state, path);
    if (matches_stat(entry, path)) {
        if (entry->type == FILE_SYSTEM_NATIVE_ENTRY_MISSING) {
            errno = ENOENT;
            return -1;
        }
        if (entry->has_stat && entry->stat_generation == data_generation(path)) {
            *out_info = entry->value;
            return 0;
        }
    }

    uint64_t generation = file_system_tree_generation(path);
    uint64_t stat_generation = data_generation(path);
    int result = stat(path, out_info);
    int error = result ? errno : 0;
    if (error == ENOENT)
        file_system_cache_type(state, path, FILE_SYSTEM_NATIVE_ENTRY_MISSING, false, generation);
    else if (!result && !file_system_section_stat_is_live(state, path, out_info)) {
        entry = store_type(state, path, S_ISDIR(out_info->st_mode) ? FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY :
                                                                    FILE_SYSTEM_NATIVE_ENTRY_FILE, generation);
        if (entry) {
            entry->value = *out_info;
            entry->stat_generation = stat_generation;
            entry->has_stat = true;
        }
    }
    errno = error;
    return result;
}

static void clear_stat(FileSystemStatEntry *entry)
{
    free(entry->path);
    entry->path = NULL;
}

void file_system_invalidate_stats(FileSystemState *state)
{
    for (size_t index = 0; index < FILE_SYSTEM_STAT_SLOTS; ++index)
        clear_stat(&state->stats[index]);
}

void file_system_invalidate_file_stats(FileSystemState *state, const char *path, FileSystemIdentity identity)
{
    for (size_t index = 0; index < FILE_SYSTEM_STAT_SLOTS; ++index) {
        FileSystemStatEntry *entry = &state->stats[index];
        if (entry->path && (file_system_utf8_equal(entry->path, path) ||
            (entry->has_stat && file_system_identity_equal(identity, file_system_identity(&entry->value)))))
            clear_stat(entry);
    }
}

void file_system_invalidate_path_stats(FileSystemState *state, const char *path)
{
    const char *last_separator = strrchr(path, '/');
    for (size_t index = 0; index < FILE_SYSTEM_STAT_SLOTS; ++index) {
        FileSystemStatEntry *entry = &state->stats[index];
        if (!entry->path)
            continue;
        const char *suffix;
        bool descendant = file_system_utf8_prefix(entry->path, path, &suffix) && (!*suffix || *suffix == '/');
        bool parent = last_separator && file_system_utf8_prefix(path, entry->path, &suffix) &&
            (suffix == last_separator || suffix == last_separator + 1);
        if (descendant || parent)
            clear_stat(entry);
    }
}

void file_system_invalidate_reads(FileSystemState *state, const FileSystemOpenFile *file)
{
    for (size_t index = 0; index < FILE_SYSTEM_READ_SLOTS; ++index) {
        FileSystemReadBlock *block = &state->reads[index];
        if (block->file && (!file || file_system_same_file(block->file, file)))
            block->file = NULL;
    }
}

void file_system_destroy_cache(FileSystemState *state)
{
    file_system_invalidate_stats(state);
    for (size_t index = 0; index < FILE_SYSTEM_READ_SLOTS; ++index)
        free(state->reads[index].data);
    free(state->write_data);
}

static bool seek_native(int descriptor, uint64_t position)
{
    off_t offset = (off_t)position;
    if (offset < 0 || (uint64_t)offset != position) {
        errno = EOVERFLOW;
        return false;
    }
    return lseek(descriptor, offset, SEEK_SET) != (off_t)-1;
}

FileSystemStatus file_system_native_read(int descriptor, uint64_t offset, void *buffer, size_t size,
                                          size_t *out_count)
{
    *out_count = 0;
    if (!size)
        return FILE_SYSTEM_SUCCESS;
    if (!seek_native(descriptor, offset))
        return file_system_status_from_errno(errno);
    while (*out_count < size) {
        ssize_t count = read(descriptor, (unsigned char *)buffer + *out_count, size - *out_count);
        if (!count)
            break;
        if (count < 0) {
            if (errno == EINTR)
                continue;
            if (!*out_count)
                return file_system_status_from_errno(errno);
            break;
        }
        *out_count += (size_t)count;
    }
    return FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus native_write(int descriptor, uint64_t offset, const void *buffer, size_t size,
                                      size_t *out_count)
{
    *out_count = 0;
    if (!size)
        return FILE_SYSTEM_SUCCESS;
    if (!seek_native(descriptor, offset))
        return file_system_status_from_errno(errno);
    while (*out_count < size) {
        ssize_t count = write(descriptor, (const unsigned char *)buffer + *out_count, size - *out_count);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return count ? file_system_status_from_errno(errno) : FILE_SYSTEM_IO_DEVICE_ERROR;
        *out_count += (size_t)count;
    }
    return FILE_SYSTEM_SUCCESS;
}

FileSystemStatus file_system_drain_writes(FileSystemState *state)
{
    if (!state->write_size)
        return FILE_SYSTEM_SUCCESS;
    file_system_invalidate_file_stats(state, state->write_file->path, state->write_file->identity);
    size_t written;
    FileSystemStatus status = native_write(state->write_file->descriptor, state->write_offset,
                                           state->write_data, state->write_size, &written);
    state->write_size -= written;
    state->write_offset += written;
    if (state->write_size)
        memmove(state->write_data, state->write_data + written, state->write_size);
    else
        state->write_file = NULL;
    return status;
}

static FileSystemReadBlock *find_read_block(FileSystemState *state, const FileSystemOpenFile *file, uint64_t offset)
{
    for (size_t index = 0; index < FILE_SYSTEM_READ_SLOTS; ++index) {
        FileSystemReadBlock *block = &state->reads[index];
        if (block->file == file && block->offset == offset && block->generation == data_generation(file->path))
            return block;
    }
    return NULL;
}

static FileSystemStatus fill_read_block(FileSystemState *state, const FileSystemOpenFile *file, uint64_t offset,
                                        FileSystemReadBlock **out_block)
{
    FileSystemReadBlock *block = &state->reads[state->read_victim];
    state->read_victim = (state->read_victim + 1) % FILE_SYSTEM_READ_SLOTS;
    if (!block->data)
        block->data = malloc(FILE_SYSTEM_READ_BLOCK);
    if (!block->data)
        return FILE_SYSTEM_NO_MEMORY;
    block->file = NULL;
    block->generation = data_generation(file->path);
    FileSystemStatus status = file_system_native_read(file->descriptor, offset, block->data,
                                                      FILE_SYSTEM_READ_BLOCK, &block->size);
    if (status != FILE_SYSTEM_SUCCESS)
        return status;
    block->file = file;
    block->offset = offset;
    *out_block = block;
    return FILE_SYSTEM_SUCCESS;
}

FileSystemStatus file_system_cache_read(FileSystemState *state, const FileSystemOpenFile *file,
                                         uint64_t offset, void *buffer, size_t size, size_t *out_count)
{
    *out_count = 0;
    FileSystemStatus status = file_system_drain_writes(state);
    if (status != FILE_SYSTEM_SUCCESS || !size)
        return status;
    if (size >= FILE_SYSTEM_DIRECT_IO || file_system_has_section(state, file))
        return file_system_native_read(file->descriptor, offset, buffer, size, out_count);
    while (*out_count < size) {
        uint64_t position = offset + *out_count;
        uint64_t block_offset = position - position % FILE_SYSTEM_READ_BLOCK;
        size_t in_block = (size_t)(position - block_offset);
        FileSystemReadBlock *block = find_read_block(state, file, block_offset);
        if (!block) {
            status = fill_read_block(state, file, block_offset, &block);
            if (status == FILE_SYSTEM_NO_MEMORY) {
                size_t direct_count;
                status = file_system_native_read(file->descriptor, position, (unsigned char *)buffer + *out_count,
                                                 size - *out_count, &direct_count);
                *out_count += direct_count;
                return status;
            }
            if (status != FILE_SYSTEM_SUCCESS)
                return status;
        }
        if (in_block >= block->size)
            break;
        size_t count = block->size - in_block;
        if (count > size - *out_count)
            count = size - *out_count;
        memcpy((unsigned char *)buffer + *out_count, block->data + in_block, count);
        *out_count += count;
        if (block->size < FILE_SYSTEM_READ_BLOCK)
            break;
    }
    return FILE_SYSTEM_SUCCESS;
}

FileSystemStatus file_system_cache_write(FileSystemState *state, const FileSystemOpenFile *file,
                                          uint64_t offset, const void *buffer, size_t size, size_t *out_count)
{
    *out_count = 0;
    if (!size)
        return FILE_SYSTEM_SUCCESS;
    bool buffered = size < FILE_SYSTEM_DIRECT_WRITE && !file_system_has_section(state, file) &&
        !(file->options & FILE_SYSTEM_OPEN_WRITE_THROUGH);
    if (state->write_size && (!buffered || state->write_file != file ||
        offset != state->write_offset + state->write_size || size > FILE_SYSTEM_WRITE_CAPACITY - state->write_size)) {
        FileSystemStatus status = file_system_drain_writes(state);
        if (status != FILE_SYSTEM_SUCCESS)
            return status;
    }
    file_system_invalidate_reads(state, file);
    file_system_note_save_write(state, file->path, size);
    if (buffered && !state->write_data)
        state->write_data = malloc(FILE_SYSTEM_WRITE_CAPACITY);
    if (!buffered || !state->write_data) {
        FileSystemStatus status = native_write(file->descriptor, offset, buffer, size, out_count);
        file_system_invalidate_file_stats(state, file->path, file->identity);
        if (status == FILE_SYSTEM_SUCCESS && (file->options & FILE_SYSTEM_OPEN_WRITE_THROUGH) &&
            fsync(file->descriptor))
            return file_system_status_from_errno(errno);
        return status;
    }
    if (!state->write_size) {
        state->write_file = file;
        state->write_offset = offset;
    }
    memcpy(state->write_data + state->write_size, buffer, size);
    state->write_size += size;
    *out_count = size;
    return FILE_SYSTEM_SUCCESS;
}
