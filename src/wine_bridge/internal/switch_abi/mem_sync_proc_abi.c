#include <errno.h>
#include <limits.h>
#include <malloc.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <switch/arm/counter.h>
#include <switch/kernel/mutex.h>
#include <switch/kernel/svc.h>
#include <switch/kernel/thread.h>
#include <switch/result.h>

#define WINE_UNIX_LIB
#include <ntstatus.h>
#include <windef.h>
#include <winternl.h>
#include <../dlls/ntdll/unix/horizon_mman.h>
#include <../dlls/ntdll/unix/horizon_private.h>

#include "../wine_bridge_internal.h"
#include "../protocol_objects_internal.h"
#include "lock_wait_abi.h"

extern RuntimeContext *wine_bridge_active_runtime(void);
extern GuestProcess *wine_bridge_current_process(void);
extern GuestProcess *carafe_wine_current_memory_process(void);
extern void horizon_bind_native_stack(TEB *teb);
extern int horizon_capture_context(CONTEXT *context);
extern void horizon_continue_context(const CONTEXT *context);
extern int wine_nx_fex_active __attribute__((weak));
extern void wine_nx_fex_continue_context(const CONTEXT *context) __attribute__((weak, noreturn));

enum {
    HORIZON_WINDOWS_CORE_MASK = 0x7,
    HORIZON_NANOSECONDS_PER_INTERRUPT_TICK = 100,
    HORIZON_VA_FREE_RANGE_COUNT = 6,
    HORIZON_VA_MEMORY_TYPE_COUNT = 32,
    HORIZON_VA_MEMORY_TYPE_MASK = 0xff
};

static const uintptr_t horizon_aslr_fallback_start = UINT64_C(0x08000000);
static const uintptr_t horizon_aslr_fallback_limit = UINT64_C(0x8000000000);
static const uint64_t bytes_per_mebibyte = UINT64_C(1024) * 1024;

static RMutex session_view_lock;
static Mutex lifecycle_lock;
static atomic_uint cached_core_mask;
static atomic_uint next_core_index;
static struct horizon_lifecycle_counters lifecycle_baseline;
static bool lifecycle_baseline_taken;

struct horizon_lifecycle_counters horizon_lifecycle;
__thread int horizon_suspend_pending;

static int vm_result(RuntimeStatus status, int missing_error)
{
    switch (status) {
    case RUNTIME_STATUS_OK: return 0;
    case RUNTIME_STATUS_INVALID_ARGUMENT: errno = EINVAL; break;
    case RUNTIME_STATUS_NOT_FOUND: errno = missing_error; break;
    case RUNTIME_STATUS_ALREADY_EXISTS: errno = EEXIST; break;
    case RUNTIME_STATUS_OUT_OF_MEMORY:
    case RUNTIME_STATUS_LIMIT_REACHED: errno = ENOMEM; break;
    case RUNTIME_STATUS_NOT_SUPPORTED: errno = ENOTSUP; break;
    case RUNTIME_STATUS_PERMISSION_DENIED: errno = EACCES; break;
    case RUNTIME_STATUS_BUSY: errno = EBUSY; break;
    default: errno = EIO; break;
    }
    return -1;
}

static bool round_mapping_size(size_t size, size_t *rounded)
{
    const size_t page_mask = MEMORY_PAGE_SIZE - 1;
    if (!size || size > SIZE_MAX - page_mask)
        return false;
    *rounded = (size + page_mask) & ~page_mask;
    return true;
}

static bool valid_vm_range(uintptr_t address, size_t size)
{
    return !(address % MEMORY_PAGE_SIZE) && size <= UINTPTR_MAX - address;
}

static bool convert_protection(int protection, MemoryProtection *out_protection)
{
    if (protection & ~(PROT_READ | PROT_WRITE | PROT_EXEC))
        return false;
    if (protection & PROT_WRITE)
        protection &= ~PROT_EXEC;
    *out_protection = (protection & PROT_READ ? MEMORY_PROTECTION_READ : 0) |
                      (protection & PROT_WRITE ? MEMORY_PROTECTION_WRITE : 0) |
                      (protection & PROT_EXEC ? MEMORY_PROTECTION_EXECUTE : 0);
    return true;
}

