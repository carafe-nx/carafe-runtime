#include "thread_creation_abi.h"

#include <errno.h>
#include <stdatomic.h>
#include <switch/kernel/virtmem.h>
#include <switch/arm/counter.h>
#include <switch/kernel/svc.h>
#include <switch/result.h>
#include "memory.h"

#define WINE_UNIX_LIB
#include <windef.h>
#include <winternl.h>
#include <../dlls/ntdll/unix/horizon_private.h>

enum {
    THREAD_WAIT_STEP_NS = 2000000,
    NANOSECONDS_PER_MILLISECOND = 1000000,
    INITIAL_THREAD_WAIT_REPORTS = 8,
    THREAD_LOCAL_RETRY_LIMIT = 256,
    APPLICATION_THREAD_LIMIT = 96,
    HOLDER_PRIORITY = 0x3b,
    HOLDER_DEFAULT_CPU = -2,
    HOLDER_STACK_ALIGNMENT = 16
};

typedef struct ThreadLocalPages {
    uint64_t addresses[APPLICATION_THREAD_LIMIT];
    size_t count;
} ThreadLocalPages;

static const uint64_t thread_wait_timeout_ns = UINT64_C(5000000000);
static const Result thread_quota_exhausted = MAKERESULT(Module_Kernel, KernelError_OutOfResource);
static const Result invalid_memory_state = MAKERESULT(Module_Kernel, KernelError_InvalidMemoryState);
static ThreadLocalPages previous_guest_pages;
static ThreadLocalPages scanned_pages;
static bool guest_range_may_contain_tls = true;
static Handle thread_local_holders[APPLICATION_THREAD_LIMIT];
static size_t thread_local_holder_count;
static bool thread_local_hold_attempted;
static _Alignas(HOLDER_STACK_ALIGNMENT) unsigned char holder_stack[HOLDER_STACK_ALIGNMENT];
static atomic_bool guest_thread_wait_active;
static atomic_uint thread_wait_count;
static _Thread_local bool defer_thread_wait;
static _Thread_local bool thread_limit_reached;

extern volatile int wine_nx_quit_requested __attribute__((weak));
extern void horizon_trace(const char *format, ...);
int __real_pthread_create(pthread_t *thread, const pthread_attr_t *attributes,
                          void *(*entry)(void *), void *argument);
Result __real_svcCreateThread(Handle *handle, ThreadFunc entry, void *argument, void *stack, s32 priority, s32 cpu);

static Result scan_thread_local_pages(uint64_t cursor, uint64_t end, ThreadLocalPages *pages)
{
    pages->count = 0;
    while (cursor < end) {
        MemoryInfo memory;
        uint32_t page_info;
        Result result = svcQueryMemory(&memory, &page_info, cursor);
        if (R_FAILED(result))
            return result;
        if (memory.addr > cursor || memory.size > UINT64_MAX - memory.addr || memory.addr + memory.size <= cursor)
            return invalid_memory_state;
        uint64_t next = memory.addr + memory.size;
        if ((memory.type & MemState_Type) == MemType_ThreadLocal) {
            for (uint64_t page = cursor; page < next && page < end; page += MEMORY_PAGE_SIZE) {
                if (pages->count == APPLICATION_THREAD_LIMIT)
                    return invalid_memory_state;
                pages->addresses[pages->count++] = page;
            }
        }
        cursor = next;
    }
    return 0;
}

static bool only_existing_guest_pages(void)
{
    size_t previous = 0;
    for (size_t index = 0; index < scanned_pages.count; ++index) {
        uint64_t address = scanned_pages.addresses[index];
        while (previous < previous_guest_pages.count && previous_guest_pages.addresses[previous] < address)
            ++previous;
        if (previous == previous_guest_pages.count || previous_guest_pages.addresses[previous] != address)
            return false;
    }
    return true;
}

static Result create_thread_with_safe_tls(Handle *handle, ThreadFunc entry, void *argument,
                                          void *stack, s32 priority, s32 cpu, MemoryView guest)
{
    uint64_t guest_end = guest.address + guest.size;
    for (unsigned int attempt = 0; attempt < THREAD_LOCAL_RETRY_LIMIT; ++attempt) {
        if (guest_range_may_contain_tls) {
            Result result = scan_thread_local_pages(guest.address, guest_end, &previous_guest_pages);
            if (R_FAILED(result))
                return result;
            guest_range_may_contain_tls = previous_guest_pages.count != 0;
        }

        Handle created;
        Result result = __real_svcCreateThread(&created, entry, argument, stack, priority, cpu);
        if (R_FAILED(result))
            return result;
        result = scan_thread_local_pages(guest.address, guest_end, &scanned_pages);
        if (R_SUCCEEDED(result) && only_existing_guest_pages()) {
            *handle = created;
            return 0;
        }
        Result closed = svcCloseHandle(created);
        if (R_FAILED(closed))
            return closed;
        if (R_FAILED(result))
            return result;
    }
    return MAKERESULT(Module_Kernel, KernelError_OutOfMemory);
}

