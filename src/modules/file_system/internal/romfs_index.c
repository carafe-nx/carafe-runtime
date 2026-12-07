#ifndef __SWITCH__
#define _DEFAULT_SOURCE
#endif

#include <stdlib.h>
#include <string.h>

#include "file_system_internal.h"
#include "romfs_index.h"

enum { ROMFS_INITIAL_SLOTS = 256 };

typedef struct RomfsEntry {
    const struct RomfsEntry *parent;
    uint32_t hash;
    FileSystemNativeEntryType type;
    char name[];
} RomfsEntry;

typedef struct RomfsIndex {
    char *root;
    size_t root_length;
    RomfsEntry **entries;
    size_t capacity;
    size_t count;
} RomfsIndex;

static pthread_mutex_t index_mutex = PTHREAD_MUTEX_INITIALIZER;
static RomfsIndex mounted_index;

static uint32_t entry_hash(const RomfsEntry *parent, const char *name)
{
    uint32_t seed = parent ? (parent->hash ^ '/') * UINT32_C(16777619) : UINT32_C(2166136261);
    return file_system_utf8_case_hash(name, seed);
}

static size_t next_slot(size_t slot, size_t capacity)
{
    return (slot + 1) & (capacity - 1);
}

static void insert_entry(RomfsEntry **entries, size_t capacity, RomfsEntry *entry)
{
    size_t slot = entry->hash & (capacity - 1);
    while (entries[slot])
        slot = next_slot(slot, capacity);
    entries[slot] = entry;
}

static bool grow_index(RomfsIndex *index)
{
    if (index->capacity > SIZE_MAX / sizeof(*index->entries) / 2)
        return false;
    size_t capacity = index->capacity ? index->capacity * 2 : ROMFS_INITIAL_SLOTS;
    RomfsEntry **entries = calloc(capacity, sizeof(*entries));
    if (!entries)
        return false;
    for (size_t slot = 0; slot < index->capacity; ++slot) {
        if (index->entries[slot])
            insert_entry(entries, capacity, index->entries[slot]);
    }
    free(index->entries);
    index->entries = entries;
    index->capacity = capacity;
    return true;
}

static void destroy_index(RomfsIndex *index)
{
    for (size_t slot = 0; slot < index->capacity; ++slot)
        free(index->entries[slot]);
    free(index->entries);
    free(index->root);
}

static const RomfsEntry *find_entry(const RomfsIndex *index, const RomfsEntry *parent, const char *name, bool match_case)
{
    uint32_t hash = entry_hash(parent, name);
    const RomfsEntry *selected = NULL;
    size_t slot = hash & (index->capacity - 1);
    for (; index->entries[slot]; slot = next_slot(slot, index->capacity)) {
        const RomfsEntry *entry = index->entries[slot];
        if (entry->hash != hash || entry->parent != parent)
            continue;
        if (!strcmp(entry->name, name))
            return entry;
        if (!match_case && file_system_utf8_equal(entry->name, name) &&
            (!selected || strcmp(entry->name, selected->name) < 0))
            selected = entry;
    }
    return selected;
}

static RomfsEntry *add_entry(RomfsIndex *index, const RomfsEntry *parent, const char *name,
                             FileSystemNativeEntryType type)
{
    if (index->count >= index->capacity / 2 && !grow_index(index))
        return NULL;
    size_t length = strlen(name);
    RomfsEntry *entry = malloc(sizeof(*entry) + length + 1);
    if (!entry)
        return NULL;
    *entry = (RomfsEntry){.parent = parent, .hash = entry_hash(parent, name), .type = type};
    memcpy(entry->name, name, length + 1);
    insert_entry(index->entries, index->capacity, entry);
    ++index->count;
    return entry;
}

static bool dot_entry(const char *name)
{
    return name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2]));
}