static RuntimeStatus map_anonymous(RuntimeContext *runtime, GuestProcess *process,
                                    const MemoryAllocationRequest *request, int flags, MemoryView *view)
{
    GuestMemoryContext *memory;
    const uint32_t guest_pid = processes_guest_memory_pid(process);
    RuntimeStatus status = memory_context_get(runtime, guest_pid ? process : NULL, &memory);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = memory_allocate(memory, request, view);
    if (status != RUNTIME_STATUS_ALREADY_EXISTS || !request->placement.address)
        return status;
    if (flags & (MAP_FIXED_NOREPLACE | MAP_EXCL))
        return status;
    if (!(flags & MAP_FIXED)) {
        MemoryAllocationRequest unhinted = *request;
        unhinted.placement = (MemoryPlacement){0};
        return memory_allocate(memory, &unhinted, view);
    }
    MemoryView span = {request->placement.address, request->size};
    status = memory_protect_owned_span(runtime, guest_pid, span, request->protection, true);
    if (status == RUNTIME_STATUS_OK)
        *view = span;
    return status;
}

static int read_mapping(int descriptor, off_t offset, const MemoryView *view, size_t length)
{
    char *destination = (void *)(uintptr_t)view->address;
    while (length) {
        ssize_t transferred = pread(descriptor, destination, length, offset);
        if (transferred < 0 && errno == EINTR)
            continue;
        if (transferred <= 0)
            return transferred < 0 ? -1 : 0;
        destination += transferred;
        offset += transferred;
        length -= (size_t)transferred;
    }
    return 0;
}

static int populate_file_mapping(RuntimeContext *runtime, uint32_t guest_pid, const MemoryView *view,
                                 size_t length, int descriptor, off_t offset, MemoryProtection protection)
{
    int result = read_mapping(descriptor, offset, view, length);
    if (!result)
        result = vm_result(memory_protect_owned_span(runtime, guest_pid, *view, protection, false), ENOMEM);
    if (result) {
        int saved_error = errno;
        RuntimeStatus cleanup = memory_release_owned_span(runtime, guest_pid, *view);
        if (cleanup != RUNTIME_STATUS_OK)
            horizon_trace("[VA] failed to release a file mapping: %s", runtime_status_to_string(cleanup));
        errno = saved_error;
    }
    return result;
}

static RuntimeStatus map_shared_file(RuntimeContext *runtime, GuestProcess *process, int descriptor, off_t offset,
                                     const MemoryAllocationRequest *request, int flags, MemoryView *view)
{
    GuestMemoryContext *context;
    RuntimeStatus status = memory_context_get(runtime, processes_guest_memory_pid(process) ? process : NULL,
                                              &context);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = memory_mapping_map_shared(context, descriptor, (uint64_t)offset, request,
                                       (flags & MAP_FIXED) != 0, view);
    if (status == RUNTIME_STATUS_ALREADY_EXISTS && request->placement.address &&
        !(flags & (MAP_FIXED | MAP_FIXED_NOREPLACE | MAP_EXCL))) {
        MemoryAllocationRequest unhinted = *request;
        unhinted.placement.address = 0;
        status = memory_mapping_map_shared(context, descriptor, (uint64_t)offset, &unhinted, false, view);
    }
    return status;
}

void *horizon_mmap(void *start, size_t size, int prot, int flags, int fd, off_t offset)
{
    const uintptr_t address = (uintptr_t)start;
    const bool anonymous = (flags & MAP_ANONYMOUS) != 0;
    size_t rounded_size;
    MemoryProtection protection;
    off_t file_end;
    if (!round_mapping_size(size, &rounded_size) || !valid_vm_range(address, rounded_size) ||
        !convert_protection(prot, &protection) ||
        ((flags & (MAP_FIXED | MAP_FIXED_NOREPLACE | MAP_EXCL)) && !address) ||
        (!anonymous && (fd < 0 || offset < 0 || offset % (off_t)MEMORY_PAGE_SIZE || size > SSIZE_MAX ||
                        __builtin_add_overflow(offset, (off_t)size, &file_end)))) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    RuntimeContext *runtime = wine_bridge_active_runtime();
    GuestProcess *process = carafe_wine_current_memory_process();
    MemoryAllocationRequest request = {
        .placement = {.address = address, .alignment = address ? MEMORY_PAGE_SIZE : 0},
        .size = rounded_size,
        .protection = anonymous ? protection : MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE
    };
    MemoryView view;
    horizon_lock_session_views();
    if (!anonymous && (flags & MAP_SHARED)) {
        request.protection = protection;
        RuntimeStatus shared = map_shared_file(runtime, process, fd, offset, &request, flags, &view);
        if (shared != RUNTIME_STATUS_NOT_FOUND || (protection & MEMORY_PROTECTION_WRITE)) {
            horizon_unlock_session_views();
            return vm_result(shared, ENODEV) ? MAP_FAILED : (void *)(uintptr_t)view.address;
        }
        request.protection = MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE;
    }
    int result = vm_result(map_anonymous(runtime, process, &request, flags, &view), ENOMEM);
    if (!result && !anonymous)
        result = populate_file_mapping(runtime, processes_guest_memory_pid(process), &view,
                                       size, fd, offset, protection);
    horizon_unlock_session_views();
    return result ? MAP_FAILED : (void *)(uintptr_t)view.address;
}

