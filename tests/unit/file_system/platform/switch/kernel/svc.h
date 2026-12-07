#ifndef TEST_FILE_SYSTEM_SVC_H
#define TEST_FILE_SYSTEM_SVC_H

#include <stdint.h>
#include <switch/result.h>

typedef uint32_t Handle;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t s32;
enum { CUR_THREAD_HANDLE = 42 };
Result svcGetThreadPriority(s32 *priority, Handle handle);
Result svcSetThreadPriority(Handle handle, s32 priority);
Result svcGetThreadCoreMask(s32 *core, u64 *mask, Handle handle);

void svcSleepThread(int64_t nanoseconds);

#endif