static FileSystemNativeEntryType directory_entry_type(const struct dirent *entry, const char *path)
{
#if defined(DT_DIR) && defined(DT_REG) && defined(DT_UNKNOWN)
    if (entry->d_type == DT_DIR)
        return FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY;
    if (entry->d_type == DT_REG)
        return FILE_SYSTEM_NATIVE_ENTRY_FILE;
    if (entry->d_type != DT_UNKNOWN)
        return FILE_SYSTEM_NATIVE_ENTRY_UNKNOWN;
#else
    (void)entry;
#endif
    struct stat info;
#ifdef __SWITCH__
    if (stat(path, &info))
#else
    if (lstat(path, &info))
#endif
        return FILE_SYSTEM_NATIVE_ENTRY_UNKNOWN;
    if (S_ISDIR(info.st_mode))
        return FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY;
    return S_ISREG(info.st_mode) ? FILE_SYSTEM_NATIVE_ENTRY_FILE : FILE_SYSTEM_NATIVE_ENTRY_UNKNOWN;
}

static RuntimeStatus scan_directory(RomfsIndex *index, const RomfsEntry *parent, char *path, size_t parent_length)
{
    DIR *directory = opendir(path);
    if (!directory)
        return file_system_status_to_runtime(file_system_status_from_errno(errno));
    size_t name_offset = parent_length + (path[parent_length - 1] != '/');
    RuntimeStatus status = RUNTIME_STATUS_OK;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (!entry) {
            if (file_system_directory_error(errno))
                status = RUNTIME_STATUS_IO_ERROR;
            break;
        }
        if (dot_entry(entry->d_name))
            continue;
        size_t length = strlen(entry->d_name);
        if (length >= FILE_SYSTEM_NAME_CAPACITY || length >= FILE_SYSTEM_PATH_CAPACITY - name_offset) {
            status = RUNTIME_STATUS_INVALID_ARGUMENT;
            break;
        }
        path[name_offset - 1] = '/';
        memcpy(path + name_offset, entry->d_name, length + 1);
        FileSystemNativeEntryType type = directory_entry_type(entry, path);
        if (type == FILE_SYSTEM_NATIVE_ENTRY_UNKNOWN) {
            status = RUNTIME_STATUS_IO_ERROR;
            break;
        }
        RomfsEntry *indexed = add_entry(index, parent, entry->d_name, type);
        if (!indexed) {
            status = RUNTIME_STATUS_OUT_OF_MEMORY;
            break;
        }
        if (type == FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY) {
            status = scan_directory(index, indexed, path, name_offset + length);
            if (status != RUNTIME_STATUS_OK)
                break;
        }
    }
    if (closedir(directory) && status == RUNTIME_STATUS_OK)
        status = RUNTIME_STATUS_IO_ERROR;
    path[parent_length] = '\0';
    return status;
}

RuntimeStatus file_system_index_romfs_root(const char *root)
{
    size_t length = strlen(root);
    if (!length || length >= FILE_SYSTEM_PATH_CAPACITY)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RomfsIndex index = {.root = strdup(root), .root_length = length};
    if (!index.root)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    char path[FILE_SYSTEM_PATH_CAPACITY];
    memcpy(path, root, length + 1);
    RuntimeStatus status = grow_index(&index) ? scan_directory(&index, NULL, path, length) :
                                               RUNTIME_STATUS_OUT_OF_MEMORY;
    if (status == RUNTIME_STATUS_OK) {
        if (pthread_mutex_lock(&index_mutex)) {
            status = RUNTIME_STATUS_INTERNAL_ERROR;
        } else {
            RomfsIndex previous = mounted_index;
            mounted_index = index;
            index = previous;
            if (pthread_mutex_unlock(&index_mutex))
                abort();
        }
    }
    destroy_index(&index);
    return status;
}

void file_system_release_romfs_index(void)
{
    if (pthread_mutex_lock(&index_mutex))
        abort();
    RomfsIndex previous = mounted_index;
    mounted_index = (RomfsIndex){0};
    if (pthread_mutex_unlock(&index_mutex))
        abort();
    destroy_index(&previous);
}

