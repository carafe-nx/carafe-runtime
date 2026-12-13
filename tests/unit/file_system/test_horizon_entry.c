#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iosupport.h>
#include <unistd.h>

#include <switch/runtime/devices/fs_dev.h>

#include "native_file_lookup.h"
#include "memory.h"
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
static unsigned native_queries, native_reads, native_seeks, native_stats, native_fstats;
static bool fail_after_open, allocate_during_read, fail_next_allocation;
static unsigned backing_allocations, native_writes;
static bool fail_write;
static size_t native_write_limit;
static size_t last_native_write_size;
char *fake_heap_start;
char *fake_heap_end;
static uint64_t mock_system_tick = 1;

uint64_t armGetSystemTick(void)
{
    return mock_system_tick;
}

uint64_t armTicksToNs(uint64_t ticks)
{
    return ticks;
}

void *__real_memalign(size_t alignment, size_t size);
void *__wrap_memalign(size_t alignment, size_t size)
{
    ++backing_allocations;
    if (fail_next_allocation) {
        fail_next_allocation = false;
        return NULL;
    }
    return __real_memalign(alignment, size);
}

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
    ++native_queries;
    if (!strcmp(path, "/partial-open")) {
        if (access("save:/partial-open", F_OK))
            return MAKERESULT(2, 1);
        *type = FsDirEntryType_File;
        return 0;
    }
    if (strchr(path, '?'))
        return MAKERESULT(2, 6004);
    *type = FsDirEntryType_Dir;
    return 0;
}

void test_horizon_reparse_probe(void)
{
    static const char path[] = "save:/switch/wine/drive_c/users/default/Saved Games?";
    char resolved[FILE_SYSTEM_PATH_CAPACITY];
    file_system_set_entry_type_lookup(file_system_lookup_entry_type);
    CHECK(file_system_native_entry_type(path) == FILE_SYSTEM_NATIVE_ENTRY_MISSING);
    CHECK(wine_native_file_lookup(NULL, path, false, false, NULL, resolved) == -1 && errno == ENOENT);
    CHECK(wine_native_file_lookup(NULL, "save:/switch/wine/drive_c/users", false, false, NULL, resolved) == 0);
}

static int device_open(struct _reent *reentrancy, void *descriptor, const char *path, int flags, int mode)
{
    *(int *)descriptor = open(path, flags, mode);
    if (*(int *)descriptor >= 0 && fail_after_open) {
        CHECK(!close(*(int *)descriptor));
        reentrancy->_errno = EIO;
        return -1;
    }
    reentrancy->_errno = errno;
    return *(int *)descriptor < 0 ? -1 : 0;
}

static int device_close(struct _reent *reentrancy, void *descriptor)
{
    (void)reentrancy;
    return close(*(int *)descriptor);
}

static ssize_t device_read(struct _reent *reentrancy, void *descriptor, char *data, size_t size)
{
    (void)reentrancy;
    ++native_reads;
    if (allocate_during_read) {
        CHECK(size == FILE_SYSTEM_READ_BLOCK);
        allocate_during_read = false;
        struct stat info;
        CHECK(!devoptab_list[1]->stat_r(reentrancy, "sdmc:/", &info));
        unsigned calls = backing_allocations;
        fail_next_allocation = true;
        void *backing = memory_switch_allocate_backing(MEMORY_PAGE_SIZE, MEMORY_PAGE_SIZE);
        CHECK(backing && backing_allocations == calls + 2);
        free(backing);
    }
    return read(*(int *)descriptor, data, size);
}

static off_t device_seek(struct _reent *reentrancy, void *descriptor, off_t offset, int origin)
{
    (void)reentrancy;
    ++native_seeks;
    return lseek(*(int *)descriptor, offset, origin);
}

static int device_truncate(struct _reent *reentrancy, void *descriptor, off_t length)
{
    (void)reentrancy;
    return ftruncate(*(int *)descriptor, length);
}

static int device_mkdir(struct _reent *reentrancy, const char *path, int mode)
{
    (void)reentrancy;
    return mkdir(path, (mode_t)mode);
}

static int device_rmdir(struct _reent *reentrancy, const char *path)
{
    (void)reentrancy;
    return rmdir(path);
}

static int device_unlink(struct _reent *reentrancy, const char *path)
{
    (void)reentrancy;
    return unlink(path);
}

static ssize_t device_write(struct _reent *reentrancy, void *descriptor, const char *data, size_t size)
{
    ++native_writes;
    if (fail_write) {
        reentrancy->_errno = ENOSPC;
        return -1;
    }
    if (native_write_limit && size > native_write_limit)
        size = native_write_limit;
    last_native_write_size = size;
    return write(*(int *)descriptor, data, size);
}

static int device_sync(struct _reent *reentrancy, void *descriptor)
{
    (void)reentrancy;
    return fsync(*(int *)descriptor);
}

static int device_stat(struct _reent *reentrancy, const char *path, struct stat *info)
{
    ++native_stats;
    int result = stat(path, info);
    reentrancy->_errno = errno;
    info->st_mtime = 0;
    return result;
}