int horizon_mprotect(void *start, size_t size, int prot)
{
    const uintptr_t address = (uintptr_t)start;
    MemoryProtection protection;
    if (!address || !round_mapping_size(size, &size) || !valid_vm_range(address, size) ||
        !convert_protection(prot, &protection))
        return vm_result(RUNTIME_STATUS_INVALID_ARGUMENT, EINVAL);

    RuntimeContext *runtime = wine_bridge_active_runtime();
    const uint32_t guest_pid = processes_guest_memory_pid(carafe_wine_current_memory_process());
    horizon_lock_session_views();
    RuntimeStatus status = memory_protect_owned_span(runtime, guest_pid, (MemoryView){address, size}, protection, false);
    horizon_unlock_session_views();
    return vm_result(status, ENOMEM);
}

int horizon_munmap(void *start, size_t size)
{
    const uintptr_t address = (uintptr_t)start;
    if (!address || !round_mapping_size(size, &size) || !valid_vm_range(address, size))
        return vm_result(RUNTIME_STATUS_INVALID_ARGUMENT, EINVAL);

    RuntimeContext *runtime = wine_bridge_active_runtime();
    const uint32_t guest_pid = processes_guest_memory_pid(carafe_wine_current_memory_process());
    horizon_lock_session_views();
    RuntimeStatus status = memory_release_owned_span(runtime, guest_pid, (MemoryView){address, size});
    horizon_unlock_session_views();
    return vm_result(status, ENOMEM);
}

int horizon_msync(void *start, size_t size)
{
    const uintptr_t address = (uintptr_t)start;
    if (!address || !round_mapping_size(size, &size) || !valid_vm_range(address, size))
        return vm_result(RUNTIME_STATUS_INVALID_ARGUMENT, EINVAL);

    RuntimeContext *runtime = wine_bridge_active_runtime();
    const uint32_t guest_pid = processes_guest_memory_pid(carafe_wine_current_memory_process());
    horizon_lock_session_views();
    RuntimeStatus status = memory_flush_owned_span(runtime, guest_pid, (MemoryView){address, size});
    horizon_unlock_session_views();
    return vm_result(status, ENOMEM);
}

int horizon_madvise(void *start, size_t size, int advice)
{
    const uintptr_t address = (uintptr_t)start;
    if (!address || !round_mapping_size(size, &size) || !valid_vm_range(address, size))
        return vm_result(RUNTIME_STATUS_INVALID_ARGUMENT, EINVAL);

    RuntimeContext *runtime = wine_bridge_active_runtime();
    const uint32_t guest_pid = processes_guest_memory_pid(carafe_wine_current_memory_process());
    horizon_lock_session_views();
    RuntimeStatus status = memory_advise_subrange(runtime, guest_pid, address, size, (uint32_t)advice);
    horizon_unlock_session_views();
    return vm_result(status, ENOMEM);
}

void horizon_lock_session_views(void)
{
    rmutexLock(&session_view_lock);
}

void horizon_unlock_session_views(void)
{
    rmutexUnlock(&session_view_lock);
}

static bool query_kernel_region(InfoType address_type, InfoType size_type, u64 *address, u64 *size)
{
    return R_SUCCEEDED(svcGetInfo(address, address_type, CUR_PROCESS_HANDLE, 0)) &&
           R_SUCCEEDED(svcGetInfo(size, size_type, CUR_PROCESS_HANDLE, 0)) &&
           *size && *size <= UINTPTR_MAX - *address;
}

void horizon_get_address_space_limits(void **start, void **limit)
{
    u64 address, size;
    if (query_kernel_region(InfoType_AslrRegionAddress, InfoType_AslrRegionSize, &address, &size)) {
        *start = (void *)(uintptr_t)address;
        *limit = (void *)(uintptr_t)(address + size);
        return;
    }
    *start = (void *)horizon_aslr_fallback_start;
    *limit = (void *)horizon_aslr_fallback_limit;
}

