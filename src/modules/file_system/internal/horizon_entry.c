#include <errno.h>
#include <string.h>
#include <switch/runtime/devices/fs_dev.h>

#include "file_system.h"
#include "horizon_entry.h"
#include "romfs_index.h"

bool file_system_native_path_fits(const char *path)
{
    static const char sd_prefix[] = "sdmc:/";
    static const char save_prefix[] = "save:/";
    if (!strncmp(path, sd_prefix, sizeof(sd_prefix) - 1) ||
        !strncmp(path, save_prefix, sizeof(save_prefix) - 1))
        return strlen(strchr(path, ':') + 1) < FS_MAX_PATH;
    return true;
}

FileSystemNativeEntryType file_system_native_entry_type(const char *path)
{
    enum {
        HORIZON_FILE_SYSTEM_MODULE = 2,
        HORIZON_FILE_SYSTEM_PATH_NOT_FOUND = 1,
        HORIZON_FILE_SYSTEM_INVALID_CHARACTER = 6004
    };
    static const char sd_prefix[] = "sdmc:/";
    static const char save_prefix[] = "save:/";
    if (path && !strncmp(path, "romfs:/", sizeof("romfs:/") - 1))
        return file_system_romfs_entry_type(path);
    if (!path || !file_system_native_path_fits(path) || (strncmp(path, sd_prefix, sizeof(sd_prefix) - 1) &&
                  strncmp(path, save_prefix, sizeof(save_prefix) - 1)))
        return FILE_SYSTEM_NATIVE_ENTRY_UNKNOWN;

    char native_path[FS_MAX_PATH];
    FsFileSystem *file_system;
    int saved_error = errno;
    int translated = fsdevTranslatePath(path, &file_system, native_path);
    errno = saved_error;
    if (translated != 0)
        return FILE_SYSTEM_NATIVE_ENTRY_UNKNOWN;

    FsDirEntryType type;
    Result result = fsFsGetEntryType(file_system, native_path, &type);
    if (R_SUCCEEDED(result)) {
        if (type == FsDirEntryType_Dir)
            return FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY;
        if (type == FsDirEntryType_File)
            return FILE_SYSTEM_NATIVE_ENTRY_FILE;
    }
    if (result == MAKERESULT(HORIZON_FILE_SYSTEM_MODULE, HORIZON_FILE_SYSTEM_PATH_NOT_FOUND) ||
        result == MAKERESULT(HORIZON_FILE_SYSTEM_MODULE, HORIZON_FILE_SYSTEM_INVALID_CHARACTER))
        return FILE_SYSTEM_NATIVE_ENTRY_MISSING;
    return FILE_SYSTEM_NATIVE_ENTRY_UNKNOWN;
}
