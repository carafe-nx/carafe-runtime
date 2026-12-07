#ifndef CARAFE_FILE_SYSTEM_ROMFS_INDEX_H
#define CARAFE_FILE_SYSTEM_ROMFS_INDEX_H

#include "file_system.h"

RuntimeStatus file_system_index_romfs_root(const char *root);
void file_system_release_romfs_index(void);
FileSystemNativeEntryType file_system_romfs_entry_type(const char *path);

#endif
