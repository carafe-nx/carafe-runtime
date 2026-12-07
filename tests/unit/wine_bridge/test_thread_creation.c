#undef NDEBUG
#include <assert.h>
#include <switch/arm/counter.h>
#include <switch/kernel/svc.h>
#include <../dlls/ntdll/unix/horizon_private.h>
#include "memory.h"
#include "thread_creation_abi.h"

enum {
    GUEST_START = 0x200000,
    CONFLICT_PAGE = 0x400000,
    GUEST_END = 0x18140000,
    STACK_END = 0x40000000,
    THREADS_PER_PAGE = 8,
    MODEL_QUOTA = 24,
    STEP_NS = 2000000,
    COLLISION_RETRY_LIMIT = 256,
    QUOTA_SLEEP_LIMIT = 2500
};

struct HorizonLifecycle horizon_lifecycle = {.tebs = 1};
volatile int wine_nx_quit_requested;
static const Result out_of_resource = MAKERESULT(Module_Kernel, KernelError_OutOfResource);
static const Result out_of_memory = MAKERESULT(Module_Kernel, KernelError_OutOfMemory);
static const Result invalid_memory_state = MAKERESULT(Module_Kernel, KernelError_InvalidMemoryState);
static uint64_t thread_pages[MODEL_QUOTA];
static unsigned int creates, closes, sleeps;
static uint64_t time_ns;
static bool memory_locked;
static uint64_t guest_end = GUEST_END, native_end = STACK_END;
static uint64_t collision_page = CONFLICT_PAGE;
static bool fail_next_query_after_create;
static unsigned int forced_collisions, forced_quota;

Result __wrap_svcCreateThread(Handle *handle, ThreadFunc entry, void *argument, void *stack, s32 priority, s32 cpu);

void virtmemLock(void)
{
    assert(!memory_locked);
    memory_locked = true;
}

void virtmemUnlock(void)
{
    assert(memory_locked);
    memory_locked = false;
}

RuntimeStatus memory_switch_compact_guest_window(MemoryView *guest_window, uint64_t *scan_end)
{
    assert(memory_locked);
    *guest_window = guest_end ? (MemoryView){GUEST_START, guest_end - GUEST_START} : (MemoryView){0};
    *scan_end = native_end;
    return RUNTIME_STATUS_OK;
}

Result svcQueryMemory(MemoryInfo *memory, uint32_t *page, uint64_t address)
{
    assert(memory_locked && guest_end);
    if (fail_next_query_after_create && creates) {
        fail_next_query_after_create = false;
        return invalid_memory_state;
    }
    *page = 0;
    uint64_t start = 0, end = native_end;
    for (Handle handle = 0; handle < MODEL_QUOTA; ++handle) {
        uint64_t mapped = thread_pages[handle];
        if (!mapped)
            continue;
        if (mapped <= address && address < mapped + MEMORY_PAGE_SIZE) {
            *memory = (MemoryInfo){mapped, MEMORY_PAGE_SIZE, MemType_ThreadLocal};
            return 0;
        }
        if (mapped > address && mapped < end)
            end = mapped;
        if (mapped < address && mapped + MEMORY_PAGE_SIZE > start)
            start = mapped + MEMORY_PAGE_SIZE;
    }
    *memory = (MemoryInfo){start, end - start, MemType_Unmapped};
    return 0;
}

static uint64_t native_tls_page(void)
{
    for (uint64_t page = guest_end; page < native_end; page += MEMORY_PAGE_SIZE) {
        size_t used = 0;
        for (Handle handle = 0; handle < MODEL_QUOTA; ++handle)
            used += thread_pages[handle] == page;
        if (used < THREADS_PER_PAGE)
            return page;
    }
    assert(false);
    return 0;
}

Result svcCreateThread(Handle *handle, ThreadFunc entry, void *argument, void *stack, s32 priority, s32 cpu)
{
    assert(memory_locked == (guest_end != 0) && entry && stack && priority >= 0);
    (void)argument;
    (void)cpu;
    ++creates;
    if (forced_quota) {
        --forced_quota;
        return out_of_resource;
    }
    for (Handle slot = 1; slot < MODEL_QUOTA; ++slot) {
        if (thread_pages[slot])
            continue;
        if (forced_collisions) {
            thread_pages[slot] = collision_page;
            --forced_collisions;
        } else {
            thread_pages[slot] = native_tls_page();
        }
        *handle = slot;
        return 0;
    }
    return out_of_resource;
}

Result svcCloseHandle(Handle handle)
{
    assert(handle > 0 && handle < MODEL_QUOTA && thread_pages[handle]);
    thread_pages[handle] = 0;
    ++closes;
    return 0;
}

uint64_t armGetSystemTick(void)
{
    return time_ns;
}

uint64_t armTicksToNs(uint64_t ticks)
{
    return ticks;
}

void svcSleepThread(int64_t nanoseconds)
{
    assert(!memory_locked && nanoseconds == STEP_NS);
    ++sleeps;
    time_ns += (uint64_t)nanoseconds;
}