int horizon_get_kernel_regions(void **starts, size_t *sizes, int max)
{
    static const InfoType region_types[][2] = {
        {InfoType_HeapRegionAddress, InfoType_HeapRegionSize},
        {InfoType_AliasRegionAddress, InfoType_AliasRegionSize}
    };
    int count = 0;
    for (size_t index = 0; index < sizeof(region_types) / sizeof(*region_types) && count < max; ++index) {
        u64 address, size;
        if (!query_kernel_region(region_types[index][0], region_types[index][1], &address, &size))
            continue;
        starts[count] = (void *)(uintptr_t)address;
        sizes[count++] = (size_t)size;
    }
    return count;
}

void horizon_get_memory_info(unsigned long long *total, unsigned long long *used)
{
    extern char *fake_heap_start, *fake_heap_end;
    u64 value;
    *total = R_SUCCEEDED(svcGetInfo(&value, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0)) ? value : 0;
    *used = R_SUCCEEDED(svcGetInfo(&value, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0)) ? value : 0;
    const uintptr_t heap_start = (uintptr_t)fake_heap_start;
    const uintptr_t heap_end = (uintptr_t)fake_heap_end;
    const uint64_t heap_size = heap_end > heap_start ? heap_end - heap_start : 0;
    const struct mallinfo heap = mallinfo();
    const uint64_t arena_size = (unsigned int)heap.arena;
    uint64_t heap_free = (unsigned int)heap.fordblks;
    if (arena_size < heap_size)
        heap_free += heap_size - arena_size;
    if (heap_free > heap_size)
        heap_free = heap_size;
    if (heap_free > *total)
        heap_free = *total;
    if (*used > *total - heap_free)
        *used = *total - heap_free;
}

typedef struct FreeAddressRange {
    uint64_t start;
    uint64_t size;
} FreeAddressRange;

static void record_free_range(FreeAddressRange *ranges, FreeAddressRange range)
{
    for (size_t index = 0; index < HORIZON_VA_FREE_RANGE_COUNT; ++index) {
        if (range.size > ranges[index].size) {
            size_t remaining = HORIZON_VA_FREE_RANGE_COUNT - index - 1;
            memmove(&ranges[index + 1], &ranges[index], remaining * sizeof(*ranges));
            ranges[index] = range;
            return;
        }
    }
}

void horizon_log_low_address_space(void)
{
    uint64_t type_sizes[HORIZON_VA_MEMORY_TYPE_COUNT] = {0};
    FreeAddressRange free_ranges[HORIZON_VA_FREE_RANGE_COUNT] = {0};
    for (uint64_t address = 0; address < MEMORY_WIDE_BASE;) {
        MemoryInfo region;
        u32 page_info;
        if (R_FAILED(svcQueryMemory(&region, &page_info, address)) || region.addr > address || !region.size)
            break;
        uint64_t end = region.size < MEMORY_WIDE_BASE - region.addr ? region.addr + region.size : MEMORY_WIDE_BASE;
        if (end <= address)
            break;
        const uint32_t type = region.type & HORIZON_VA_MEMORY_TYPE_MASK;
        const size_t bucket = type < HORIZON_VA_MEMORY_TYPE_COUNT ? type : HORIZON_VA_MEMORY_TYPE_COUNT - 1;
        type_sizes[bucket] += end - address;
        if (type == MemType_Unmapped)
            record_free_range(free_ranges, (FreeAddressRange){address, end - address});
        address = end;
    }

    char line[512];
    size_t length = 0;
    for (size_t type = 0; type < HORIZON_VA_MEMORY_TYPE_COUNT; ++type) {
        if (!type_sizes[type])
            continue;
        int written = snprintf(line + length, sizeof(line) - length, " %#zx:%llu", type,
                               (unsigned long long)(type_sizes[type] / bytes_per_mebibyte));
        if (written < 0 || (size_t)written >= sizeof(line) - length)
            break;
        length += (size_t)written;
    }
    line[length] = '\0';
    horizon_trace("[VA] low 4 GiB by memory type (MiB):%s", line);
    for (size_t index = 0; index < HORIZON_VA_FREE_RANGE_COUNT && free_ranges[index].size; ++index) {
        horizon_trace("[VA] free range %llu MiB at %#llx",
                      (unsigned long long)(free_ranges[index].size / bytes_per_mebibyte),
                      (unsigned long long)free_ranges[index].start);
    }
}

