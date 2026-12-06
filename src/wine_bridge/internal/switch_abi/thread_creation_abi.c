#include "thread_creation_abi.h"

#include <errno.h>
#include <stdatomic.h>
#include <switch/arm/counter.h>
#include <switch/kernel/svc.h>
#include <switch/result.h>

#define WINE_UNIX_LIB
#include <windef.h>
#include <winternl.h>
#include <../dlls/ntdll/unix/horizon_private.h>

enum { THREAD_WAIT_STEP_NS = 2000000, NANOSECONDS_PER_MILLISECOND = 1000000, INITIAL_THREAD_WAIT_REPORTS = 8 };

static const uint64_t thread_wait_timeout_ns = UINT64_C(5000000000);
static atomic_bool guest_thread_wait_active;
static atomic_uint thread_wait_count;
static _Thread_local bool defer_thread_wait;
static _Thread_local bool thread_limit_reached;

extern volatile int wine_nx_quit_requested __attribute__((weak));
extern void horizon_trace(const char *format, ...);
int __real_pthread_create(pthread_t *thread, const pthread_attr_t *attributes,
                          void *(*entry)(void *), void *argument);
Result __real_svcCreateThread(Handle *handle, ThreadFunc entry, void *argument, void *stack, s32 priority, s32 cpu);

void wine_bridge_set_guest_thread_wait_active(bool active)
{
    atomic_store_explicit(&guest_thread_wait_active, active, memory_order_relaxed);
}

bool wine_bridge_wait_for_thread_slot(WineThreadCreationRetry *retry, bool quota_exhausted)
{
    if (!quota_exhausted || !atomic_load_explicit(&guest_thread_wait_active, memory_order_relaxed) ||
        (&wine_nx_quit_requested && __atomic_load_n(&wine_nx_quit_requested, __ATOMIC_RELAXED)) ||
        __atomic_load_n(&horizon_lifecycle.tebs, __ATOMIC_RELAXED) <= 0)
        return false;
    const uint64_t now = armTicksToNs(armGetSystemTick());
    if (!retry->started)
        retry->started = now;
    else if (now - retry->started >= thread_wait_timeout_ns)
        return false;
    svcSleepThread(THREAD_WAIT_STEP_NS);
    return true;
}

void wine_bridge_report_thread_wait(const WineThreadCreationRetry *retry, bool placed)
{
    if (!retry->started)
        return;
    const unsigned int waits = atomic_fetch_add_explicit(&thread_wait_count, 1, memory_order_relaxed) + 1;
    if (waits > INITIAL_THREAD_WAIT_REPORTS && (waits & (waits - 1)))
        return;
    const uint64_t elapsed = armTicksToNs(armGetSystemTick()) - retry->started;
    horizon_trace("[THREAD] limit reached; waited %llu ms, %s (wait %u)",
                  (unsigned long long)(elapsed / NANOSECONDS_PER_MILLISECOND),
                  placed ? "a place came free" : "no place came free", waits);
}

Result __wrap_svcCreateThread(Handle *handle, ThreadFunc entry, void *argument, void *stack, s32 priority, s32 cpu)
{
    WineThreadCreationRetry retry = {0};
    Result result;
    do {
        result = __real_svcCreateThread(handle, entry, argument, stack, priority, cpu);
        thread_limit_reached = result == MAKERESULT(Module_Kernel, KernelError_OutOfResource);
    } while (!defer_thread_wait && wine_bridge_wait_for_thread_slot(&retry, thread_limit_reached));
    wine_bridge_report_thread_wait(&retry, R_SUCCEEDED(result));
    return result;
}

int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attributes,
                          void *(*entry)(void *), void *argument)
{
    thread_limit_reached = false;
    const int error = __real_pthread_create(thread, attributes, entry, argument);
    return error && thread_limit_reached ? EAGAIN : error;
}

int wine_bridge_try_thread_create(pthread_t *thread, const pthread_attr_t *attributes,
                                  void *(*entry)(void *), void *argument, bool *quota_exhausted)
{
    defer_thread_wait = true;
    const int error = __wrap_pthread_create(thread, attributes, entry, argument);
    defer_thread_wait = false;
    *quota_exhausted = error && thread_limit_reached;
    return error;
}