void horizon_trace(const char *format, ...)
{
    (void)format;
}

static void run_thread(void *argument)
{
    (void)argument;
    assert(false);
}

static Result create_guest_thread(Handle *handle)
{
    static _Alignas(16) unsigned char stack[16];
    return __wrap_svcCreateThread(handle, run_thread, NULL, stack + sizeof(stack), 44, -2);
}

static void reset_counters(void)
{
    creates = closes = sleeps = 0;
    time_ns = 1;
}

static void test_collision_retries(void)
{
    thread_pages[0] = GUEST_START;
    forced_collisions = 1;
    Handle handle = INVALID_HANDLE;
    assert(create_guest_thread(&handle) == 0);
    assert(thread_pages[handle] == GUEST_END && creates == 2 && closes == 1 && sleeps == 0);
    assert(thread_pages[0] == GUEST_START);
    assert(svcCloseHandle(handle) == 0);
    thread_pages[0] = GUEST_END;

    reset_counters();
    forced_collisions = COLLISION_RETRY_LIMIT;
    handle = INVALID_HANDLE;
    assert(create_guest_thread(&handle) == out_of_memory && handle == INVALID_HANDLE);
    assert(creates == COLLISION_RETRY_LIMIT && closes == creates && sleeps == 0);

    reset_counters();
    fail_next_query_after_create = true;
    assert(create_guest_thread(&handle) == invalid_memory_state && handle == INVALID_HANDLE);
    assert(creates == 1 && closes == 1 && sleeps == 0);

    reset_counters();
    guest_end = 0;
    forced_collisions = 1;
    assert(create_guest_thread(&handle) == 0);
    assert(thread_pages[handle] == CONFLICT_PAGE && creates == 1 && closes == 0);
    assert(svcCloseHandle(handle) == 0);
    guest_end = GUEST_END;
}

static void test_quota_retry(void)
{
    reset_counters();
    forced_quota = 1;
    Handle handle = INVALID_HANDLE;
    assert(create_guest_thread(&handle) == out_of_resource && handle == INVALID_HANDLE);
    assert(creates == 1 && sleeps == 0);

    wine_bridge_set_guest_thread_wait_active(true);
    reset_counters();
    forced_quota = 1;
    forced_collisions = 1;
    assert(create_guest_thread(&handle) == 0);
    assert(creates == 3 && sleeps == 1 && closes == 1);
    assert(svcCloseHandle(handle) == 0);

    reset_counters();
    handle = INVALID_HANDLE;
    forced_quota = QUOTA_SLEEP_LIMIT + 1;
    assert(create_guest_thread(&handle) == out_of_resource && handle == INVALID_HANDLE);
    assert(creates == QUOTA_SLEEP_LIMIT + 1 && sleeps == QUOTA_SLEEP_LIMIT && closes == 0);
    assert(time_ns - 1 == UINT64_C(5000000000));

    reset_counters();
    forced_quota = 1;
    wine_nx_quit_requested = 1;
    assert(create_guest_thread(&handle) == out_of_resource && sleeps == 0);
    wine_nx_quit_requested = 0;
    wine_bridge_set_guest_thread_wait_active(false);
}

static size_t active_model_threads(void)
{
    size_t count = 0;
    for (Handle slot = 1; slot < MODEL_QUOTA; ++slot)
        count += thread_pages[slot] != 0;
    return count;
}

static void test_holders(void)
{
    reset_counters();
    hold_thread_local_pages();
    assert(active_model_threads() == 2 && creates == MODEL_QUOTA && sleeps == 0);
    hold_thread_local_pages();
    assert(creates == MODEL_QUOTA);

    wine_bridge_set_guest_thread_wait_active(true);
    reset_counters();
    forced_quota = 1;
    Handle handle = INVALID_HANDLE;
    assert(create_guest_thread(&handle) == 0);
    assert(creates == 2 && sleeps == 0 && closes == 1 && active_model_threads() == 2);
    wine_bridge_set_guest_thread_wait_active(false);
    assert(active_model_threads() == 1 && closes == 2);
    assert(svcCloseHandle(handle) == 0);
}

static void test_wide_profile_threads(void)
{
    guest_end = MEMORY_WIDE_BASE;
    native_end = UINT64_C(0x8000000000);
    collision_page = guest_end - MEMORY_PAGE_SIZE;
    thread_pages[0] = guest_end;
    reset_counters();
    forced_collisions = 1;
    Handle handle = INVALID_HANDLE;
    assert(create_guest_thread(&handle) == 0);
    assert(creates == 2 && closes == 1 && sleeps == 0 && thread_pages[handle] == guest_end);
    assert(svcCloseHandle(handle) == 0);
    test_holders();
}

int main(void)
{
    test_collision_retries();
    test_quota_retry();
    test_holders();
    test_wide_profile_threads();
    assert(active_model_threads() == 0);
    return 0;
}
