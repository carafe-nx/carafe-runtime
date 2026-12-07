#ifndef TEST_WINE_BRIDGE_SWITCH_H
#define TEST_WINE_BRIDGE_SWITCH_H

#include <switch/services/applet.h>

enum { InfoType_ProgramId, CUR_PROCESS_HANDLE, FsSaveDataType_Device, FsSaveDataSpaceId_User };

typedef struct FsFileSystem FsFileSystem;
typedef struct FsSaveDataAttribute {
    uint64_t application_id;
    int save_data_type;
} FsSaveDataAttribute;
typedef struct FsSaveDataCreationInfo {
    uint64_t save_data_size, journal_size, available_size, owner_id;
    int save_data_space_id;
} FsSaveDataCreationInfo;
typedef struct FsSaveDataMetaInfo {
    int type;
} FsSaveDataMetaInfo;

Result svcGetInfo(uint64_t *, int, int, uint64_t);
Result fsCreateSaveDataFileSystem(const FsSaveDataAttribute *, const FsSaveDataCreationInfo *,
                                 const FsSaveDataMetaInfo *);
FsFileSystem *fsdevGetDeviceFileSystem(const char *name);
Result fsdevMountDeviceSaveData(const char *name, uint64_t program_id);
int fsdevUnmountDevice(const char *name);
Result fsdevCommitDevice(const char *name);

#endif
