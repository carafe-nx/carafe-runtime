#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <switch/runtime/devices/fs_dev.h>

#include "native_file_lookup.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

static FsFileSystem save_device;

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