static FileSystemStatus lookup_path(const RomfsIndex *index, const char *path, char *canonical, size_t capacity,
                                     FileSystemNativeEntryType *out_type)
{
    size_t used = index->root_length;
    if (!index->root || strncmp(path, index->root, used) ||
        (index->root[used - 1] != '/' && path[used] && path[used] != '/'))
        return FILE_SYSTEM_NOT_SUPPORTED;
    if (canonical) {
        if (used >= capacity)
            return FILE_SYSTEM_NAME_TOO_LONG;
        memcpy(canonical, index->root, used + 1);
    }
    const RomfsEntry *entry = NULL;
    path += used;
    FileSystemNativeEntryType type = FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY;
    while (*path) {
        if (type != FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY)
            return FILE_SYSTEM_NOT_A_DIRECTORY;
        while (*path == '/')
            ++path;
        if (!*path)
            break;
        size_t length = strcspn(path, "/");
        char name[FILE_SYSTEM_NAME_CAPACITY];
        if (length >= sizeof(name))
            return FILE_SYSTEM_NAME_TOO_LONG;
        memcpy(name, path, length);
        name[length] = '\0';
        if (dot_entry(name))
            return FILE_SYSTEM_NOT_SUPPORTED;
        path += length;
        entry = find_entry(index, entry, name, !canonical);
        if (!entry)
            return *path ? FILE_SYSTEM_PATH_NOT_FOUND : FILE_SYSTEM_NAME_NOT_FOUND;
        type = entry->type;
        if (canonical) {
            length = strlen(entry->name);
            bool separator = canonical[used - 1] != '/';
            if (length + separator >= capacity - used)
                return FILE_SYSTEM_NAME_TOO_LONG;
            if (separator)
                canonical[used++] = '/';
            memcpy(canonical + used, entry->name, length + 1);
            used += length;
        }
    }
    *out_type = type;
    return FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus lookup(const char *path, char *canonical, size_t capacity, FileSystemNativeEntryType *out_type)
{
#ifdef __SWITCH__
    if (strncmp(path, "romfs:/", sizeof("romfs:/") - 1))
        return FILE_SYSTEM_NOT_SUPPORTED;
#endif
    if (pthread_mutex_lock(&index_mutex))
        return FILE_SYSTEM_UNSUCCESSFUL;
    FileSystemStatus status = lookup_path(&mounted_index, path, canonical, capacity, out_type);
    if (pthread_mutex_unlock(&index_mutex))
        abort();
    return status;
}

FileSystemStatus file_system_resolve_romfs_path(char *path, size_t capacity, FileSystemNativeEntryType *out_type)
{
    if (!path || !capacity || !out_type)
        return FILE_SYSTEM_INVALID_PARAMETER;
    char canonical[FILE_SYSTEM_PATH_CAPACITY];
    FileSystemStatus status = lookup(path, canonical, capacity < sizeof(canonical) ? capacity : sizeof(canonical),
                                     out_type);
    if (status == FILE_SYSTEM_SUCCESS)
        memcpy(path, canonical, strlen(canonical) + 1);
    return status;
}

FileSystemNativeEntryType file_system_romfs_entry_type(const char *path)
{
    FileSystemNativeEntryType type;
    FileSystemStatus status = path ? lookup(path, NULL, 0, &type) : FILE_SYSTEM_INVALID_PARAMETER;
    if (status == FILE_SYSTEM_SUCCESS)
        return type;
    if (status == FILE_SYSTEM_NAME_NOT_FOUND || status == FILE_SYSTEM_PATH_NOT_FOUND)
        return FILE_SYSTEM_NATIVE_ENTRY_MISSING;
    return FILE_SYSTEM_NATIVE_ENTRY_UNKNOWN;
}

#ifdef __SWITCH__
RuntimeStatus file_system_index_romfs(void)
{
    return file_system_index_romfs_root("romfs:/");
}
#endif
