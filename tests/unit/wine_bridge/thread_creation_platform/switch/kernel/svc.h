#ifndef TEST_THREAD_CREATION_SVC_H
#define TEST_THREAD_CREATION_SVC_H

#include <switch.h>

typedef int32_t s32;
typedef void (*ThreadFunc)(void *);

Result svcCreateThread(Handle *handle, ThreadFunc entry, void *argument, void *stack, s32 priority, s32 cpu);
Result svcCloseHandle(Handle handle);
void svcSleepThread(int64_t nanoseconds);

#endif
