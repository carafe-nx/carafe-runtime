#include <errno.h>
#include <string.h>
#include <unistd.h>

#include "native_file_lookup.h"

static int romfs_lookup(char *path, FileSystemNativeEntryType *type)
{
    switch (file_system_resolve_romfs_path(path, FILE_SYSTEM_PATH_CAPACITY, type)) {
    case FILE_SYSTEM_SUCCESS:
        return 0;
    case FILE_SYSTEM_NOT_SUPPORTED:
        return ENOSYS;
    case FILE_SYSTEM_NAME_NOT_FOUND:
    case FILE_SYSTEM_PATH_NOT_FOUND:
        return ENOENT;
    case FILE_SYSTEM_NOT_A_DIRECTORY:
        return ENOTDIR;
    case FILE_SYSTEM_NAME_TOO_LONG:
        return ENAMETOOLONG;
    default:
        return EIO;
    }
}

static int query_file(RuntimeContext *runtime, char *path, bool no_follow, struct stat *info)
{
    FileSystemNativeEntryType type;
    int error = romfs_lookup(path, &type);
    if (!error)
        return info ? stat(path, info) : 0;
    if (error != ENOSYS) {
        errno = error;
        return -1;
    }
#ifdef __SWITCH__
    {
        switch (file_system_lookup_entry_type(runtime, path)) {
        case FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY:
        case FILE_SYSTEM_NATIVE_ENTRY_FILE:
            if (!info)
                return 0;
            break;
        case FILE_SYSTEM_NATIVE_ENTRY_MISSING:
            errno = ENOENT;
            return -1;
        default:
            break;
        }
    }
#else
    (void)runtime;
#endif
    struct stat scratch;
    if (!info)
        info = &scratch;
    return no_follow ? lstat(path, info) : stat(path, info);
}

int wine_native_file_lookup(RuntimeContext *runtime, const char *path, bool from_read_layer,
                            bool no_follow, struct stat *info, char resolved[FILE_SYSTEM_PATH_CAPACITY])
{
    if (from_read_layer) {
        size_t length = strlen(path);
        if (length >= FILE_SYSTEM_PATH_CAPACITY) {
            errno = ENAMETOOLONG;
            return -1;
        }
        memcpy(resolved, path, length + 1);
        if (query_file(runtime, resolved, no_follow, info) == 0)
            return 0;
        if (errno != ENOENT)
            return -1;
    }
    for (unsigned layer = 0;; ++layer) {
        int error = file_system_native_layer_path(runtime, path, from_read_layer, layer, resolved,
                                                  FILE_SYSTEM_PATH_CAPACITY);
        if (error) {
            if (error == ENOENT) {
                struct stat pak_info;
                if (file_system_native_pak_stat(runtime, path, info ? info : &pak_info)) {
                    size_t length = strlen(path);
                    if (length >= FILE_SYSTEM_PATH_CAPACITY) {
                        errno = ENAMETOOLONG;
                        return -1;
                    }
                    memcpy(resolved, path, length + 1);
                    return 0;
                }
            }
            errno = error;
            return -1;
        }
        if (query_file(runtime, resolved, no_follow, info) == 0)
            return 0;
        if (errno != ENOENT)
            return -1;
    }
}

FILE *wine_native_open_read_file(RuntimeContext *runtime, const char *path)
{
    FILE *file = fopen(path, "rb");
    if (file || errno != ENOENT)
        return file;
    char physical_path[FILE_SYSTEM_PATH_CAPACITY];
    if (!wine_native_file_lookup(runtime, path, false, false, NULL, physical_path)) {
        file = fopen(physical_path, "rb");
        if (file || errno != ENOENT)
            return file;
    }
    int descriptor = file_system_native_pak_open(runtime, path);
    if (descriptor < 0)
        return NULL;
    file = fdopen(descriptor, "rb");
    if (!file)
        close(descriptor);
    return file;
}

DIR *wine_native_open_directory(RuntimeContext *runtime, const char *path, unsigned *next_layer)
{
    char resolved[FILE_SYSTEM_PATH_CAPACITY];
    for (unsigned layer = *next_layer;; ++layer) {
        int error = file_system_native_layer_path(runtime, path, false, layer, resolved, sizeof(resolved));
        if (error) {
            errno = error;
            return NULL;
        }
        FileSystemNativeEntryType type;
        error = romfs_lookup(resolved, &type);
        if (error == ENOENT)
            continue;
        if (!error && type != FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY)
            error = ENOTDIR;
        DIR *directory = NULL;
        if (!error || error == ENOSYS)
            directory = opendir(resolved);
        else
            errno = error;
        if (directory) {
            *next_layer = layer + 1;
            return directory;
        }
        if (errno != ENOENT) {
            if (*next_layer && errno == ENOTDIR)
                errno = ENOENT;
            return NULL;
        }
    }
}
