#include <errno.h>
#include <string.h>
#include <unistd.h>

#include "native_file_lookup.h"

int wine_native_file_lookup(RuntimeContext *runtime, const char *path, bool from_read_layer,
                            bool no_follow, struct stat *info, char resolved[FILE_SYSTEM_PATH_CAPACITY])
{
    const FileSystemNativeStatOptions options = {
        .scope = from_read_layer ? FILE_SYSTEM_NATIVE_SCOPE_READ_LAYER : FILE_SYSTEM_NATIVE_SCOPE_WRITABLE_FIRST,
        .symlink_mode = no_follow ? FILE_SYSTEM_NATIVE_NO_FOLLOW : FILE_SYSTEM_NATIVE_FOLLOW_SYMLINKS,
        .out_info = info,
        .out_resolved = resolved,
        .capacity = resolved ? FILE_SYSTEM_PATH_CAPACITY : 0
    };
    return file_system_native_stat(runtime, path, &options);
}

FILE *wine_native_open_read_file(RuntimeContext *runtime, const char *path)
{
    int descriptor = file_system_open_native_read(runtime, path);
    if (descriptor < 0)
        return NULL;
    FILE *file = fdopen(descriptor, "rb");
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
        error = file_system_romfs_lookup_errno(resolved, sizeof(resolved), &type);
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
