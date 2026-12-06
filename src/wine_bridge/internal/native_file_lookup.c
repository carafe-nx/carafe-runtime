#include <errno.h>
#include <string.h>

#include "native_file_lookup.h"

static int query_file(const char *path, bool no_follow, struct stat *info)
{
#ifdef __SWITCH__
    if (!info) {
        switch (file_system_native_entry_type(path)) {
        case FILE_SYSTEM_NATIVE_ENTRY_DIRECTORY:
        case FILE_SYSTEM_NATIVE_ENTRY_FILE:
            return 0;
        case FILE_SYSTEM_NATIVE_ENTRY_MISSING:
            errno = ENOENT;
            return -1;
        default:
            break;
        }
    }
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
        if (query_file(resolved, no_follow, info) == 0)
            return 0;
        if (errno != ENOENT)
            return -1;
    }
    for (unsigned layer = 0;; ++layer) {
        int error = file_system_native_layer_path(runtime, path, from_read_layer, layer, resolved,
                                                  FILE_SYSTEM_PATH_CAPACITY);
        if (error) {
            errno = error;
            return -1;
        }
        if (query_file(resolved, no_follow, info) == 0)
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
    if (wine_native_file_lookup(runtime, path, false, false, NULL, physical_path))
        return NULL;
    return fopen(physical_path, "rb");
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
        DIR *directory = opendir(resolved);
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