static int device_fstat(struct _reent *reentrancy, void *descriptor, struct stat *info)
{
    (void)reentrancy;
    ++native_fstats;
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
    .structSize = sizeof(int), .dirStateSize = sizeof(DIR *), .deviceData = &save_device,
    .read_r = device_read, .seek_r = device_seek, .ftruncate_r = device_truncate,
    .mkdir_r = device_mkdir, .rmdir_r = device_rmdir, .unlink_r = device_unlink,
    .open_r = device_open, .close_r = device_close, .write_r = device_write,
    .fsync_r = device_sync, .fstat_r = device_fstat, .stat_r = device_stat, .rename_r = device_rename,
    .diropen_r = device_diropen, .dirnext_r = device_dirnext, .dirclose_r = device_dirclose
};
static devoptab_t native_sd, native_romfs;
const devoptab_t *devoptab_list[] = {&native_save, NULL, NULL};

int FindDevice(const char *path)
{
    if (!strcmp(path, "save:/"))
        return 0;
    if (!strcmp(path, "sdmc:/"))
        return 1;
    return !strcmp(path, "romfs:/") ? 2 : -1;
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
    struct _reent reentrancy = {.deviceData = device->deviceData};
    int *descriptor = malloc(device->structSize);
    CHECK(descriptor);
    char original[] = "save:/Profile";
    const char renamed[] = "save:/Player";
    CHECK(!device->open_r(&reentrancy, descriptor, original, O_RDWR | O_CREAT | O_EXCL, 0600));
    struct stat created, written, restored;
    CHECK(!device->fstat_r(&reentrancy, descriptor, &created) && created.st_mtime >= 946684800);
    const struct timeval custom[2] = {{.tv_sec = 1000000000}, {.tv_sec = 1234567890}};
    CHECK(!device->utimes_r(&reentrancy, original, custom));
    CHECK(device->write_r(&reentrancy, descriptor, "A", 1) == 1);
    CHECK(!device->fsync_r(&reentrancy, descriptor));
    FileSystemState *state = file_system_lock_state(runtime);
    CHECK(state);
    FileSystemOpenFile reader = {.path = original, .descriptor = *descriptor};
    size_t count;
    char byte;
    CHECK(file_system_cache_read(state, &reader, 0, &byte, 1, &count) == FILE_SYSTEM_SUCCESS &&
          count == 1 && byte == 'A');
    CHECK(lseek(*descriptor, 0, SEEK_SET) == 0 && device->write_r(&reentrancy, descriptor, "B", 1) == 1);
    CHECK(!device->fsync_r(&reentrancy, descriptor));
    CHECK(file_system_cache_read(state, &reader, 0, &byte, 1, &count) == FILE_SYSTEM_SUCCESS &&
          count == 1 && byte == 'B');
    file_system_invalidate_reads(state, &reader);
    file_system_unlock_state();
    CHECK(!device->fstat_r(&reentrancy, descriptor, &written) && written.st_mtime >= created.st_mtime);
    CHECK(!device->close_r(&reentrancy, descriptor));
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
    CHECK(!device->open_r(&reentrancy, descriptor, renamed, O_RDONLY, 0));
    CHECK(!device->fstat_r(&reentrancy, descriptor, &restored) && restored.st_mtime == custom[1].tv_sec);
    CHECK(!device->close_r(&reentrancy, descriptor));
    DIR_ITER iterator = {.dirStruct = malloc(device->dirStateSize)};
    CHECK(iterator.dirStruct);
    CHECK(device->diropen_r(&reentrancy, &iterator, "save:/"));
    char name[FILE_SYSTEM_NAME_CAPACITY];
    do {
        CHECK(!device->dirnext_r(&reentrancy, &iterator, name, &restored));
    } while (strcmp(name, "Player"));
    CHECK(restored.st_mtime == custom[1].tv_sec && !device->dirclose_r(&reentrancy, &iterator));
    free(iterator.dirStruct);
    free(descriptor);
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

static void probe_missing(RuntimeContext *runtime, unsigned expected_queries)
{
    char resolved[FILE_SYSTEM_PATH_CAPACITY];
    const char *path = "save:/switch/wine/drive_c/Games/Absent?";
    CHECK(wine_native_file_lookup(runtime, path, false, false, NULL, resolved) < 0 && errno == ENOENT);
    CHECK(native_queries == expected_queries);
}

static void check_other_devices(const devoptab_t *save, struct _reent *reentrancy, void *writer)
{
    const char *paths[] = {"sdmc:/fileA", "romfs:/fileA"};
    uint64_t initial_bytes = file_system_device_bytes_read();
    int descriptors[2];
    struct _reent calls[2];
    char byte;
    for (unsigned index = 0; index < 2; ++index) {
        const devoptab_t *device = devoptab_list[1 + index];
        int seed = open(paths[index], O_WRONLY | O_CREAT | O_EXCL, 0600);
        char value = (char)('S' + index);
        CHECK(seed >= 0 && write(seed, &value, 1) == 1 && !close(seed));
        calls[index] = (struct _reent){.deviceData = device->deviceData};
        CHECK(!device->open_r(&calls[index], &descriptors[index], paths[index], O_RDONLY, 0));
        CHECK(device->read_r(&calls[index], &descriptors[index], &byte, 1) == 1 && byte == value);
    }
    CHECK(save->write_r(reentrancy, writer, "X", 1) == 1);
    unsigned reads = native_reads;
    for (unsigned index = 0; index < 2; ++index) {
        const devoptab_t *device = devoptab_list[1 + index];
        CHECK(!device->seek_r(&calls[index], &descriptors[index], 0, SEEK_SET));
        CHECK(device->read_r(&calls[index], &descriptors[index], &byte, 1) == 1 && byte == (char)('S' + index));
        CHECK(!device->close_r(&calls[index], &descriptors[index]) && !unlink(paths[index]));
    }
    CHECK(native_reads == reads);
    CHECK(file_system_device_bytes_read() - initial_bytes == 4);
    CHECK(devoptab_list[2] != &native_romfs && save->read_r != native_save.read_r);
    CHECK(devoptab_list[2]->write_r == NULL && devoptab_list[2]->ftruncate_r == NULL &&
          devoptab_list[2]->unlink_r == NULL);
}

static void check_partial_open(RuntimeContext *runtime, const devoptab_t *device, struct _reent *reentrancy,
                               void *descriptor, int flags)
{
    const char *path = "save:/partial-open";
    struct stat info;
    CHECK(file_system_lookup_entry_type(runtime, path) == FILE_SYSTEM_NATIVE_ENTRY_MISSING);
    CHECK(device->stat_r(reentrancy, path, &info) == -1 && reentrancy->_errno == ENOENT);
    if (flags & O_TRUNC) {
        int seed = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
        CHECK(seed >= 0 && write(seed, "X", 1) == 1 && !close(seed));
    }
    fail_after_open = true;
    CHECK(device->open_r(reentrancy, descriptor, path, O_RDWR | flags, 0600) == -1 && reentrancy->_errno == EIO);
    fail_after_open = false;
    CHECK(file_system_lookup_entry_type(runtime, path) == FILE_SYSTEM_NATIVE_ENTRY_FILE);
    CHECK(!device->stat_r(reentrancy, path, &info) && !info.st_size);
    CHECK(!device->unlink_r(reentrancy, path));
}

static void check_shared_cache_limit(void)
{
    enum { CACHE_BYTES = 32 * 1024 * 1024, CHUNKS_PER_FILE = 8,
           OPEN_FILES = 1 + CACHE_BYTES / FILE_SYSTEM_READ_BLOCK / CHUNKS_PER_FILE };
    const char *path = "sdmc:/cache-limit";
    int seed = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(seed >= 0 && !ftruncate(seed, FILE_SYSTEM_READ_BLOCK * CHUNKS_PER_FILE) && !close(seed));
    file_system_install_device_caches();
    const devoptab_t *device = devoptab_list[1];
    struct _reent reentrancy = {.deviceData = device->deviceData};
    int descriptors[OPEN_FILES];
    for (size_t index = 0; index < OPEN_FILES; ++index) {
        CHECK(!device->open_r(&reentrancy, &descriptors[index], path, O_RDONLY, 0));
        if (index == OPEN_FILES - 1) {
            unsigned reads = native_reads;
            char byte;
            CHECK(!device->seek_r(&reentrancy, &descriptors[0], 0, SEEK_SET));
            CHECK(device->read_r(&reentrancy, &descriptors[0], &byte, 1) == 1 && native_reads == reads);
        }
        for (off_t block = 0; block < CHUNKS_PER_FILE; ++block) {
            off_t offset = block * FILE_SYSTEM_READ_BLOCK;
            char byte;
            CHECK(device->seek_r(&reentrancy, &descriptors[index], offset, SEEK_SET) == offset);
            CHECK(device->read_r(&reentrancy, &descriptors[index], &byte, 1) == 1 && !byte);
        }
    }
    char byte;
    unsigned reads = native_reads;
    CHECK(!device->seek_r(&reentrancy, &descriptors[0], 0, SEEK_SET));
    CHECK(device->read_r(&reentrancy, &descriptors[0], &byte, 1) == 1 && native_reads == reads);
    CHECK(device->seek_r(&reentrancy, &descriptors[0], FILE_SYSTEM_READ_BLOCK, SEEK_SET) == FILE_SYSTEM_READ_BLOCK);
    CHECK(device->read_r(&reentrancy, &descriptors[0], &byte, 1) == 1 && native_reads == reads + 1);
    CHECK(file_system_reclaim_cache() == CACHE_BYTES && !file_system_reclaim_cache());
    for (size_t index = 0; index < OPEN_FILES; ++index)
        CHECK(!device->close_r(&reentrancy, &descriptors[index]));
    file_system_restore_device_caches();
    CHECK(!unlink(path));
}

static void check_dynamic_cache_and_reclaim(void)
{
    enum {
        CHUNKS_PER_FILE = 8,
        GROW_FILES = 48,
        GROW_BYTES = GROW_FILES * CHUNKS_PER_FILE * FILE_SYSTEM_READ_BLOCK,
        MIN_CACHE_BYTES = 32 * 1024 * 1024
    };
    const char *path = "sdmc:/cache-dynamic";
    int seed = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(seed >= 0 && !ftruncate(seed, FILE_SYSTEM_READ_BLOCK * CHUNKS_PER_FILE) && !close(seed));
    fake_heap_start = (char *)(uintptr_t)0x10000000;
    fake_heap_end = fake_heap_start + (size_t)800 * 1024 * 1024;
    mock_system_tick += UINT64_C(5000000000);
    file_system_install_device_caches();
    const devoptab_t *device = devoptab_list[1];
    struct _reent reentrancy = {.deviceData = device->deviceData};
    int descriptors[GROW_FILES];
    for (size_t index = 0; index < GROW_FILES; ++index) {
        CHECK(!device->open_r(&reentrancy, &descriptors[index], path, O_RDONLY, 0));
        for (off_t block = 0; block < CHUNKS_PER_FILE; ++block) {
            off_t offset = block * FILE_SYSTEM_READ_BLOCK;
            char byte;
            CHECK(device->seek_r(&reentrancy, &descriptors[index], offset, SEEK_SET) == offset);
            CHECK(device->read_r(&reentrancy, &descriptors[index], &byte, 1) == 1 && !byte);
        }
    }
    fake_heap_end = fake_heap_start;
    mock_system_tick += UINT64_C(5000000000);
    char byte;
    CHECK(device->seek_r(&reentrancy, &descriptors[0], 0, SEEK_SET) == 0);
    CHECK(device->read_r(&reentrancy, &descriptors[0], &byte, 1) == 1 && !byte);
    CHECK(file_system_reclaim_cache() == MIN_CACHE_BYTES);

    fake_heap_end = fake_heap_start + (size_t)800 * 1024 * 1024;
    CHECK(device->seek_r(&reentrancy, &descriptors[0], 0, SEEK_SET) == 0);
    CHECK(device->read_r(&reentrancy, &descriptors[0], &byte, 1) == 1 && !byte);
    CHECK(!file_system_reclaim_cache());

    mock_system_tick += UINT64_C(5000000000);
    for (size_t index = 0; index < GROW_FILES; ++index) {
        for (off_t block = 0; block < CHUNKS_PER_FILE; ++block) {
            off_t offset = block * FILE_SYSTEM_READ_BLOCK;
            CHECK(device->seek_r(&reentrancy, &descriptors[index], offset, SEEK_SET) == offset);
            CHECK(device->read_r(&reentrancy, &descriptors[index], &byte, 1) == 1 && !byte);
        }
    }
    CHECK(file_system_reclaim_cache() == GROW_BYTES && !file_system_reclaim_cache());
    for (size_t index = 0; index < GROW_FILES; ++index)
        CHECK(!device->close_r(&reentrancy, &descriptors[index]));
    fake_heap_start = NULL;
    fake_heap_end = NULL;
    file_system_restore_device_caches();
    CHECK(!unlink(path));
}

void test_periodic_sd_flush(RuntimeContext *runtime, int descriptor, off_t size);

static void check_write_window(RuntimeContext *runtime)
{
    const devoptab_t *device = devoptab_list[1];
    struct _reent call = {.deviceData = device->deviceData};
    const char *path = "sdmc:/write-window";
    int descriptor;
    CHECK(!device->open_r(&call, &descriptor, path, O_RDWR | O_CREAT | O_EXCL, 0600));
    unsigned writes = native_writes;
    CHECK(device->write_r(&call, &descriptor, "abc", 3) == 3);
    CHECK(device->write_r(&call, &descriptor, "def", 3) == 3);
    CHECK(device->seek_r(&call, &descriptor, -4, SEEK_CUR) == 2);
    CHECK(device->write_r(&call, &descriptor, "X", 1) == 1 && native_writes == writes);
    test_periodic_sd_flush(runtime, descriptor, 6);
    CHECK(native_writes == ++writes && last_native_write_size == 6);
    CHECK(device->seek_r(&call, &descriptor, 0, SEEK_CUR) == 3);
    CHECK(device->write_r(&call, &descriptor, "Y", 1) == 1);
    CHECK(device->seek_r(&call, &descriptor, 10, SEEK_SET) == 10 && native_writes == ++writes);
    CHECK(last_native_write_size == 1);
    CHECK(device->write_r(&call, &descriptor, "12", 2) == 2);
    struct stat info;
    CHECK(!device->fstat_r(&call, &descriptor, &info) && info.st_size == 12 && native_writes == ++writes);
    CHECK(device->write_r(&call, &descriptor, "34", 2) == 2);
    CHECK(device->seek_r(&call, &descriptor, 12, SEEK_SET) == 12);
    char data[16];
    CHECK(device->read_r(&call, &descriptor, data, 2) == 2 && !memcmp(data, "34", 2) && native_writes == ++writes);
    CHECK(device->write_r(&call, &descriptor, "56", 2) == 2);
    int reader;
    CHECK(!device->open_r(&call, &reader, path, O_RDONLY, 0) && native_writes == ++writes);
    CHECK(device->read_r(&call, &reader, data, sizeof(data)) == (ssize_t)sizeof(data));
    CHECK(!memcmp(data, "abXYef\0\0\0\0" "123456", sizeof(data)));
    CHECK(device->write_r(&call, &descriptor, "7", 1) == 1 && native_writes == ++writes);
    CHECK(!device->close_r(&call, &reader));
    CHECK(device->write_r(&call, &descriptor, "89", 2) == 2 && native_writes == writes);
    fail_write = true;
    CHECK(device->fsync_r(&call, &descriptor) == -1 && call._errno == ENOSPC);
    fail_write = false;
    native_write_limit = 1;
    CHECK(!device->fsync_r(&call, &descriptor) && native_writes == writes + 3);
    native_write_limit = 0;
    CHECK(device->write_r(&call, &descriptor, "!", 1) == 1);
    CHECK(!device->close_r(&call, &descriptor));
    CHECK(!stat(path, &info) && info.st_size == 20);
    CHECK(!device->open_r(&call, &descriptor, path, O_WRONLY | O_APPEND, 0));
    writes = native_writes;
    CHECK(device->write_r(&call, &descriptor, "+", 1) == 1 && native_writes == writes + 1);
    CHECK(!device->close_r(&call, &descriptor));
    CHECK(!device->unlink_r(&call, path));
}

static void check_namespace_flush(void)
{
    const devoptab_t *device = devoptab_list[1];
    struct _reent call = {.deviceData = device->deviceData};
    const char *path = "sdmc:/flush-source";
    const char *renamed = "sdmc:/flush-target";
    int descriptor;
    CHECK(!device->open_r(&call, &descriptor, path, O_RDWR | O_CREAT | O_EXCL, 0600));
    unsigned writes = native_writes;
    CHECK(device->write_r(&call, &descriptor, "A", 1) == 1 && native_writes == writes);
    CHECK(!device->rename_r(&call, path, renamed) && native_writes == ++writes);
    CHECK(!device->close_r(&call, &descriptor));
    CHECK(!device->open_r(&call, &descriptor, renamed, O_RDWR, 0));
    CHECK(device->write_r(&call, &descriptor, "B", 1) == 1 && native_writes == writes);
    CHECK(!device->unlink_r(&call, renamed) && native_writes == ++writes);
    char value;
    CHECK(pread(descriptor, &value, 1, 0) == 1 && value == 'B');
    CHECK(!device->close_r(&call, &descriptor));
    CHECK(!device->open_r(&call, &descriptor, path, O_RDWR | O_CREAT | O_EXCL, 0600));
    CHECK(device->write_r(&call, &descriptor, "C", 1) == 1 && native_writes == writes);
    file_system_restore_device_caches();
    CHECK(pread(descriptor, &value, 1, 0) == 1 && value == 'C' && native_writes == writes + 1);
    CHECK(!close(descriptor) && !unlink(path));
}

static void check_write_limits(void)
{
    const devoptab_t *device = devoptab_list[1];
    struct _reent call = {.deviceData = device->deviceData};
    const char *path = "sdmc:/write-limits";
    int descriptor;
    CHECK(!device->open_r(&call, &descriptor, path, O_RDWR | O_CREAT | O_EXCL, 0600));
    char *block = calloc(1, FILE_SYSTEM_DIRECT_WRITE);
    CHECK(block);
    size_t piece = FILE_SYSTEM_DIRECT_WRITE / 2;
    unsigned writes = native_writes;
    for (size_t total = 0; total < FILE_SYSTEM_WRITE_CAPACITY; total += piece)
        CHECK(device->write_r(&call, &descriptor, block, piece) == (ssize_t)piece);
    CHECK(native_writes == writes);
    CHECK(device->write_r(&call, &descriptor, "A", 1) == 1 && native_writes == writes + 1);
    CHECK(last_native_write_size == FILE_SYSTEM_WRITE_CAPACITY);
    CHECK(device->write_r(&call, &descriptor, block, FILE_SYSTEM_DIRECT_WRITE) == FILE_SYSTEM_DIRECT_WRITE);
    CHECK(native_writes == writes + 3 && last_native_write_size == FILE_SYSTEM_DIRECT_WRITE);
    struct stat info;
    CHECK(!fstat(descriptor, &info) && info.st_size == FILE_SYSTEM_WRITE_CAPACITY + 1 + FILE_SYSTEM_DIRECT_WRITE);
    char value;
    CHECK(pread(descriptor, &value, 1, FILE_SYSTEM_WRITE_CAPACITY) == 1 && value == 'A');
    CHECK(!device->close_r(&call, &descriptor) && !unlink(path));
    free(block);
}

static void check_save_tree(RuntimeContext *runtime)
{
    const devoptab_t *device = devoptab_list[0];
    struct _reent reentrancy = {.deviceData = device->deviceData};
    const char *path = "save:/fileA";
    void *writer = malloc(device->structSize);
    void *reader = malloc(device->structSize);
    CHECK(writer && reader);
    unsigned queries = native_queries;
    probe_missing(runtime, ++queries);
    probe_missing(runtime, queries);
    CHECK(!device->open_r(&reentrancy, writer, path, O_RDWR | O_CREAT | O_EXCL, 0600));
    probe_missing(runtime, ++queries);
    const char *folded = "save:/switch/wine/drive_c/Games/NoFile";
    FileSystemState *state = file_system_lock_state(runtime);
    CHECK(state);
    file_system_cache_type(state, folded, FILE_SYSTEM_NATIVE_ENTRY_MISSING, true, file_system_tree_generation(folded));
    file_system_unlock_state();
    CHECK(device->write_r(&reentrancy, writer, "A", 1) == 1);
    probe_missing(runtime, queries);
    state = file_system_lock_state(runtime);
    bool missing_casefolded;
    CHECK(file_system_cached_type(state, "save:/switch/wine/drive_c/Games/nofile", &missing_casefolded) ==
          FILE_SYSTEM_NATIVE_ENTRY_MISSING && missing_casefolded);
    file_system_unlock_state();
    CHECK(!device->open_r(&reentrancy, reader, path, O_RDONLY | O_CREAT, 0600));
    CHECK(!device->close_r(&reentrancy, reader));
    probe_missing(runtime, queries);
    CHECK(!device->open_r(&reentrancy, reader, path, O_RDONLY, 0));
    check_other_devices(device, &reentrancy, writer);
    probe_missing(runtime, queries);
    CHECK(!device->close_r(&reentrancy, reader) && !device->close_r(&reentrancy, writer));
    CHECK(!device->mkdir_r(&reentrancy, "save:/dir", 0700));
    probe_missing(runtime, ++queries);
    state = file_system_lock_state(runtime);
    CHECK(file_system_cached_type(state, folded, NULL) == FILE_SYSTEM_NATIVE_ENTRY_UNKNOWN);
    file_system_unlock_state();
    CHECK(!device->rename_r(&reentrancy, path, "save:/dir/fileB"));
    probe_missing(runtime, ++queries);
    CHECK(!device->unlink_r(&reentrancy, "save:/dir/fileB"));
    probe_missing(runtime, ++queries);
    CHECK(!device->rmdir_r(&reentrancy, "save:/dir"));
    probe_missing(runtime, ++queries);
    check_partial_open(runtime, device, &reentrancy, writer, O_CREAT);
    check_partial_open(runtime, device, &reentrancy, writer, O_TRUNC);
    free(reader);
    free(writer);
}

static void check_romfs_and_save_caches(void)
{
    enum { BLOCK = 1024, READS = 1000, FILE_BYTES = BLOCK * BLOCK };
    const devoptab_t *romfs = devoptab_list[2];
    const devoptab_t *save = devoptab_list[0];
    CHECK(romfs && romfs != &native_romfs && romfs->write_r == NULL && romfs->ftruncate_r == NULL &&
          romfs->fsync_r == NULL && romfs->unlink_r == NULL && romfs->mkdir_r == NULL &&
          romfs->rmdir_r == NULL && romfs->rename_r == NULL && romfs->utimes_r == NULL);
    CHECK(save && save != &native_save);

    const char *rom_path = "romfs:/rom-cache-test";
    char *data = malloc(FILE_BYTES);
    CHECK(data);
    for (size_t index = 0; index < FILE_BYTES; ++index)
        data[index] = (char)(index / BLOCK + index);
    int seed = open(rom_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(seed >= 0 && write(seed, data, FILE_BYTES) == FILE_BYTES && !close(seed));

    struct _reent rom_call = {.deviceData = romfs->deviceData};
    int rom_fd;
    unsigned writes = native_writes;
    CHECK(!romfs->open_r(&rom_call, &rom_fd, rom_path, O_RDONLY, 0));
    unsigned reads = native_reads;
    uint64_t bytes = file_system_device_bytes_read();
    char block[BLOCK];
    for (unsigned index = 0; index < READS; ++index) {
        CHECK(romfs->read_r(&rom_call, &rom_fd, block, BLOCK) == BLOCK);
        CHECK(!memcmp(block, data + index * BLOCK, BLOCK));
    }
    CHECK(native_reads - reads <= 16);
    CHECK(native_writes == writes);
    CHECK(file_system_device_bytes_read() - bytes == READS * BLOCK);
    struct stat info;
    unsigned stats = native_stats;
    CHECK(!romfs->stat_r(&rom_call, rom_path, &info) && info.st_size == FILE_BYTES);
    CHECK(!romfs->stat_r(&rom_call, rom_path, &info) && native_stats == stats + 1);

    const char *save_path = "save:/save-cache-test";
    struct _reent save_call = {.deviceData = save->deviceData};
    int save_writer;
    int save_reader;
    CHECK(!save->open_r(&save_call, &save_writer, save_path, O_RDWR | O_CREAT | O_EXCL, 0600));
    writes = native_writes;
    CHECK(save->write_r(&save_call, &save_writer, "ABCD", 4) == 4 && native_writes == writes);
    CHECK(!save->open_r(&save_call, &save_reader, save_path, O_RDONLY, 0) && native_writes == writes + 1);
    char buf[8];
    CHECK(save->read_r(&save_call, &save_reader, buf, 4) == 4 && !memcmp(buf, "ABCD", 4));
    reads = native_reads;
    CHECK(!save->seek_r(&save_call, &save_reader, 0, SEEK_SET));
    CHECK(save->read_r(&save_call, &save_reader, buf, 4) == 4 && !memcmp(buf, "ABCD", 4));
    CHECK(native_reads == reads);
    CHECK(!save->seek_r(&save_call, &save_writer, 0, SEEK_SET));
    CHECK(save->write_r(&save_call, &save_writer, "Z", 1) == 1);
    CHECK(!save->seek_r(&save_call, &save_reader, 0, SEEK_SET));
    CHECK(save->read_r(&save_call, &save_reader, buf, 4) == 4 && !memcmp(buf, "ZBCD", 4));
    CHECK(!save->ftruncate_r(&save_call, &save_writer, 2));
    CHECK(!save->seek_r(&save_call, &save_reader, 0, SEEK_SET));
    CHECK(save->read_r(&save_call, &save_reader, buf, 4) == 2 && !memcmp(buf, "ZB", 2));

    CHECK(file_system_reclaim_cache() > 0 && !file_system_reclaim_cache());
    CHECK(!romfs->close_r(&rom_call, &rom_fd));
    CHECK(!unlink(rom_path));
    free(data);
    CHECK(!save->close_r(&save_call, &save_reader) && !save->close_r(&save_call, &save_writer));
    CHECK(!save->unlink_r(&save_call, save_path));
}

static void check_associative_slots_and_direct_threshold(void)
{
    enum {
        CHUNKS_PER_FILE = 8,
        STRIDE = CHUNKS_PER_FILE * FILE_SYSTEM_READ_BLOCK,
        FILE_BYTES = CHUNKS_PER_FILE * STRIDE,
        DIRECT_THRESHOLD = 64 * 1024
    };
    const char *path = "sdmc:/cache-8way-direct";
    int seed = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(seed >= 0 && !ftruncate(seed, FILE_BYTES) && !close(seed));
    file_system_install_device_caches();
    const devoptab_t *device = devoptab_list[1];
    struct _reent call = {.deviceData = device->deviceData};
    int fd;
    CHECK(!device->open_r(&call, &fd, path, O_RDONLY, 0));

    unsigned reads = native_reads;
    for (off_t index = 0; index < CHUNKS_PER_FILE; ++index) {
        off_t offset = index * STRIDE;
        char byte;
        CHECK(device->seek_r(&call, &fd, offset, SEEK_SET) == offset);
        CHECK(device->read_r(&call, &fd, &byte, 1) == 1 && !byte);
    }
    CHECK(native_reads == reads + CHUNKS_PER_FILE);

    reads = native_reads;
    unsigned seeks = native_seeks;
    for (off_t index = 0; index < CHUNKS_PER_FILE; ++index) {
        off_t offset = index * STRIDE + 16;
        char byte;
        CHECK(device->seek_r(&call, &fd, offset, SEEK_SET) == offset);
        CHECK(device->read_r(&call, &fd, &byte, 1) == 1 && !byte);
    }
    CHECK(native_reads == reads);
    CHECK(native_seeks == seeks + CHUNKS_PER_FILE);

    CHECK(device->seek_r(&call, &fd, 0, SEEK_SET) == 0);
    reads = native_reads;
    seeks = native_seeks;
    for (unsigned index = 0; index < 32; ++index) {
        char buf[64];
        CHECK(device->read_r(&call, &fd, buf, sizeof(buf)) == (ssize_t)sizeof(buf));
    }
    CHECK(native_reads == reads);
    CHECK(native_seeks == seeks);

    char *direct_buf = malloc(DIRECT_THRESHOLD);
    CHECK(direct_buf != NULL);
    int direct_fd;
    CHECK(!device->open_r(&call, &direct_fd, path, O_RDONLY, 0));
    reads = native_reads;
    CHECK(device->read_r(&call, &direct_fd, direct_buf, DIRECT_THRESHOLD) == DIRECT_THRESHOLD);
    CHECK(native_reads == reads + 1);
    CHECK(device->seek_r(&call, &direct_fd, 0, SEEK_SET) == 0);
    char byte;
    CHECK(device->read_r(&call, &direct_fd, &byte, 1) == 1);
    CHECK(native_reads == reads + 2);
    free(direct_buf);

    CHECK(!device->close_r(&call, &direct_fd));
    CHECK(!device->close_r(&call, &fd));

    const off_t straddle_offset = FILE_SYSTEM_READ_BLOCK - 16;
    char straddle_seed[32];
    for (size_t index = 0; index < sizeof(straddle_seed); ++index)
        straddle_seed[index] = (char)('A' + index);
    int writer = open(path, O_RDWR);
    CHECK(writer >= 0 && pwrite(writer, straddle_seed, sizeof(straddle_seed), straddle_offset) ==
          (ssize_t)sizeof(straddle_seed) && !close(writer));

    int straddle_fd;
    CHECK(!device->open_r(&call, &straddle_fd, path, O_RDONLY, 0));
    CHECK(device->seek_r(&call, &straddle_fd, straddle_offset, SEEK_SET) == straddle_offset);
    reads = native_reads;
    char straddle_read[32];
    CHECK(device->read_r(&call, &straddle_fd, straddle_read, sizeof(straddle_read)) == (ssize_t)sizeof(straddle_read));
    CHECK(!memcmp(straddle_read, straddle_seed, sizeof(straddle_seed)));
    CHECK(native_reads == reads + 2);
    CHECK(!device->close_r(&call, &straddle_fd));

    file_system_restore_device_caches();
    CHECK(!unlink(path));
}

void test_device_read_cache(RuntimeContext *runtime)
{
    enum { BLOCK = 1024, READS = 1000, FILE_BYTES = BLOCK * BLOCK };
    char directory[] = "/tmp/carafe-device-cache-XXXXXX";
    int cwd = open(".", O_RDONLY);
    CHECK(cwd >= 0 && mkdtemp(directory) && !chdir(directory));
    CHECK(!mkdir("save:", 0700) && !mkdir("romfs:", 0700) && !mkdir("sdmc:", 0700));
    native_sd = native_save;
    native_sd.deviceData = &native_sd;
    native_romfs = native_save;
    native_romfs.deviceData = &native_romfs;
    native_romfs.write_r = NULL;
    devoptab_list[1] = &native_sd;
    devoptab_list[2] = &native_romfs;
    CHECK(file_system_load_times() == RUNTIME_STATUS_OK && file_system_install_time_device() == RUNTIME_STATUS_OK);
    check_save_tree(runtime);
    check_write_window(runtime);
    check_write_limits();
    const devoptab_t *device = devoptab_list[1];
    struct _reent reentrancy = {.deviceData = device->deviceData};
    const char *path = "sdmc:/fileA";
    int *writer = malloc(device->structSize);
    int *reader = malloc(device->structSize);
    char *data = malloc(FILE_BYTES);
    CHECK(writer && reader && data);
    for (size_t index = 0; index < FILE_BYTES; ++index)
        data[index] = (char)(index / BLOCK + index);
    CHECK(!device->open_r(&reentrancy, writer, path, O_RDWR | O_CREAT | O_EXCL, 0600));
    CHECK(device->write_r(&reentrancy, writer, data, FILE_BYTES) == FILE_BYTES);
    unsigned stats = native_stats;
    CHECK(!device->open_r(&reentrancy, reader, path, O_RDONLY, 0) && native_stats == stats);
    unsigned reads = native_reads, fstats = native_fstats;
    uint64_t bytes = file_system_device_bytes_read();
    char block[BLOCK];
    for (unsigned index = 0; index < READS; ++index) {
        CHECK(device->read_r(&reentrancy, reader, block, BLOCK) == BLOCK);
        CHECK(!memcmp(block, data + index * BLOCK, BLOCK));
    }
    CHECK(native_reads - reads <= 16 && native_fstats == fstats);
    printf("%u x %u-byte reads: %u native reads, %u fstats\n", READS, BLOCK,
           native_reads - reads, native_fstats - fstats);
    CHECK(file_system_device_bytes_read() - bytes == READS * BLOCK);
    struct stat info;
    CHECK(!device->stat_r(&reentrancy, path, &info) && info.st_size == FILE_BYTES);
    CHECK(!device->stat_r(&reentrancy, path, &info) && native_stats == stats + 1);
    CHECK(!device->fstat_r(&reentrancy, reader, &info) && info.st_size == FILE_BYTES);
    CHECK(!device->fstat_r(&reentrancy, reader, &info) && native_fstats == fstats + 1);
    CHECK(!device->seek_r(&reentrancy, writer, 0, SEEK_SET));
    CHECK(device->write_r(&reentrancy, writer, "Z", 1) == 1);
    CHECK(!device->seek_r(&reentrancy, reader, 0, SEEK_SET));
    CHECK(device->read_r(&reentrancy, reader, block, BLOCK) == BLOCK && block[0] == 'Z');
    CHECK(!device->ftruncate_r(&reentrancy, writer, 1));
    CHECK(!device->seek_r(&reentrancy, reader, 0, SEEK_SET));
    CHECK(device->read_r(&reentrancy, reader, block, BLOCK) == 1 && block[0] == 'Z');
    CHECK(device->read_r(&reentrancy, reader, block, BLOCK) == 0);
    CHECK(!device->fstat_r(&reentrancy, reader, &info) && info.st_size == 1);
    CHECK(!device->ftruncate_r(&reentrancy, writer, 1));
    allocate_during_read = true;
    CHECK(!device->seek_r(&reentrancy, reader, 0, SEEK_SET));
    CHECK(device->read_r(&reentrancy, reader, block, 1) == 1 && block[0] == 'Z' && !allocate_during_read);
    reads = native_reads;
    for (unsigned index = 0; index < 2; ++index) {
        CHECK(!device->seek_r(&reentrancy, reader, 0, SEEK_SET));
        CHECK(device->read_r(&reentrancy, reader, block, 1) == 1 && block[0] == 'Z');
    }
    CHECK(native_reads == reads + 2 && !file_system_reclaim_cache());
    CHECK(!device->close_r(&reentrancy, reader) && !device->close_r(&reentrancy, writer));
    CHECK(!device->unlink_r(&reentrancy, path));
    file_system_restore_time_device();
    file_system_release_times();
    free(reader);
    free(writer);
    free(data);
    file_system_install_device_caches();
    check_romfs_and_save_caches();
    check_namespace_flush();
    check_shared_cache_limit();
    check_dynamic_cache_and_reclaim();
    check_associative_slots_and_direct_threshold();
    CHECK(devoptab_list[1] == &native_sd && devoptab_list[2] == &native_romfs);
    devoptab_list[1] = devoptab_list[2] = NULL;
    file_system_set_entry_type_lookup(NULL);
    CHECK(!rmdir("sdmc:") && !rmdir("romfs:") && !rmdir("save:") && !fchdir(cwd) && !close(cwd) && !rmdir(directory));
}