int horizon_futex_wait(const int *addr, int value, long long timeout_ns)
{
    Result result = svcWaitForAddress((void *)addr, ArbitrationType_WaitIfEqual, value,
                                     timeout_ns < 0 ? -1 : timeout_ns);
    if (R_SUCCEEDED(result))
        return 0;
    errno = EINVAL;
    if (R_MODULE(result) == Module_Kernel) {
        if (R_DESCRIPTION(result) == KernelError_TimedOut)
            errno = ETIMEDOUT;
        else if (R_DESCRIPTION(result) == KernelError_InvalidState)
            errno = EAGAIN;
    }
    return -1;
}

void horizon_futex_wake(const int *addr, int count)
{
    (void)svcSignalToAddress((void *)addr, SignalType_Signal, 0, count);
}

BOOL carafe_wine_has_bound_thread(void)
{
    WineBridgeConnection *connection = wine_bridge_current_connection();
    return connection && connection->thread_id;
}

void carafe_wine_thread_checkpoint(void)
{
    WineBridgeConnection *connection = wine_bridge_current_connection();
    if (!connection || !connection->thread_id)
        return;
    uint32_t exit_code;
    RuntimeStatus status = carafe_wine_wait_at_checkpoint(connection, &exit_code);
    if (status == RUNTIME_STATUS_PERMISSION_DENIED)
        NtTerminateThread(NtCurrentThread(), (NTSTATUS)exit_code);
}

static void capture_wow64_host_stop(void *frame)
{
    extern NTSTATUS carafe_wine_pack_arm64_context(void *record, const CONTEXT *context);
    WireStoppedContext *stopped = frame;
    CONTEXT context = {0};
    if (!horizon_capture_context(&context) && !carafe_wine_pack_arm64_context(stopped->records, &context))
        stopped->count = 1;
}

RuntimeStatus carafe_wine_wait_at_checkpoint(WineBridgeConnection *connection, uint32_t *exit_code)
{
    extern USHORT carafe_runtime_image_machine(void);
    WireThreadContext context;
    WireStoppedContext stopped = {.records = &context};
    if (carafe_runtime_image_machine() != IMAGE_FILE_MACHINE_I386)
        return processes_guest_thread_wait_until_runnable(connection->runtime, connection->thread_id, exit_code);
    return processes_guest_thread_wait_with_context(connection->runtime, connection->thread_id, &stopped,
                                                     capture_wow64_host_stop, exit_code);
}

static bool memory_has_permission(uintptr_t address, size_t size, uint32_t permission)
{
    MemoryInfo region;
    u32 pages;
    return address && R_SUCCEEDED(svcQueryMemory(&region, &pages, address)) && region.addr <= address &&
        address - region.addr <= region.size && size <= region.size - (address - region.addr) &&
        (region.perm & permission) == permission;
}

WineBridgeNtStatus carafe_wine_transfer_stopped_i386(const GuestThreadEnvironment *environment, void *context,
                                                     uint32_t flags, bool wire, bool set)
{
    extern NTSTATUS carafe_wine_transfer_i386_context(WOW64_CPURESERVED *cpu, void *context, ULONG flags,
                                                      BOOL wire, BOOL set);
    uintptr_t cpu_address = environment->wow64_cpu_reserved;
    if (!cpu_address) {
        uintptr_t teb_address = environment->native_teb;
        if (teb_address % _Alignof(TEB) || !memory_has_permission(teb_address, sizeof(TEB), Perm_R))
            return STATUS_INVALID_PARAMETER;
        const TEB *teb = (const TEB *)teb_address;
        cpu_address = (uintptr_t)teb->TlsSlots[WOW64_TLS_CPURESERVED];
    }
    const size_t context_alignment = _Alignof(I386_CONTEXT);
    const size_t area_size = sizeof(WOW64_CPURESERVED) + context_alignment - 1 + sizeof(I386_CONTEXT);
    if (cpu_address % _Alignof(WOW64_CPURESERVED) ||
        !memory_has_permission(cpu_address, area_size, set ? Perm_Rw : Perm_R))
        return STATUS_INVALID_PARAMETER;
    return (WineBridgeNtStatus)carafe_wine_transfer_i386_context((WOW64_CPURESERVED *)cpu_address,
                                                                context, flags, wire, set);
}

unsigned long long horizon_interrupt_time(void)
{
    return armTicksToNs(armGetSystemTick()) / HORIZON_NANOSECONDS_PER_INTERRUPT_TICK;
}

