#ifndef TEST_MEMORY_SWITCH_H
#define TEST_MEMORY_SWITCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint32_t Result;
typedef uint32_t Handle;
typedef struct VirtmemReservation VirtmemReservation;

typedef struct MemoryInfo {
    uint64_t addr;
    uint64_t size;
    uint32_t type;
} MemoryInfo;

typedef enum InfoType {
    InfoType_AslrRegionAddress,
    InfoType_AslrRegionSize,
    InfoType_HeapRegionAddress,
    InfoType_HeapRegionSize,
    InfoType_AliasRegionAddress,
    InfoType_AliasRegionSize,
    InfoType_StackRegionAddress,
    InfoType_StackRegionSize
} InfoType;

enum {
    INVALID_HANDLE = 0,
    CUR_PROCESS_HANDLE = 1,
    Module_Kernel = 1,
    KernelError_OutOfMemory = 104,
    KernelError_ResourceExhausted = 103,
    KernelError_InvalidMemoryState = 106,
    KernelError_OutOfResource = 132,
    MemType_Unmapped = 0,
    MemType_ThreadLocal = 0x0c,
    MemState_Type = 0xff,
    Perm_None = 0,
    Perm_R = 1,
    Perm_W = 2,
    Perm_X = 4
};

#define R_SUCCEEDED(result) (!(result))
#define R_FAILED(result) (!R_SUCCEEDED(result))
#define R_MODULE(result) ((result) & 511u)
#define R_DESCRIPTION(result) ((result) >> 9)
#define MAKERESULT(module, description) ((Result)((module) | ((description) << 9)))

Handle envGetOwnProcessHandle(void);
bool envIsSyscallHinted(unsigned int number);
void virtmemLock(void);
void virtmemUnlock(void);
VirtmemReservation *virtmemAddReservation(void *address, size_t size);
void virtmemRemoveReservation(VirtmemReservation *reservation);
void *virtmemFindAslr(size_t size, size_t guard);
void *virtmemFindStack(size_t size, size_t guard);
void *virtmemFindCodeMemory(size_t size, size_t guard);
Result svcQueryMemory(MemoryInfo *memory, uint32_t *page, uint64_t address);
Result svcGetInfo(uint64_t *value, InfoType type, Handle handle, uint64_t id);
Result svcMapProcessCodeMemory(Handle handle, uint64_t address, uint64_t source, size_t size);
Result svcUnmapProcessCodeMemory(Handle handle, uint64_t address, uint64_t source, size_t size);
Result svcSetProcessMemoryPermission(Handle handle, uint64_t address, size_t size, uint32_t protection);
Result svcMapProcessMemory(void *address, Handle handle, uint64_t source, size_t size);
Result svcUnmapProcessMemory(void *address, Handle handle, uint64_t source, size_t size);
void armDCacheFlush(void *address, size_t size);
void armICacheInvalidate(void *address, size_t size);

#endif
