#include "registry_title.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#ifdef __SWITCH__
#include "file_system.h"
#include <switch.h>
#endif

enum { TITLE_PATH_CAPACITY = 1024 };

struct RegistryTitleStorage {
    char save_root[TITLE_PATH_CAPACITY];
    char romfs_root[TITLE_PATH_CAPACITY];
    const char *recovery_directories[REGISTRY_TITLE_HIVE_COUNT];
    bool recovery_temporary[REGISTRY_TITLE_HIVE_COUNT];
    bool loaded_hives[REGISTRY_TITLE_HIVE_COUNT];
    bool save_available;
    char legacy_rollback_path[];
};

static const char hive_directory[] = "switch/wine/registry";
static const char template_directory[] = "switch/wine/horizon-dlls";
static const char *const hive_names[] = {"system.reg", "user.reg", "userdef.reg"};

static RuntimeStatus path_status(int error)
{
    if (error == ENOENT)
        return RUNTIME_STATUS_NOT_FOUND;
    if (error == EPERM || error == EACCES)
        return RUNTIME_STATUS_PERMISSION_DENIED;
    return RUNTIME_STATUS_IO_ERROR;
}

static RuntimeStatus title_path(char *path, size_t capacity, const char *root, const char *relative)
{
    size_t root_size = strlen(root);
    int length = snprintf(path, capacity, "%s%s%s", root, root[root_size - 1] == '/' ? "" : "/", relative);
    return length < 0 || (size_t)length >= capacity ? RUNTIME_STATUS_LIMIT_REACHED : RUNTIME_STATUS_OK;
}

