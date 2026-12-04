#include <errno.h>
#include <limits.h>
#include <string.h>
#include <time.h>

#ifndef __SWITCH__
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "synchronization_internal.h"

static bool address_aligned(const void *address, size_t size)
{
    return address && (uintptr_t)address % size == 0;
}

RuntimeStatus sync_futex_wait(RuntimeContext *context, const uint32_t *address, uint32_t expected_value,
                              uint64_t timeout_nanoseconds)
{
    (void)context;
    if (!address_aligned(address, sizeof(*address))) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
#ifdef __SWITCH__
    int64_t timeout = timeout_nanoseconds == SYNCHRONIZATION_INFINITE ? -1 :
                      timeout_nanoseconds > INT64_MAX ? INT64_MAX : (int64_t)timeout_nanoseconds;
    Result result = svcWaitForAddress((void *)address, ArbitrationType_WaitIfEqual,
                                      (int32_t)expected_value, timeout);
    if (R_SUCCEEDED(result)) {
        return RUNTIME_STATUS_OK;
    }
    if (R_MODULE(result) == Module_Kernel) {
        switch (R_DESCRIPTION(result)) {
        case KernelError_InvalidState:
            return RUNTIME_STATUS_OK;
        case KernelError_TimedOut:
        case KernelError_Cancelled:
            return RUNTIME_STATUS_BUSY;
        }
    }
#else
    uint64_t deadline = sync_deadline(sync_now(), timeout_nanoseconds);
    for (;;) {
        struct timespec time;
        struct timespec *timeout = NULL;
        if (deadline != SYNCHRONIZATION_INFINITE) {
            uint64_t now = sync_now();
            uint64_t remaining = deadline > now ? deadline - now : 0;
            time = (struct timespec){ (time_t)(remaining / SYNCHRONIZATION_NANOSECONDS_PER_SECOND),
                                      (long)(remaining % SYNCHRONIZATION_NANOSECONDS_PER_SECOND) };
            timeout = &time;
        }
        if (syscall(SYS_futex, address, FUTEX_WAIT_PRIVATE, expected_value, timeout, NULL, 0) == 0 ||
            errno == EAGAIN) {
            return RUNTIME_STATUS_OK;
        }
        if (errno == ETIMEDOUT) {
            return RUNTIME_STATUS_BUSY;
        }
        if (errno != EINTR) {
            break;
        }
    }
#endif
    return RUNTIME_STATUS_IO_ERROR;
}

RuntimeStatus sync_futex_wake(RuntimeContext *context, const uint32_t *address, uint32_t maximum_waiters)
{
    (void)context;
    if (!address_aligned(address, sizeof(*address))) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (maximum_waiters == 0) {
        return RUNTIME_STATUS_OK;
    }
    int count = maximum_waiters > INT_MAX ? INT_MAX : (int)maximum_waiters;
#ifdef __SWITCH__
    return R_SUCCEEDED(svcSignalToAddress((void *)address, SignalType_Signal, 0, count)) ?
           RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
#else
    return syscall(SYS_futex, address, FUTEX_WAKE_PRIVATE, count, NULL, NULL, 0) >= 0 ?
           RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
#endif
}

void sync_rendezvous_append(Rendezvous **list, Rendezvous *waiter)
{
    while (*list) {
        list = &(*list)->next;
    }
    waiter->list = list;
    *list = waiter;
}

void sync_rendezvous_detach(SyncSleep *sleep)
{
    Rendezvous *waiter = (Rendezvous *)sleep;
    *waiter->list = waiter->next;
    if (waiter->next) {
        waiter->next->list = waiter->list;
    }
}

static Rendezvous **address_bucket(SynchronizationDomain *domain, const void *address)
{
    uintptr_t value = (uintptr_t)address;
    return &domain->address_buckets[(value ^ (value / SYNCHRONIZATION_ADDRESS_BUCKETS)) %
                                    SYNCHRONIZATION_ADDRESS_BUCKETS];
}

static bool address_matches(const void *address, const void *expected, size_t size)
{
    switch (size) {
    case sizeof(uint8_t):
        return __atomic_load_n((const uint8_t *)address, __ATOMIC_SEQ_CST) == *(const uint8_t *)expected;
    case sizeof(uint16_t): {
        uint16_t value;
        memcpy(&value, expected, sizeof(value));
        return __atomic_load_n((const uint16_t *)address, __ATOMIC_SEQ_CST) == value;
    }
    case sizeof(uint32_t): {
        uint32_t value;
        memcpy(&value, expected, sizeof(value));
        return __atomic_load_n((const uint32_t *)address, __ATOMIC_SEQ_CST) == value;
    }
    case sizeof(uint64_t): {
        uint64_t value;
        memcpy(&value, expected, sizeof(value));
        return __atomic_load_n((const uint64_t *)address, __ATOMIC_SEQ_CST) == value;
    }
    }
    return false;
}

RuntimeStatus synchronization_address_wait(SynchronizationThread *thread, const void *address,
                                           const void *expected, size_t size, uint64_t timeout_nanoseconds,
                                           SynchronizationWaitResult *out_result)
{
    if (!thread || !expected || !out_result ||
        (size != 1 && size != 2 && size != 4 && size != 8) || !address_aligned(address, size)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    SynchronizationDomain *domain = thread->domain;
    uint64_t deadline = sync_deadline(sync_now(), timeout_nanoseconds);
    RuntimeStatus status = sync_lock(domain, false);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (thread->sleep) {
        sync_unlock(domain);
        return RUNTIME_STATUS_BUSY;
    }
    Rendezvous waiter = { .sleep = { .thread = thread, .deadline = deadline, .detach = sync_rendezvous_detach },
                          .key = (uintptr_t)address };
    if (!sync_interrupt_locked(&waiter.sleep)) {
        if (!address_matches(address, expected, size)) {
            sync_complete_locked(&waiter.sleep, SYNCHRONIZATION_SIGNALED, SIZE_MAX, 0);
        } else if (sync_now() >= deadline) {
            sync_complete_locked(&waiter.sleep, SYNCHRONIZATION_TIMED_OUT, SIZE_MAX, 0);
        }
    }
    if (waiter.sleep.completed) {
        *out_result = waiter.sleep.result;
        sync_unlock(domain);
        return RUNTIME_STATUS_OK;
    }
    status = sync_sleep_initialize(&waiter.sleep);
    if (status != RUNTIME_STATUS_OK) {
        sync_unlock(domain);
        return status;
    }
    sync_rendezvous_append(address_bucket(domain, address), &waiter);
    return sync_sleep_locked(&waiter.sleep, NULL, out_result);
}

RuntimeStatus synchronization_address_wake(SynchronizationDomain *domain, const void *address,
                                           uint32_t maximum_waiters, uint32_t *out_woken)
{
    if (!domain || !address || !out_woken) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RuntimeStatus status = sync_lock(domain, false);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    uint32_t woken = 0;
    uint64_t now = sync_now();
    for (Rendezvous *waiter = *address_bucket(domain, address); waiter && woken < maximum_waiters;) {
        Rendezvous *next = waiter->next;
        if (waiter->key == (uintptr_t)address) {
            if (now < waiter->sleep.deadline) {
                sync_complete_locked(&waiter->sleep, SYNCHRONIZATION_SIGNALED, SIZE_MAX, 0);
                ++woken;
            } else {
                sync_complete_locked(&waiter->sleep, SYNCHRONIZATION_TIMED_OUT, SIZE_MAX, 0);
            }
        }
        waiter = next;
    }
    sync_unlock(domain);
    *out_woken = woken;
    return RUNTIME_STATUS_OK;
}
