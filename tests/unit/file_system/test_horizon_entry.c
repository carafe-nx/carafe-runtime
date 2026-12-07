#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iosupport.h>
#include <unistd.h>

#include <switch/runtime/devices/fs_dev.h>

#include "native_file_lookup.h"
#include "../../../src/modules/file_system/internal/file_system_internal.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

static FsFileSystem save_device;
static RuntimeContext *staging_runtime;
static unsigned staged_publications;

FsFileSystem *fsdevGetDeviceFileSystem(const char *name)
{
    CHECK(!strcmp(name, "save"));
    return &save_device;
}

Result svcGetInfo(uint64_t *id, int type, int handle, uint64_t argument)
{
    (void)id;
    (void)type;
    (void)handle;
    (void)argument;
    abort();
}

Result fsCreateSaveDataFileSystem(const FsSaveDataAttribute *attribute, const FsSaveDataCreationInfo *creation,
                                 const FsSaveDataMetaInfo *metadata)
{
    (void)attribute;
    (void)creation;
    (void)metadata;
    abort();
}

Result fsdevMountDeviceSaveData(const char *name, uint64_t id)
{
    (void)name;
    (void)id;
    abort();
}

int fsdevUnmountDevice(const char *name)
{
    (void)name;
    abort();
}

Result fsdevCommitDevice(const char *name)
{
    CHECK(!strcmp(name, "save"));
    return 0;
}

RuntimeStatus file_system_run_title_save_action(FileSystemSaveCommit action, void *context)
{
    return action(context);
}

int __real_rename(const char *from, const char *to);
int __wrap_rename(const char *from, const char *to)
{
    if (staging_runtime) {
        FileSystemState *state = file_system_lock_state(staging_runtime);
        CHECK(state && state->staging_title_save);
        file_system_unlock_state();
        ++staged_publications;
    }
    return __real_rename(from, to);
}

int fsdevTranslatePath(const char *path, FsFileSystem **file_system, char *native_path)
{
    static const char device[] = "save:";
    CHECK(!strncmp(path, device, sizeof(device) - 1));
    strcpy(native_path, path + sizeof(device) - 1);
    *file_system = &save_device;
    return 0;
}

Result fsFsGetEntryType(FsFileSystem *file_system, const char *path, FsDirEntryType *type)
{
    CHECK(file_system == &save_device);
    if (strchr(path, '?'))
        return MAKERESULT(2, 6004);
    *type = FsDirEntryType_Dir;
    return 0;
}

void test_horizon_reparse_probe(void)
{
    static const char path[] = "save:/switch/wine/drive_c/users/default/Saved Games?";
    char resolved[FILE_SYSTEM_PATH_CAPACITY];
    CHECK(file_system_native_entry_type(path) == FILE_SYSTEM_NATIVE_ENTRY_MISSING);
    CHECK(wine_native_file_lookup(NULL, path, false, false, NULL, resolved) == -1 && errno == ENOENT);
    CHECK(wine_native_file_lookup(NULL, "save:/switch/wine/drive_c/users", false, false, NULL, resolved) == 0);
}

static int device_open(struct _reent *reentrancy, void *descriptor, const char *path, int flags, int mode)
{
    (void)reentrancy;
    *(int *)descriptor = open(path, flags, mode);
    return *(int *)descriptor < 0 ? -1 : 0;
}

static int device_close(struct _reent *reentrancy, void *descriptor)
{
    (void)reentrancy;
    return close(*(int *)descriptor);
}

static ssize_t device_write(struct _reent *reentrancy, void *descriptor, const char *data, size_t size)
{
    (void)reentrancy;
    return write(*(int *)descriptor, data, size);
}

static int device_stat(struct _reent *reentrancy, const char *path, struct stat *info)
{
    int result = stat(path, info);
    reentrancy->_errno = errno;
    info->st_mtime = 0;
    return result;
}

static int device_fstat(struct _reent *reentrancy, void *descriptor, struct stat *info)
{
    (void)reentrancy;
    int result = fstat(*(int *)descriptor, info);
    info->st_mtime = 0;
    return result;
}

static int device_rename(struct _reent *reentrancy, const char *from, const char *to)
{
    (void)reentrancy;
    return rename(from, to);
}

static DIR_ITER *device_diropen(struct _reent *reentrancy, DIR_ITER *iterator, const char *path)
{
    (void)reentrancy;
    *(DIR **)iterator->dirStruct = opendir(path);
    return *(DIR **)iterator->dirStruct ? iterator : NULL;
}

static int device_dirnext(struct _reent *reentrancy, DIR_ITER *iterator, char *name, struct stat *info)
{
    (void)reentrancy;
    struct dirent *entry = readdir(*(DIR **)iterator->dirStruct);
    if (!entry)
        return -1;
    strcpy(name, entry->d_name);
    *info = (struct stat){0};
    return 0;
}

static int device_dirclose(struct _reent *reentrancy, DIR_ITER *iterator)
{
    (void)reentrancy;
    return closedir(*(DIR **)iterator->dirStruct);
}

