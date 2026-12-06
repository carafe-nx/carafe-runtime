#include "thread_creation_abi.h"

#include <errno.h>
#include <switch/arm/counter.h>
#include <switch/kernel/svc.h>
#include <switch/result.h>

enum { HORIZON_KERNEL_MODULE = 1, HORIZON_THREAD_LIMIT_REACHED = 132 };

static _Thread_local bool thread_limit_reached;

extern void horizon_trace(const char *format, ...);
int __real_pthread_create(pthread_t *thread, const pthread_attr_t *attributes,
                          void *(*entry)(void *), void *argument);
Result __real_svcCreateThread(Handle *handle, ThreadFunc entry, void *argument, void *stack, s32 priority, s32 cpu);

Result __wrap_svcCreateThread(Handle *handle, ThreadFunc entry, void *argument, void *stack, s32 priority, s32 cpu)
{
    Result result = __real_svcCreateThread(handle, entry, argument, stack, priority, cpu);
    thread_limit_reached = result == MAKERESULT(HORIZON_KERNEL_MODULE, HORIZON_THREAD_LIMIT_REACHED);
    return result;
}

int wine_bridge_try_thread_create(pthread_t *thread, const pthread_attr_t *attributes,
                                  void *(*entry)(void *), void *argument)
{
    thread_limit_reached = false;
    int error = __real_pthread_create(thread, attributes, entry, argument);
    return error && thread_limit_reached ? EAGAIN : error;
}

int carafe_wine_create_guest_worker(pthread_t *thread, const pthread_attr_t *attributes,
                                    void *(*entry)(void *), void *argument)
{
    return wine_bridge_try_thread_create(thread, attributes, entry, argument);
}

bool wine_bridge_wait_for_thread_slot(WineThreadCreationRetry *retry, int error)
{
    const uint64_t timeout_ns = UINT64_C(20000000000);
    const uint64_t report_interval_ns = UINT64_C(5000000000);
    enum { FAST_PERIOD_NS = 100000000, FAST_SLEEP_NS = 2000000, SLOW_SLEEP_NS = 20000000 };
    if (error != EAGAIN)
        return false;
    uint64_t now = armGetSystemTick();
    if (!retry->started)
        retry->started = retry->last_reported = now;
    uint64_t elapsed = armTicksToNs(now - retry->started);
    if (armTicksToNs(now - retry->last_reported) >= report_interval_ns || elapsed >= timeout_ns) {
        horizon_trace("[THREAD] Horizon thread quota exhausted for %llu ms",
                      (unsigned long long)(elapsed / UINT64_C(1000000)));
        retry->last_reported = now;
    }
    if (elapsed >= timeout_ns)
        return false;
    uint64_t interval = elapsed < FAST_PERIOD_NS ? FAST_SLEEP_NS : SLOW_SLEEP_NS;
    svcSleepThread(interval < timeout_ns - elapsed ? interval : timeout_ns - elapsed);
    return true;
}

int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attributes,
                          void *(*entry)(void *), void *argument)
{
    WineThreadCreationRetry retry = {0};
    int error;
    do {
        error = wine_bridge_try_thread_create(thread, attributes, entry, argument);
    } while (wine_bridge_wait_for_thread_slot(&retry, error));
    return error;
}