static RuntimeStatus read_snapshot(FILE *file, size_t limit, char **data, size_t *size)
{
    if (fseek(file, 0, SEEK_END) != 0)
        return RUNTIME_STATUS_IO_ERROR;
    long length = ftell(file);
    if (length < 0 || fseek(file, 0, SEEK_SET) != 0)
        return RUNTIME_STATUS_IO_ERROR;
    if ((uintmax_t)length > limit)
        return RUNTIME_STATUS_LIMIT_REACHED;
    char *bytes = malloc((size_t)length + 1);
    if (!bytes)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    if (fread(bytes, 1, (size_t)length, file) != (size_t)length || fgetc(file) != EOF || ferror(file)) {
        free(bytes);
        return RUNTIME_STATUS_IO_ERROR;
    }
    bytes[length] = '\0';
    *data = bytes;
    *size = (size_t)length;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus read_title_file(const char *path, size_t limit, char **data, size_t *size)
{
    *data = NULL;
    *size = 0;
    FILE *file = fopen(path, "rb");
    if (!file)
        return path_status(errno);
    RuntimeStatus status = read_snapshot(file, limit, data, size);
    if (fclose(file) != 0 && status == RUNTIME_STATUS_OK) {
        free(*data);
        *data = NULL;
        *size = 0;
        status = RUNTIME_STATUS_IO_ERROR;
    }
    return status;
}

RuntimeStatus registry_title_read(RegistryTitleStorage *storage, bool bundled, const char *relative,
                                  size_t limit, char **data, size_t *size)
{
    *data = NULL;
    *size = 0;
    if (!bundled && !storage->save_available)
        return RUNTIME_STATUS_NOT_FOUND;
    char path[TITLE_PATH_CAPACITY];
    RuntimeStatus status = title_path(path, sizeof(path), bundled ? storage->romfs_root : storage->save_root, relative);
    return status == RUNTIME_STATUS_OK ? read_title_file(path, limit, data, size) : status;
}

RuntimeStatus registry_title_remove(RegistryTitleStorage *storage, const char *relative)
{
    if (!storage->save_available)
        return RUNTIME_STATUS_OK;
    char path[TITLE_PATH_CAPACITY];
    RuntimeStatus status = title_path(path, sizeof(path), storage->save_root, relative);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (remove(path) && errno != ENOENT)
        return path_status(errno);
#ifdef __SWITCH__
    return file_system_commit_title_save();
#else
    return RUNTIME_STATUS_OK;
#endif
}

#ifdef __SWITCH__
static bool legacy_rollback_path(char *path, size_t capacity)
{
    uint64_t program_id;
    if (R_FAILED(svcGetInfo(&program_id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0)) || !program_id)
        return false;
    int size = snprintf(path, capacity, "sdmc:/switch/carafe/%016" PRIx64 "/registry-rollback.txt", program_id);
    return size > 0 && (size_t)size < capacity;
}
#endif

RuntimeStatus registry_title_read_legacy_rollback(RegistryTitleStorage *storage, size_t limit,
                                                 char **data, size_t *size)
{
    *data = NULL;
    *size = 0;
    if (!*storage->legacy_rollback_path)
        return RUNTIME_STATUS_NOT_FOUND;
    struct stat information;
    if (stat(storage->legacy_rollback_path, &information) != 0)
        return path_status(errno);
    if (!S_ISREG(information.st_mode))
        return RUNTIME_STATUS_IO_ERROR;
    return read_title_file(storage->legacy_rollback_path, limit, data, size);
}

RuntimeStatus registry_title_remove_legacy_rollback(RegistryTitleStorage *storage)
{
    if (!*storage->legacy_rollback_path)
        return RUNTIME_STATUS_OK;
#ifdef _WIN32
    int result = _unlink(storage->legacy_rollback_path);
#else
    int result = unlink(storage->legacy_rollback_path);
#endif
    if (result && errno != ENOENT)
        return path_status(errno);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus create_directory(const char *path)
{
#ifdef _WIN32
    int result = _mkdir(path);
#else
    int result = mkdir(path, 0777);
#endif
    if (result == 0)
        return RUNTIME_STATUS_OK;
    if (errno != EEXIST)
        return path_status(errno);
    struct stat information;
    return stat(path, &information) == 0 && S_ISDIR(information.st_mode) ?
           RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
}

static RuntimeStatus create_save_parents(char *path, size_t root_size)
{
    for (char *separator = strchr(path + root_size, '/'); separator; separator = strchr(separator + 1, '/')) {
        *separator = '\0';
        RuntimeStatus status = create_directory(path);
        *separator = '/';
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    return RUNTIME_STATUS_OK;
}

#ifndef __SWITCH__
static RuntimeStatus replace_host_file(const char *path, const void *data, size_t size)
{
    static atomic_uint sequence;
    char candidate[TITLE_PATH_CAPACITY + sizeof(".new-4294967295")];
    int length = snprintf(candidate, sizeof(candidate), "%s.new-%u", path, atomic_fetch_add(&sequence, 1));
    if (length < 0 || (size_t)length >= sizeof(candidate))
        return RUNTIME_STATUS_LIMIT_REACHED;
    FILE *file = fopen(candidate, "wbx");
    if (!file)
        return path_status(errno);
    bool written = !size || fwrite(data, 1, size, file) == size;
    bool closed = fclose(file) == 0;
#ifdef _WIN32
    bool published = written && closed && MoveFileExA(candidate, path, MOVEFILE_REPLACE_EXISTING);
#else
    bool published = written && closed && rename(candidate, path) == 0;
#endif
    if (!published)
        (void)remove(candidate);
    return published ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
}
#endif

RuntimeStatus registry_title_write(RegistryTitleStorage *storage, const char *relative, const void *data, size_t size)
{
    char path[TITLE_PATH_CAPACITY];
    RuntimeStatus status = title_path(path, sizeof(path), storage->save_root, relative);
    if (status != RUNTIME_STATUS_OK)
        return status;
#ifdef __SWITCH__
    if (!storage->save_available) {
        status = file_system_mount_title_save(true);
        if (status != RUNTIME_STATUS_OK)
            return status;
        storage->save_available = true;
    }
#endif
    size_t root_size = strlen(storage->save_root);
    if (path[root_size] == '/')
        ++root_size;
    status = create_save_parents(path, root_size);
    if (status != RUNTIME_STATUS_OK)
        return status;
#ifdef __SWITCH__
    return file_system_replace_title_save(path, data, size);
#else
    return replace_host_file(path, data, size);
#endif
}

static RuntimeStatus hive_relative(char *path, size_t capacity, const char *directory, const char *name, bool temporary)
{
    int length = snprintf(path, capacity, "%s/%s%s", directory, name, temporary ? ".tmp" : "");
    return length < 0 || (size_t)length >= capacity ? RUNTIME_STATUS_LIMIT_REACHED : RUNTIME_STATUS_OK;
}

static RuntimeStatus read_hive(RegistryTitleStorage *storage, bool bundled, const char *directory,
                               const char *name, bool temporary, char **data, size_t *size)
{
    char relative[TITLE_PATH_CAPACITY];
    RuntimeStatus status = hive_relative(relative, sizeof(relative), directory, name, temporary);
    if (status != RUNTIME_STATUS_OK)
        return status;
    return registry_title_read(storage, bundled, relative, REGISTRY_MAX_HIVE_BYTES, data, size);
}

static RuntimeStatus find_persistent_hive(RegistryTitleStorage *storage, RegistryTitleHive hive,
                                         char **data, size_t *size)
{
    static const char *const directories[] = {hive_directory, "switch/wine", template_directory};
    for (size_t index = 0; index < sizeof(directories) / sizeof(directories[0]); ++index) {
        for (unsigned temporary = 0; temporary < 2; ++temporary) {
            RuntimeStatus status = read_hive(storage, false, directories[index], hive_names[hive],
                                             temporary != 0, data, size);
            if (status == RUNTIME_STATUS_OK) {
                storage->loaded_hives[hive] = true;
                if (index != 0 || temporary) {
                    storage->recovery_directories[hive] = directories[index];
                    storage->recovery_temporary[hive] = temporary != 0;
                }
            }
            if (status != RUNTIME_STATUS_NOT_FOUND)
                return status;
        }
    }
    return RUNTIME_STATUS_NOT_FOUND;
}

bool registry_title_hive_loaded(const RegistryTitleStorage *storage, RegistryTitleHive hive)
{
    return storage->loaded_hives[hive];
}

static RuntimeStatus read_title_hive(void *context, const char *scope, const char *name, const void **data, size_t *size)
{
    (void)scope;
    RegistryTitleStorage *storage = context;
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    char *bytes = NULL;
    bool bundled = strcmp(name, "classes.reg") == 0;
    for (RegistryTitleHive hive = REGISTRY_TITLE_MACHINE; hive < REGISTRY_TITLE_HIVE_COUNT; ++hive) {
        if (strcmp(name, hive_names[hive]) == 0) {
            status = find_persistent_hive(storage, hive, &bytes, size);
            bundled = true;
            break;
        }
    }
    if (status == RUNTIME_STATUS_NOT_FOUND) {
        status = read_hive(storage, bundled, bundled ? template_directory : hive_directory, name, false, &bytes, size);
    }
    if (status == RUNTIME_STATUS_OK)
        *data = bytes;
    return status;
}

static void release_title_hive(void *context, const void *data, size_t size)
{
    (void)context;
    (void)size;
    free((void *)data);
}

static RuntimeStatus write_title_hive(void *context, const char *scope, const char *name, const void *data, size_t size)
{
    (void)scope;
    char relative[TITLE_PATH_CAPACITY];
    RuntimeStatus status = hive_relative(relative, sizeof(relative), hive_directory, name, false);
    return status == RUNTIME_STATUS_OK ? registry_title_write(context, relative, data, size) : status;
}

static RuntimeStatus migrate_recovered_hives(RegistryTitleStorage *storage)
{
    for (RegistryTitleHive hive = REGISTRY_TITLE_MACHINE; hive < REGISTRY_TITLE_HIVE_COUNT; ++hive) {
        if (!storage->recovery_directories[hive])
            continue;
        char *data = NULL;
        size_t size;
        RuntimeStatus status = read_hive(storage, false, storage->recovery_directories[hive], hive_names[hive],
                                         storage->recovery_temporary[hive], &data, &size);
        if (status == RUNTIME_STATUS_OK)
            status = write_title_hive(storage, NULL, hive_names[hive], data, size);
        free(data);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus mount_title_storage(RegistryTitleStorage *storage)
{
#ifdef __SWITCH__
    RuntimeStatus status = file_system_mount_title_save(false);
    storage->save_available = status == RUNTIME_STATUS_OK;
    return status == RUNTIME_STATUS_NOT_FOUND ? RUNTIME_STATUS_OK : status;
#else
    storage->save_available = true;
    return RUNTIME_STATUS_OK;
#endif
}

RuntimeStatus registry_store_open_title(const RegistryTitlePaths *paths, RegistryStore **out_store)
{
#ifdef __SWITCH__
    char path[sizeof("sdmc:/switch/carafe/ffffffffffffffff/registry-rollback.txt")];
    if (legacy_rollback_path(path, sizeof(path)))
        return registry_store_open_title_with_legacy_rollback(paths, path, out_store);
#endif
    return registry_store_open_title_with_legacy_rollback(paths, NULL, out_store);
}

RuntimeStatus registry_store_open_title_with_legacy_rollback(const RegistryTitlePaths *paths, const char *legacy_path,
                                                             RegistryStore **out_store)
{
    if (!out_store)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_store = NULL;
    const char *save_root = paths ? paths->save_root : "save:";
    const char *romfs_root = paths ? paths->romfs_root : "romfs:";
    if (!save_root || !*save_root || !romfs_root || !*romfs_root)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (strlen(save_root) >= TITLE_PATH_CAPACITY || strlen(romfs_root) >= TITLE_PATH_CAPACITY)
        return RUNTIME_STATUS_LIMIT_REACHED;
    size_t legacy_length = legacy_path ? strlen(legacy_path) : 0;
    if (legacy_length >= TITLE_PATH_CAPACITY)
        return RUNTIME_STATUS_LIMIT_REACHED;
    RegistryTitleStorage *storage = calloc(1, sizeof(*storage) + legacy_length + 1);
    if (!storage)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    strcpy(storage->save_root, save_root);
    strcpy(storage->romfs_root, romfs_root);
    if (legacy_length)
        memcpy(storage->legacy_rollback_path, legacy_path, legacy_length);
    const RegistryStoreOptions options = {
        .persistence = {read_title_hive, release_title_hive, write_title_hive},
        .persistence_context = storage
    };
    RuntimeStatus status = mount_title_storage(storage);
    RegistryStore *store = NULL;
    if (status == RUNTIME_STATUS_OK)
        status = registry_store_create(&options, &store);
    if (status == RUNTIME_STATUS_OK)
        status = migrate_recovered_hives(storage);
    if (status == RUNTIME_STATUS_OK)
        status = registry_title_apply_package(storage, store);
    if (status != RUNTIME_STATUS_OK) {
        registry_store_release(store);
        free(storage);
        return status;
    }
    store->owned_persistence_context = storage;
    *out_store = store;
    return RUNTIME_STATUS_OK;
}