static const devoptab_t native_save = {
    .open_r = device_open, .close_r = device_close, .write_r = device_write,
    .fstat_r = device_fstat, .stat_r = device_stat, .rename_r = device_rename,
    .diropen_r = device_diropen, .dirnext_r = device_dirnext, .dirclose_r = device_dirclose
};
const devoptab_t *devoptab_list[] = {&native_save};

int FindDevice(const char *path)
{
    return strcmp(path, "save:/") ? -1 : 0;
}

void test_save_file_times(RuntimeContext *runtime)
{
    char directory[] = "/tmp/carafe-file-times-XXXXXX";
    int working_directory = open(".", O_RDONLY);
    CHECK(working_directory >= 0 && mkdtemp(directory) && !chdir(directory) && !mkdir("save:", 0700));
    staging_runtime = runtime;
    CHECK(file_system_stage_title_save(runtime, "save:/settings", "one", 3) == RUNTIME_STATUS_OK);
    staging_runtime = NULL;
    CHECK(staged_publications == 1 && !unlink("save:/settings"));
    CHECK(file_system_load_times() == RUNTIME_STATUS_OK);
    CHECK(file_system_install_time_device() == RUNTIME_STATUS_OK);
    const devoptab_t *device = devoptab_list[0];
    struct _reent reentrancy = {0};
    int descriptor;
    char original[] = "save:/Profile";
    const char renamed[] = "save:/Player";
    CHECK(!device->open_r(&reentrancy, &descriptor, original, O_RDWR | O_CREAT | O_EXCL, 0600));
    struct stat created, written, restored;
    CHECK(!device->fstat_r(&reentrancy, &descriptor, &created) && created.st_mtime >= 946684800);
    const struct timeval custom[2] = {{.tv_sec = 1000000000}, {.tv_sec = 1234567890}};
    CHECK(!device->utimes_r(&reentrancy, original, custom));
    CHECK(device->write_r(&reentrancy, &descriptor, "A", 1) == 1);
    FileSystemState *state = file_system_lock_state(runtime);
    CHECK(state);
    FileSystemOpenFile reader = {.path = original, .descriptor = descriptor};
    size_t count;
    char byte;
    CHECK(file_system_cache_read(state, &reader, 0, &byte, 1, &count) == FILE_SYSTEM_SUCCESS &&
          count == 1 && byte == 'A');
    CHECK(lseek(descriptor, 0, SEEK_SET) == 0 && device->write_r(&reentrancy, &descriptor, "B", 1) == 1);
    CHECK(file_system_cache_read(state, &reader, 0, &byte, 1, &count) == FILE_SYSTEM_SUCCESS &&
          count == 1 && byte == 'B');
    file_system_invalidate_reads(state, &reader);
    file_system_unlock_state();
    CHECK(!device->fstat_r(&reentrancy, &descriptor, &written) && written.st_mtime >= created.st_mtime);
    CHECK(!device->close_r(&reentrancy, &descriptor));
    CHECK(file_system_commit_save_quiesced(runtime) == FILE_SYSTEM_SUCCESS);
    file_system_restore_time_device();
    file_system_release_times();
    CHECK(file_system_load_times() == RUNTIME_STATUS_OK && file_system_install_time_device() == RUNTIME_STATUS_OK);
    CHECK(!device->stat_r(&reentrancy, original, &restored) && restored.st_mtime == written.st_mtime);
    CHECK(!device->utimes_r(&reentrancy, original, custom));
    CHECK(!device->rename_r(&reentrancy, original, renamed));
    CHECK(file_system_commit_save_quiesced(runtime) == FILE_SYSTEM_SUCCESS);
    file_system_restore_time_device();
    file_system_release_times();
    CHECK(file_system_load_times() == RUNTIME_STATUS_OK && file_system_install_time_device() == RUNTIME_STATUS_OK);
    CHECK(!device->open_r(&reentrancy, &descriptor, renamed, O_RDONLY, 0));
    CHECK(!device->fstat_r(&reentrancy, &descriptor, &restored) && restored.st_mtime == custom[1].tv_sec);
    CHECK(!device->close_r(&reentrancy, &descriptor));
    DIR *listing;
    DIR_ITER iterator = {.dirStruct = &listing};
    CHECK(device->diropen_r(&reentrancy, &iterator, "save:/"));
    char name[FILE_SYSTEM_NAME_CAPACITY];
    do {
        CHECK(!device->dirnext_r(&reentrancy, &iterator, name, &restored));
    } while (strcmp(name, "Player"));
    CHECK(restored.st_mtime == custom[1].tv_sec && !device->dirclose_r(&reentrancy, &iterator));
    FILE *index = fopen("save:/carafe/file-times", "r");
    char line[64];
    CHECK(index && fgets(line, sizeof(line), index) && !strcmp(line, "1234567890\t/player\n"));
    CHECK(!fgets(line, sizeof(line), index) && !ferror(index) && !fclose(index));
    file_system_restore_time_device();
    file_system_release_times();
    CHECK(devoptab_list[0] == &native_save);
    CHECK(!unlink(renamed) && !unlink("save:/carafe/file-times") && !rmdir("save:/carafe") && !rmdir("save:"));
    CHECK(!fchdir(working_directory) && !close(working_directory) && !rmdir(directory));
}