BOOL horizon_get_stack_region(void **start, void **limit)
{
    u64 address, size;
    if (!query_kernel_region(InfoType_StackRegionAddress, InfoType_StackRegionSize, &address, &size))
        return FALSE;
    *start = (void *)(uintptr_t)address;
    *limit = (void *)(uintptr_t)(address + size);
    return TRUE;
}

static bool current_native_stack(uintptr_t *start, size_t *size)
{
    Thread *thread = threadGetSelf();
    if (!thread || !thread->stack_mirror || !thread->stack_sz ||
        thread->stack_sz > UINTPTR_MAX - (uintptr_t)thread->stack_mirror)
        return false;
    *start = (uintptr_t)thread->stack_mirror;
    *size = thread->stack_sz;
    return true;
}

BOOL horizon_is_native_stack_range(const void *address, size_t size)
{
    uintptr_t base;
    size_t stack_size;
    if (!current_native_stack(&base, &stack_size) || (uintptr_t)address < base)
        return FALSE;
    const uintptr_t offset = (uintptr_t)address - base;
    return offset < stack_size && size <= stack_size - offset;
}

void horizon_bind_native_stack(TEB *teb)
{
    uintptr_t base;
    size_t size;
    if (!teb || !current_native_stack(&base, &size))
        return;
    const uintptr_t current = (uintptr_t)&base;
    if (current < base || current - base >= size)
        return;
    teb->Tib.StackLimit = (void *)base;
    teb->Tib.StackBase = (void *)(base + size);
}

_Static_assert(offsetof(CONTEXT, ContextFlags) == 0x00, "Wine ARM64 context flags offset");
_Static_assert(offsetof(CONTEXT, Cpsr) == 0x04, "Wine ARM64 context CPSR offset");
_Static_assert(offsetof(CONTEXT, X) == 0x08, "Wine ARM64 context GPR offset");
_Static_assert(offsetof(CONTEXT, Fp) == 0xf0, "Wine ARM64 context FP offset");
_Static_assert(offsetof(CONTEXT, Lr) == 0xf8, "Wine ARM64 context LR offset");
_Static_assert(offsetof(CONTEXT, Sp) == 0x100, "Wine ARM64 context SP offset");
_Static_assert(offsetof(CONTEXT, Pc) == 0x108, "Wine ARM64 context PC offset");
_Static_assert(offsetof(CONTEXT, V) == 0x110, "Wine ARM64 context SIMD offset");
_Static_assert(offsetof(CONTEXT, Fpcr) == 0x310, "Wine ARM64 context FPCR offset");
_Static_assert(offsetof(CONTEXT, Fpsr) == 0x314, "Wine ARM64 context FPSR offset");
_Static_assert(CONTEXT_ARM64_FULL == 0x400007, "Wine ARM64 full context flags");

#define HORIZON_LOW_GPR_PAIRS(pair) \
    pair(x0, x1, 0x08) pair(x2, x3, 0x18) pair(x4, x5, 0x28) pair(x6, x7, 0x38) \
    pair(x8, x9, 0x48) pair(x10, x11, 0x58) pair(x12, x13, 0x68) pair(x14, x15, 0x78)
#define HORIZON_HIGH_GPR_PAIRS(pair) \
    pair(x20, x21, 0xa8) pair(x22, x23, 0xb8) pair(x24, x25, 0xc8) pair(x26, x27, 0xd8) pair(x28, x29, 0xe8)
#define HORIZON_SIMD_PAIRS(pair) \
    pair(q0, q1, 0x110) pair(q2, q3, 0x130) pair(q4, q5, 0x150) pair(q6, q7, 0x170) \
    pair(q8, q9, 0x190) pair(q10, q11, 0x1b0) pair(q12, q13, 0x1d0) pair(q14, q15, 0x1f0) \
    pair(q16, q17, 0x210) pair(q18, q19, 0x230) pair(q20, q21, 0x250) pair(q22, q23, 0x270) \
    pair(q24, q25, 0x290) pair(q26, q27, 0x2b0) pair(q28, q29, 0x2d0) pair(q30, q31, 0x2f0)
#define HORIZON_SAVE_PAIR(first, second, offset) "stp " #first ", " #second ", [x0, #" #offset "]\n"
#define HORIZON_LOAD_PAIR(first, second, offset) "ldp " #first ", " #second ", [x16, #" #offset "]\n"

