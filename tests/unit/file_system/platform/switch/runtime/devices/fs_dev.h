#ifndef TEST_FILE_SYSTEM_FS_DEV_H
#define TEST_FILE_SYSTEM_FS_DEV_H

#include <stdint.h>

typedef int32_t Result;
#define R_SUCCEEDED(result) ((result) == 0)
#define MAKERESULT(module, description) ((Result)((module) | ((description) << 9)))

enum { FS_MAX_PATH = 769 };
typedef struct FsFileSystem { int handle; } FsFileSystem;
typedef enum FsDirEntryType { FsDirEntryType_Dir, FsDirEntryType_File } FsDirEntryType;
int fsdevTranslatePath(const char *path, FsFileSystem **file_system, char *native_path);
Result fsFsGetEntryType(FsFileSystem *file_system, const char *path, FsDirEntryType *type);

#endif
