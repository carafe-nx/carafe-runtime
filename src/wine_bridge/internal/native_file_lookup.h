#ifndef CARAFE_WINE_NATIVE_FILE_LOOKUP_H
#define CARAFE_WINE_NATIVE_FILE_LOOKUP_H

#include <dirent.h>
#include <stdbool.h>
#include <sys/stat.h>

#include "file_system.h"

int wine_native_file_lookup(RuntimeContext *runtime, const char *path, bool from_read_layer,
                            bool no_follow, struct stat *info, char resolved[FILE_SYSTEM_PATH_CAPACITY]);
DIR *wine_native_open_directory(RuntimeContext *runtime, const char *path, unsigned *next_layer);

#endif