__asm__(".pushsection .text.horizon_capture_context,\"ax\",%progbits\n"
        ".p2align 2\n"
        ".global horizon_capture_context\n"
        ".type horizon_capture_context, %function\n"
        "horizon_capture_context:\n"
        HORIZON_LOW_GPR_PAIRS(HORIZON_SAVE_PAIR)
        HORIZON_SAVE_PAIR(x16, x17, 0x88)
        HORIZON_SAVE_PAIR(x18, x19, 0x98)
        HORIZON_HIGH_GPR_PAIRS(HORIZON_SAVE_PAIR)
        HORIZON_SIMD_PAIRS(HORIZON_SAVE_PAIR)
        "str x30, [x0, #0xf8]\n"
        "mov x1, sp\n"
        "str x1, [x0, #0x100]\n"
        "adr x1, 1f\n"
        "str x1, [x0, #0x108]\n"
        "mrs x1, nzcv\n"
        "str w1, [x0, #0x04]\n"
        "mrs x1, fpcr\n"
        "str w1, [x0, #0x310]\n"
        "mrs x1, fpsr\n"
        "str w1, [x0, #0x314]\n"
        "mov x1, #1\n"
        "str x1, [x0, #0x08]\n"
        "mov w1, #7\n"
        "movk w1, #0x40, lsl #16\n"
        "str w1, [x0]\n"
        "mov w0, #0\n"
        "ret\n"
        "1: mov w0, #1\n"
        "ret\n"
        ".size horizon_capture_context, .-horizon_capture_context\n"
        ".popsection\n");

static _Noreturn void restore_arm64_context(const CONTEXT *context, uintptr_t thread_pointer)
{
    __asm__ volatile(
        "mov x16, %0\n"
        "mov x18, %1\n"
        HORIZON_SIMD_PAIRS(HORIZON_LOAD_PAIR)
        "ldr w17, [x16, #0x310]\n"
        "msr fpcr, x17\n"
        "ldr w17, [x16, #0x314]\n"
        "msr fpsr, x17\n"
        "ldr w17, [x16, #0x04]\n"
        "msr nzcv, x17\n"
        "ldr x30, [x16, #0xf8]\n"
        "ldr x17, [x16, #0x100]\n"
        "mov sp, x17\n"
        HORIZON_LOW_GPR_PAIRS(HORIZON_LOAD_PAIR)
        "ldr x19, [x16, #0xa0]\n"
        HORIZON_HIGH_GPR_PAIRS(HORIZON_LOAD_PAIR)
        "ldr x17, [x16, #0x108]\n"
        "ldr x16, [x16, #0x88]\n"
        "br x17\n"
        : : "r"(context), "r"(thread_pointer) : "memory", "x16", "x17", "x18");
    __builtin_unreachable();
}

void horizon_continue_context(const CONTEXT *context)
{
    const bool restores_thread_pointer = (context->ContextFlags & (CONTEXT_ARM64_X18 & ~CONTEXT_ARM64)) != 0;
    const uintptr_t thread_pointer = restores_thread_pointer ? (uintptr_t)context->X18 : (uintptr_t)NtCurrentTeb();
    if (&wine_nx_fex_active && wine_nx_fex_active && wine_nx_fex_continue_context) {
        CONTEXT resume = *context;
        resume.X18 = thread_pointer;
        wine_nx_fex_continue_context(&resume);
    }
    restore_arm64_context(context, thread_pointer);
}

ULONG_PTR horizon_get_system_affinity_mask(void)
{
    unsigned int mask = atomic_load_explicit(&cached_core_mask, memory_order_relaxed);
    if (!mask) {
        u64 allowed;
        if (R_SUCCEEDED(svcGetInfo(&allowed, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)))
            mask = (unsigned int)allowed & HORIZON_WINDOWS_CORE_MASK;
        if (!mask)
            mask = HORIZON_WINDOWS_CORE_MASK;
        atomic_store_explicit(&cached_core_mask, mask, memory_order_relaxed);
    }
    return mask;
}

unsigned int horizon_get_processor_count(void)
{
    return (unsigned int)__builtin_popcount((unsigned int)horizon_get_system_affinity_mask());
}

static unsigned int select_automatic_core(unsigned int mask)
{
    unsigned int index = atomic_fetch_add_explicit(&next_core_index, 1, memory_order_relaxed) %
                         (unsigned int)__builtin_popcount(mask);
    while (index--)
        mask &= mask - 1;
    return mask & -mask;
}