static Result create_thread(Handle *handle, ThreadFunc entry, void *argument, void *stack, s32 priority, s32 cpu)
{
    MemoryView guest;
    uint64_t native_end;
    virtmemLock();
    RuntimeStatus status = memory_switch_compact_guest_window(&guest, &native_end);
    if (status == RUNTIME_STATUS_OK && guest.size) {
        Result result = create_thread_with_safe_tls(handle, entry, argument, stack, priority, cpu, guest);
        virtmemUnlock();
        return result;
    }
    virtmemUnlock();
    if (status != RUNTIME_STATUS_OK)
        return invalid_memory_state;
    return __real_svcCreateThread(handle, entry, argument, stack, priority, cpu);
}

static Result close_tls_holder(void)
{
    Result result = svcCloseHandle(thread_local_holders[thread_local_holder_count - 1]);
    if (R_SUCCEEDED(result))
        --thread_local_holder_count;
    return result;
}

static bool release_tls_holders(bool release_all)
{
    Result result = 0;
    bool released = false;
    virtmemLock();
    while (thread_local_holder_count) {
        result = close_tls_holder();
        if (R_SUCCEEDED(result))
            released = true;
        if (!release_all || R_FAILED(result))
            break;
    }
    if (release_all)
        thread_local_hold_attempted = false;
    virtmemUnlock();
    if (R_FAILED(result))
        horizon_trace("[TLS] could not close page holder: %#x", result);
    return released;
}

static void tls_holder_entry(void *argument)
{
    (void)argument;
}

static Result populate_tls_holders(MemoryView guest, uint64_t native_end)
{
    const uint64_t native_start = guest.address + guest.size;
    Result result = scan_thread_local_pages(native_start, native_end, &scanned_pages);
    if (R_FAILED(result))
        return result;
    size_t native_pages = scanned_pages.count;
    Handle temporary[APPLICATION_THREAD_LIMIT];
    size_t temporary_count = 0;

    for (size_t index = thread_local_holder_count; index < APPLICATION_THREAD_LIMIT; ++index) {
        Handle created;
        result = create_thread_with_safe_tls(&created, tls_holder_entry, NULL, holder_stack + sizeof(holder_stack),
                                             HOLDER_PRIORITY, HOLDER_DEFAULT_CPU, guest);
        if (R_FAILED(result))
            break;
        result = scan_thread_local_pages(native_start, native_end, &scanned_pages);
        if (R_SUCCEEDED(result) && scanned_pages.count > native_pages)
            thread_local_holders[thread_local_holder_count++] = created;
        else
            temporary[temporary_count++] = created;
        if (R_FAILED(result))
            break;
        native_pages = scanned_pages.count;
    }
    for (size_t index = 0; index < temporary_count; ++index) {
        Result closed = svcCloseHandle(temporary[index]);
        if (R_FAILED(closed)) {
            thread_local_holders[thread_local_holder_count++] = temporary[index];
            result = closed;
        }
    }
    return result == thread_quota_exhausted ? 0 : result;
}

void hold_thread_local_pages(void)
{
    MemoryView guest;
    uint64_t native_end;
    size_t holders = 0;
    Result result = 0;
    virtmemLock();
    if (!thread_local_hold_attempted) {
        if (memory_switch_compact_guest_window(&guest, &native_end) != RUNTIME_STATUS_OK)
            result = invalid_memory_state;
        else if (guest.size) {
            thread_local_hold_attempted = true;
            result = populate_tls_holders(guest, native_end);
            holders = thread_local_holder_count;
        }
    }
    virtmemUnlock();
    if (holders || R_FAILED(result))
        horizon_trace("[TLS] holding %zu native TLS pages: %#x", holders, result);
}

void wine_bridge_set_guest_thread_wait_active(bool active)
{
    atomic_store_explicit(&guest_thread_wait_active, active, memory_order_relaxed);
    if (!active)
        release_tls_holders(true);
}

bool wine_bridge_wait_for_thread_slot(WineThreadCreationRetry *retry, bool quota_exhausted)
{
    if (!quota_exhausted || !atomic_load_explicit(&guest_thread_wait_active, memory_order_relaxed) ||
        (&wine_nx_quit_requested && __atomic_load_n(&wine_nx_quit_requested, __ATOMIC_RELAXED)) ||
        __atomic_load_n(&horizon_lifecycle.tebs, __ATOMIC_RELAXED) <= 0)
        return false;
    if (release_tls_holders(false))
        return true;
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
        result = create_thread(handle, entry, argument, stack, priority, cpu);
        thread_limit_reached = result == thread_quota_exhausted;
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
