#ifndef CARAFE_WINE_BRIDGE_INTERNAL_H
#define CARAFE_WINE_BRIDGE_INTERNAL_H

#include "file_system.h"
#include "wine_bridge.h"

enum {
    WINE_BRIDGE_DEVICE_COUNT = 4,
    WINE_BRIDGE_STATUS_SUCCESS = 0
};

#define WINE_BRIDGE_STATUS_UNSUCCESSFUL UINT32_C(0xc0000001)
#define WINE_BRIDGE_STATUS_INVALID_HANDLE UINT32_C(0xc0000008)
#define WINE_BRIDGE_STATUS_INVALID_PARAMETER UINT32_C(0xc000000d)
#define WINE_BRIDGE_STATUS_INVALID_SYSTEM_SERVICE UINT32_C(0xc000001c)
#define WINE_BRIDGE_STATUS_NO_MEMORY UINT32_C(0xc0000017)
#define WINE_BRIDGE_STATUS_ACCESS_DENIED UINT32_C(0xc0000022)
#define WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL UINT32_C(0xc0000023)
#define WINE_BRIDGE_STATUS_NAME_COLLISION UINT32_C(0xc0000035)
#define WINE_BRIDGE_STATUS_NOT_SUPPORTED UINT32_C(0xc00000bb)
#define WINE_BRIDGE_STATUS_DEVICE_BUSY UINT32_C(0x80000011)
#define WINE_BRIDGE_STATUS_IO_DEVICE_ERROR UINT32_C(0xc0000185)

WineBridgeNtStatus wine_bridge_runtime_to_ntstatus(RuntimeStatus status);
RuntimeStatus wine_bridge_file_status(FileSystemStatus status);
FileSystemStatus wine_bridge_register_device(RuntimeContext *runtime, size_t index);
FileSystemStatus wine_bridge_unregister_device(RuntimeContext *runtime, size_t index);

#endif