void horizon_pin_current_thread(ULONG_PTR requested_mask)
{
    const unsigned int system_mask = (unsigned int)horizon_get_system_affinity_mask();
    const unsigned int requested_cores = (unsigned int)(requested_mask & system_mask);
#if CARAFE_ENABLE_ORCHESTRATOR
    if (requested_cores) {
        RuntimeStatus status = wine_bridge_set_fixed_thread_affinity(requested_cores);
        if (status != RUNTIME_STATUS_NOT_FOUND) {
            if (status != RUNTIME_STATUS_OK)
                horizon_trace("[AFFINITY] set explicit thread mask %#x failed: %s", requested_cores,
                              runtime_status_to_string(status));
            return;
        }
    }
#endif
    const unsigned int mask = requested_cores ? requested_cores : select_automatic_core(system_mask);
    const int preferred = __builtin_ctz(mask);
    Result result = svcSetThreadCoreMask(CUR_THREAD_HANDLE, preferred, mask);
    if (R_FAILED(result)) {
        horizon_trace("[AFFINITY] set thread mask %#x on core %d failed: %#x", mask, preferred, result);
        return;
    }
    if (requested_cores && wine_nx_thread_affinity_fixed)
        wine_nx_thread_affinity_fixed();
}

unsigned int horizon_query_process_affinity(unsigned int handle, ULONG_PTR *mask)
{
    if (!mask)
        return STATUS_ACCESS_VIOLATION;
    if (handle != UINT32_MAX) {
        RuntimeContext *runtime = wine_bridge_active_runtime();
        if (!runtime)
            return STATUS_INVALID_HANDLE;
        const uint32_t caller_id = processes_guest_process_id(wine_bridge_current_process());
        GuestProcessRecord record;
        RuntimeStatus status = processes_guest_process_query(runtime, caller_id, handle, &record);
        if (status != RUNTIME_STATUS_OK)
            return wine_bridge_runtime_to_ntstatus(status);
    }
    *mask = horizon_get_system_affinity_mask();
    return STATUS_SUCCESS;
}

static struct horizon_lifecycle_counters snapshot_lifecycle(void)
{
    return (struct horizon_lifecycle_counters){
        .connections = __atomic_load_n(&horizon_lifecycle.connections, __ATOMIC_ACQUIRE),
        .thread_objects = __atomic_load_n(&horizon_lifecycle.thread_objects, __ATOMIC_ACQUIRE),
        .pipes = __atomic_load_n(&horizon_lifecycle.pipes, __ATOMIC_ACQUIRE),
        .tebs = __atomic_load_n(&horizon_lifecycle.tebs, __ATOMIC_ACQUIRE),
        .worker_pthreads = __atomic_load_n(&horizon_lifecycle.worker_pthreads, __ATOMIC_ACQUIRE),
        .thread_exits = __atomic_load_n(&horizon_lifecycle.thread_exits, __ATOMIC_ACQUIRE)
    };
}

void horizon_lifecycle_baseline(void)
{
    mutexLock(&lifecycle_lock);
    const bool report = !lifecycle_baseline_taken;
    if (report) {
        lifecycle_baseline = snapshot_lifecycle();
        lifecycle_baseline_taken = true;
    }
    mutexUnlock(&lifecycle_lock);
    if (report)
        horizon_lifecycle_report("baseline", 0, 0);
}

void horizon_lifecycle_report(const char *tag, unsigned int tid, int code)
{
    const struct horizon_lifecycle_counters current = snapshot_lifecycle();
    horizon_trace("[LIFECYCLE] %s tid=%u code=%08x objects=%d connections=%d pipes=%d tebs=%d pthreads=%d exits=%d",
                  tag ? tag : "", tid, (unsigned int)code, (int)current.thread_objects, (int)current.connections,
                  (int)current.pipes, (int)current.tebs, (int)current.worker_pthreads, (int)current.thread_exits);
    if (!tag || strcmp(tag, "final"))
        return;

    mutexLock(&lifecycle_lock);
    const struct horizon_lifecycle_counters baseline = lifecycle_baseline;
    const bool report = lifecycle_baseline_taken;
    mutexUnlock(&lifecycle_lock);
    if (report)
        horizon_trace("[LIFECYCLE] final deltas objects=%lld connections=%lld pipes=%lld tebs=%lld pthreads=%lld exits=%lld",
                      (long long)current.thread_objects - baseline.thread_objects,
                      (long long)current.connections - baseline.connections, (long long)current.pipes - baseline.pipes,
                      (long long)current.tebs - baseline.tebs, (long long)current.worker_pthreads - baseline.worker_pthreads,
                      (long long)current.thread_exits - baseline.thread_exits);
}
