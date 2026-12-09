#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include "display_settings_abi.h"
#include "lock_wait_abi.h"
#include "thread_creation_abi.h"
#if CARAFE_ENABLE_ORCHESTRATOR
#include "orchestrator.h"
#endif
#include "../frontend_settings.h"
#include <string.h>
#include <switch/arm/thread_context.h>
#include <switch/kernel/svc.h>
#include <switch/result.h>
#include "file_system.h"
#include "logging.h"
#include "memory.h"

#include "frontend_abi_internal.h"

extern unixlib_handle_t __wine_unixlib_handle;
extern unixlib_handle_t wine_nx_get_ntdll_unixlib_handle(void);
extern void wine_nx_init_paths(void);
extern void __wine_syscall_dispatcher(void);
extern NTSTATUS WINAPI wine_nx_pe_unix_call_dispatcher(unixlib_handle_t handle, unsigned int code, void *arguments);
extern int carafe_wine_start_user_shared_data_clock(void);
extern int carafe_wine_stop_user_shared_data_clock(void);
extern NTSTATUS wine_nx_virtual_alloc_first_teb(void);
extern NTSTATUS wine_nx_loader_bootstrap(const UNICODE_STRING *name);
extern NTSTATUS wine_nx_loader_fixup_main_imports(void);
extern NTSTATUS wine_nx_loader_attach_main(void);
extern void wine_nx_set_active_pe_teb(TEB *teb);
extern void wine_nx_start_arm64ec_thread(PRTL_THREAD_START_ROUTINE entry, void *argument, BOOL suspend, TEB *teb)
    __attribute__((noreturn));
extern int wine_nx_fex_exception_attach(void);
extern void wine_nx_fex_exception_detach(void);
extern void wine_nx_fex_continue_context(const CONTEXT *context) __attribute__((noreturn));
extern NTSTATUS wine_nx_set_fex_code_range(void *base, SIZE_T size, BOOL enable);
extern NTSTATUS wine_nx_fex_protect_code(void *base, BOOL enable);
extern void horizon_pin_current_thread(ULONG_PTR requested_mask);
extern int horizon_mprotect(void *base, size_t size, int protection);
extern void carafe_runtime_tracef(const char *format, ...);
extern int wine_nx_runtime_verbose;
extern void wine_bridge_present_loading(RuntimeContext *runtime, bool start);
extern void wine_bridge_set_window_output(const CarafeConfig *config);
extern void wine_frontend_open_child_launches(void);
extern void wine_frontend_drain_children(uint32_t exit_code);
extern __thread int horizon_suspend_pending;
extern void *wine_nx_syscall_dispatcher_ptr;
extern NTSTATUS (WINAPI *wine_nx_unix_call_dispatcher_ptr)(unixlib_handle_t, unsigned int, void *);

static _Thread_local GuestMachine bootstrap_machine;
static _Thread_local uint32_t startup_failure_code;
enum { ARM64_STACK_ALIGNMENT = 16, MAIN_THREAD_PROGRAM_PRIORITY = 0x3b };

int wine_nx_fex_active;

static RuntimeStatus connect_root(RuntimeContext *runtime, GuestMachine machine, const UNICODE_STRING *name,
                                  GuestObjectHandle *process, GuestObjectHandle *thread,
                                  WineBridgeConnection **connection)
{
    GuestProcessCreateInfo creation = {.image_machine = machine, .access = GUEST_PROCESS_QUERY_LIMITED_ACCESS,
                                       .image_name = name->Buffer, .image_name_bytes = name->Length};
    RuntimeStatus status = processes_guest_process_create(runtime, 0, &creation, process);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GuestProcess *guest;
    ServerObject *reference;
    status = processes_guest_process_reference(runtime, process->id, process->handle, &guest, &reference);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = wine_frontend_bind_root_registry(runtime, guest);
    if (status == RUNTIME_STATUS_OK)
        status = wine_frontend_bind_guest_io(runtime, guest);
    server_object_release(reference);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GuestThreadCreateInfo initial_thread = {.access = GUEST_THREAD_QUERY_LIMITED_ACCESS};
    status = processes_guest_thread_create(runtime, process->id, process->id, &initial_thread, thread);
    if (status == RUNTIME_STATUS_OK)
        status = wine_bridge_connect(runtime, process->id, process->handle, thread->id, connection);
    if (status == RUNTIME_STATUS_OK)
        status = wine_bridge_bind_current_connection(*connection);
    return status;
}

static NTSTATUS map_guest_image(const char *path, const UNICODE_STRING *name, GuestMachine machine)
{
    HANDLE section;
    NTSTATUS status = wine_frontend_open_image_section(path, name, &section);
    if (status != STATUS_SUCCESS)
        return status;
    if (machine == GUEST_MACHINE_X86)
        hold_thread_local_pages();
    status = virtual_map_main_module(section, machine);
    carafe_runtime_tracef("[BOOT] mapped main image %p: %08x", main_module, (unsigned int)status);
    NTSTATUS closed = NtClose(section);
    carafe_runtime_tracef("[BOOT] closed main image section: %08x", (unsigned int)closed);
    return status == STATUS_SUCCESS || status == STATUS_IMAGE_NOT_AT_BASE ? closed : status;
}

RuntimeStatus wine_frontend_report_startup_status(const char *step, NTSTATUS status)
{
    startup_failure_code = (uint32_t)status;
    carafe_runtime_tracef("[BOOT] %s: %08x", step, (unsigned int)status);
    return status == STATUS_SUCCESS ? RUNTIME_STATUS_OK :
           status == STATUS_NO_MEMORY ? RUNTIME_STATUS_OUT_OF_MEMORY :
           (status == STATUS_NOT_IMPLEMENTED || status == STATUS_IMAGE_MACHINE_TYPE_MISMATCH) ?
               RUNTIME_STATUS_NOT_SUPPORTED : RUNTIME_STATUS_IO_ERROR;
}

static RuntimeStatus identify_fex_guest(void *bridge, GuestProcess *process, TranslationGuest *out_guest)
{
    (void)bridge;
    if (!process)
        return RUNTIME_STATUS_NOT_FOUND;
    GuestExecutionMode mode = processes_guest_execution_mode(process);
    if (mode == GUEST_EXECUTION_NATIVE_ARM64)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    *out_guest = (TranslationGuest){.process = process, .pid = processes_guest_process_id(process),
        .machine = mode == GUEST_EXECUTION_WOW64_X86 ? TRANSLATION_MACHINE_WOW64 : TRANSLATION_MACHINE_ARM64EC};
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus identify_current_fex_guest(void *bridge, TranslationGuest *out_guest)
{
    RuntimeStatus status = identify_fex_guest(bridge, wine_bridge_current_process(), out_guest);
    if (status == RUNTIME_STATUS_OK && bootstrap_machine == GUEST_MACHINE_X86)
        out_guest->machine = TRANSLATION_MACHINE_WOW64;
    return status;
}

static bool is_fex_root_guest(void *bridge, const GuestProcess *process)
{
    (void)bridge;
    return process && !processes_guest_memory_pid(process);
}

static RuntimeStatus attach_fex_thread(void *bridge)
{
    (void)bridge;
    int error = wine_nx_fex_exception_attach();
    return !error ? RUNTIME_STATUS_OK : error == ENOMEM ? RUNTIME_STATUS_OUT_OF_MEMORY : RUNTIME_STATUS_IO_ERROR;
}

static RuntimeStatus enter_fex_guest(void *bridge, const TranslationGuest *guest, uintptr_t entry)
{
    (void)bridge;
    struct thread_data *thread = get_thread_data();
    TEB *teb = thread->teb;
    WineChildLaunch *active_child = wine_frontend_active_child();
    if (guest->machine == TRANSLATION_MACHINE_ARM64EC && active_child) {
        CONTEXT context = {.ContextFlags = CONTEXT_ARM64_FULL | CONTEXT_ARM64_X18,
            .X0 = entry, .X1 = (uintptr_t)teb->Peb, .X18 = (uintptr_t)teb,
            .Sp = (uintptr_t)teb->Tib.StackBase & ~(uintptr_t)(ARM64_STACK_ALIGNMENT - 1),
            .Pc = (uintptr_t)active_child->native_thread_start};
        CONTEXT *saved = (CONTEXT *)context.Sp - 1;
        *saved = context;
        context.Sp = (uintptr_t)saved;
        context.X0 = (uintptr_t)saved;
        context.Pc = (uintptr_t)active_child->native_loader;
        wine_nx_fex_continue_context(&context);
    }
    if (guest->machine == TRANSLATION_MACHINE_ARM64EC)
        wine_nx_start_arm64ec_thread((PRTL_THREAD_START_ROUTINE)entry, teb->Peb, thread->suspend, teb);

    if (active_child) {
        NTSTATUS status = wine_frontend_notify_wow64_bootstrap_images(active_child);
        if (status)
            return wine_frontend_report_startup_status("register WoW64 executable views", status);
    }
    NTSTATUS status = wine_frontend_enter_x86_thread(thread->suspend, teb);
    carafe_runtime_tracef("[WOW64] entry returned: %08x", (unsigned int)status);
    return RUNTIME_STATUS_IO_ERROR;
}

static RuntimeStatus update_fex_code_range(void *bridge, const TranslationGuest *guest,
                                          uintptr_t address, size_t size, uint32_t enable)
{
    (void)bridge;
    if (guest->machine != TRANSLATION_MACHINE_ARM64EC)
        return RUNTIME_STATUS_OK;
    const GuestMachine previous_machine = bootstrap_machine;
    bootstrap_machine = GUEST_MACHINE_X64;
    NTSTATUS status = wine_nx_set_fex_code_range((void *)address, size, enable);
    bootstrap_machine = previous_machine;
    return status == STATUS_SUCCESS ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
}

int horizon_protect_fex_page(void *base, BOOL enable)
{
    return horizon_mprotect(base, MEMORY_PAGE_SIZE, enable ? PROT_READ : PROT_READ | PROT_WRITE);
}

static RuntimeStatus protect_fex_code(void *bridge, const TranslationGuest *guest,
                                      uintptr_t address, uint32_t enable)
{
    (void)bridge;
    (void)guest;
    NTSTATUS status = wine_nx_fex_protect_code((void *)address, enable);
    if (status == STATUS_NOT_SUPPORTED)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    return status == STATUS_SUCCESS ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
}

enum {
    FEX_EXCEPTION_MARKER = 0xfec0,
    ARM_EXCEPTION_CLASS_SHIFT = 26,
    ARM_EXCEPTION_ISS_MASK = 0xffff,
    ARM_EXCEPTION_DATA_FAULT_MASK = 0x3f,
    ARM_EXCEPTION_ALIGNMENT_FAULT = 0x21,
    ARM_EXCEPTION_WRITE = 0x40,
    ARM_EXCEPTION_USER_INSTRUCTION_ABORT = 0x20,
    ARM_EXCEPTION_KERNEL_INSTRUCTION_ABORT = 0x21,
    ARM_EXCEPTION_PC_ALIGNMENT = 0x22,
    ARM_EXCEPTION_USER_DATA_ABORT = 0x24,
    ARM_EXCEPTION_KERNEL_DATA_ABORT = 0x25,
    ARM_EXCEPTION_SP_ALIGNMENT = 0x26,
    ARM_EXCEPTION_BREAKPOINT = 0x3c,
    ARM64EC_SUSPEND_BREAKPOINT = 0xcafe
};

_Static_assert(offsetof(ThreadExceptionDump, cpu_gprs) == 16 &&
               offsetof(ThreadExceptionDump, fpu_gprs) == 288 &&
               offsetof(ThreadExceptionDump, esr) == 812 &&
               offsetof(ThreadExceptionDump, far) == 816, "FEX exception capture layout");
_Static_assert(offsetof(CONTEXT, X) == 8 && offsetof(CONTEXT, V) == 272 && offsetof(CONTEXT, Fpcr) == 784,
               "FEX exception restore layout");

static EXCEPTION_RECORD describe_fex_exception(const ThreadExceptionDump *dump)
{
    EXCEPTION_RECORD record = {.ExceptionAddress = (void *)dump->pc.x};
    unsigned int exception_class = dump->esr >> ARM_EXCEPTION_CLASS_SHIFT;
    switch (exception_class) {
    case ARM_EXCEPTION_USER_INSTRUCTION_ABORT:
    case ARM_EXCEPTION_KERNEL_INSTRUCTION_ABORT:
        record.ExceptionInformation[0] = EXCEPTION_EXECUTE_FAULT;
        break;
    case ARM_EXCEPTION_USER_DATA_ABORT:
    case ARM_EXCEPTION_KERNEL_DATA_ABORT:
        if ((dump->esr & ARM_EXCEPTION_DATA_FAULT_MASK) == ARM_EXCEPTION_ALIGNMENT_FAULT) {
            record.ExceptionCode = STATUS_DATATYPE_MISALIGNMENT;
            return record;
        }
        record.ExceptionInformation[0] = dump->esr & ARM_EXCEPTION_WRITE ? EXCEPTION_WRITE_FAULT : EXCEPTION_READ_FAULT;
        break;
    case ARM_EXCEPTION_PC_ALIGNMENT:
    case ARM_EXCEPTION_SP_ALIGNMENT:
        record.ExceptionCode = STATUS_DATATYPE_MISALIGNMENT;
        return record;
    case ARM_EXCEPTION_BREAKPOINT:
        if ((dump->esr & ARM_EXCEPTION_ISS_MASK) == ARM64EC_SUSPEND_BREAKPOINT &&
            carafe_runtime_image_machine() == GUEST_MACHINE_X64) {
            horizon_suspend_pending = 1;
            record.ExceptionCode = STATUS_ILLEGAL_INSTRUCTION;
        } else {
            record.ExceptionCode = STATUS_BREAKPOINT;
        }
        return record;
    default:
        record.ExceptionCode = STATUS_ILLEGAL_INSTRUCTION;
        return record;
    }
    record.ExceptionCode = STATUS_ACCESS_VIOLATION;
    record.NumberParameters = 2;
    record.ExceptionInformation[1] = dump->far.x;
    return record;
}

static CONTEXT convert_fex_exception_context(const ThreadExceptionDump *dump)
{
    const uint32_t *header = (const uint32_t *)dump;
    CONTEXT context = {.ContextFlags = CONTEXT_ARM64_FULL | CONTEXT_ARM64_X18,
        .Cpsr = dump->pstate, .Fp = dump->fp.x, .Lr = dump->lr.x, .Sp = dump->sp.x, .Pc = dump->pc.x,
        .Fpcr = header[1], .Fpsr = header[2]};
    for (size_t index = 0; index < ARRAY_SIZE(dump->cpu_gprs); ++index)
        context.X[index] = dump->cpu_gprs[index].x;
    memcpy(context.V, dump->fpu_gprs, sizeof(context.V));
    return context;
}

static RuntimeStatus handle_fex_exception(void *bridge, GuestProcess *guest, void *exception_context)
{
    (void)bridge;
    (void)guest;
    struct thread_data *thread = get_thread_data();
    if (!thread || !thread->teb)
        return RUNTIME_STATUS_NOT_SUPPORTED;

    const ThreadExceptionDump *dump = exception_context;
    EXCEPTION_RECORD record = describe_fex_exception(dump);
    if (record.ExceptionCode == (DWORD)STATUS_ACCESS_VIOLATION)
        record.ExceptionCode = virtual_handle_fault(thread, &record, (void *)dump->sp.x);
    CONTEXT context = convert_fex_exception_context(dump);
    if (record.ExceptionCode == STATUS_SUCCESS)
        wine_nx_fex_continue_context(&context);

    if (thread->jmp_buf &&
        !(record.NumberParameters == 3 && record.ExceptionInformation[2] == (ULONG_PTR)STATUS_EXECUTABLE_MEMORY_WRITE)) {
        context.X0 = (uintptr_t)thread->jmp_buf;
        context.X1 = 1;
        context.Pc = (uintptr_t)longjmp;
        thread->jmp_buf = NULL;
        wine_nx_fex_continue_context(&context);
    }
    return wine_frontend_report_startup_status("dispatch guest exception", call_user_exception_dispatcher(thread, &record, &context));
}

void __libnx_exception_handler(ThreadExceptionDump *dump)
{
    if (wine_nx_fex_active && ((const uint32_t *)dump)[3] == FEX_EXCEPTION_MARKER)
        wine_bridge_fex_exception(wine_bridge_active_runtime(), wine_bridge_current_process(), dump);
    wine_bridge_native_error_report(dump->esr, dump->pc.x);
}

static RuntimeStatus allocate_fex_engine_view(void *bridge, TranslationFexEngineView *view)
{
    (void)bridge;
    void *base = (void *)(uintptr_t)view->address;
    SIZE_T size = (SIZE_T)view->size;
    ULONG type = MEM_RESERVE | MEM_TOP_DOWN;
    if (view->commit)
        type |= MEM_COMMIT;
    uint64_t previous_context = 0;
    const bool shared_engine = carafe_runtime_image_machine() == GUEST_MACHINE_X86;
    if (shared_engine)
        previous_context = wine_frontend_switch_fex_memory_context(bridge, 0);
    NTSTATUS status;
    if (!base && view->wide) {
        MEM_ADDRESS_REQUIREMENTS bounds = {.LowestStartingAddress = (void *)(uintptr_t)MEMORY_WIDE_BASE};
        MEM_EXTENDED_PARAMETER placement = {.Type = MemExtendedParameterAddressRequirements, .Pointer = &bounds};
        status = NtAllocateVirtualMemoryEx(NtCurrentProcess(), &base, &size, type, PAGE_READWRITE, &placement, 1);
    } else {
        status = NtAllocateVirtualMemory(NtCurrentProcess(), &base, 0, &size, type, PAGE_READWRITE);
    }
    if (shared_engine)
        wine_frontend_switch_fex_memory_context(bridge, previous_context);
    if (status != STATUS_SUCCESS) {
        if (status == STATUS_CONFLICTING_ADDRESSES)
            return RUNTIME_STATUS_ALREADY_EXISTS;
        if (status == STATUS_INVALID_PARAMETER)
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        return wine_frontend_report_startup_status("allocate FEX engine view", status);
    }
    view->address = (uintptr_t)base;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus configure_fex(RuntimeContext *runtime)
{
    static const TranslationFexBridge operations = {
        .identify_guest = identify_fex_guest, .current_guest = identify_current_fex_guest,
        .switch_memory_context = wine_frontend_switch_fex_memory_context,
        .initialize_wow64_process = wine_frontend_initialize_shared_wow64, .enter = enter_fex_guest,
        .attach_thread = attach_fex_thread, .handle_exception = handle_fex_exception,
        .set_code_range = update_fex_code_range, .protect_code = protect_fex_code,
        .is_root_guest = is_fex_root_guest, .allocate_engine_view = allocate_fex_engine_view
    };
    RuntimeStatus status = wine_bridge_set_fex_callbacks(runtime, &operations, NULL);
    if (status == RUNTIME_STATUS_OK)
        status = attach_fex_thread(NULL);
    if (status == RUNTIME_STATUS_OK)
        wine_nx_fex_active = 1;
    return status;
}

#ifdef __SWITCH__
static u64 query_memory_info(InfoType type)
{
    u64 value;
    return R_SUCCEEDED(svcGetInfo(&value, type, CUR_PROCESS_HANDLE, 0)) ? value : 0;
}

static RuntimeStatus log_switch_memory_layout(RuntimeContext *runtime)
{
    const u64 bytes_per_megabyte = 1024 * 1024;
    const u64 aslr = query_memory_info(InfoType_AslrRegionAddress);
    const u64 heap = query_memory_info(InfoType_HeapRegionAddress);
    const u64 alias = query_memory_info(InfoType_AliasRegionAddress);
    const u64 stack = query_memory_info(InfoType_StackRegionAddress);
    const u64 total_memory = query_memory_info(InfoType_TotalMemorySize);
    const u64 used_memory = query_memory_info(InfoType_UsedMemorySize);

    carafe_runtime_tracef("[MEM] aslr=0x%llx..0x%llx heap=0x%llx..0x%llx alias=0x%llx..0x%llx stack=0x%llx..0x%llx",
        (unsigned long long)aslr, (unsigned long long)(aslr + query_memory_info(InfoType_AslrRegionSize)),
        (unsigned long long)heap, (unsigned long long)(heap + query_memory_info(InfoType_HeapRegionSize)),
        (unsigned long long)alias, (unsigned long long)(alias + query_memory_info(InfoType_AliasRegionSize)),
        (unsigned long long)stack, (unsigned long long)(stack + query_memory_info(InfoType_StackRegionSize)));
    carafe_runtime_tracef("[MEM] ram used=%lluMB/%lluMB",
        (unsigned long long)(used_memory / bytes_per_megabyte),
        (unsigned long long)(total_memory / bytes_per_megabyte));
    return logging_flush(runtime);
}
#endif

static RuntimeStatus launch_wine(const WineFrontendLaunch *launch, const char *path, UNICODE_STRING nt_name,
                                  GuestMachine machine, GuestExecutionMode mode)
{
    const GuestMachine wine_machine = mode == GUEST_EXECUTION_ARM64EC_X64 ? GUEST_MACHINE_X64 : machine;
    main_image_info.Machine = wine_machine;
    if (mode != GUEST_EXECUTION_NATIVE_ARM64) {
        RuntimeStatus configured = configure_fex(launch->runtime);
        if (configured != RUNTIME_STATUS_OK)
            return configured;
    }
    wine_nx_init_paths();
    __wine_unixlib_handle = wine_nx_get_ntdll_unixlib_handle();
    wine_nx_syscall_dispatcher_ptr = __wine_syscall_dispatcher;
    wine_nx_unix_call_dispatcher_ptr = wine_nx_pe_unix_call_dispatcher;
    RuntimeStatus status;
#ifdef __SWITCH__
    status = log_switch_memory_layout(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
#endif
    carafe_runtime_tracef("[BOOT] Wine virtual_init");
    status = logging_flush(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    virtual_init();
    carafe_runtime_tracef("[BOOT] Wine virtual_alloc_first_thread_data");
    status = logging_flush(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    struct thread_data *thread = virtual_alloc_first_thread_data();
    carafe_runtime_tracef("[BOOT] Wine server_init_process");
    status = logging_flush(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    server_init_process(thread);
    carafe_runtime_tracef("[BOOT] Wine init_environment");
    status = logging_flush(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    init_environment();
    carafe_runtime_tracef("[BOOT] Wine init_environment done");
    status = logging_flush(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    carafe_runtime_tracef("[BOOT] map main image");
    status = logging_flush(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    NTSTATUS nt_status = map_guest_image(path, &nt_name, machine);
    if (nt_status != STATUS_SUCCESS)
        return wine_frontend_report_startup_status("map main image", nt_status);
    carafe_runtime_tracef("[BOOT] map main image done");
    status = logging_flush(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    main_image_info.Machine = wine_machine;
    nt_status = wine_nx_virtual_alloc_first_teb();
    if (nt_status != STATUS_SUCCESS)
        return wine_frontend_report_startup_status("allocate initial TEB/PEB", nt_status);
    TEB *teb = thread->teb;
    carafe_runtime_tracef("[BOOT] initial TEB %p PEB %p", teb, teb->Peb);
    status = logging_flush(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    wine_nx_set_active_pe_teb(teb);
    init_cpu_info();
    status = wine_frontend_configure_peb(launch, teb, nt_name.Buffer + PE_NT_PREFIX_LENGTH);
    carafe_runtime_tracef("[BOOT] configure initial PEB: %s", runtime_status_to_string(status));
    if (status != RUNTIME_STATUS_OK)
        return status;
    get_teb_data(thread)->syscall_table = KeServiceDescriptorTable;
    int clock_error = carafe_wine_start_user_shared_data_clock();
    if (clock_error) {
        carafe_runtime_tracef("[BOOT] shared data clock start: %d", clock_error);
        return clock_error == ENOMEM || clock_error == EAGAIN ? RUNTIME_STATUS_OUT_OF_MEMORY : RUNTIME_STATUS_IO_ERROR;
    }
    carafe_runtime_tracef("[BOOT] prepare PE loader mode=%d", (int)mode);
    status = logging_flush(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (mode == GUEST_EXECUTION_WOW64_X86) {
        nt_status = wine_frontend_prepare_wow64(teb, &nt_name);
    } else if (mode == GUEST_EXECUTION_ARM64EC_X64) {
        nt_status = wine_frontend_prepare_arm64ec(teb);
    } else {
        nt_status = wine_nx_loader_bootstrap(&nt_name);
        if (NT_SUCCESS(nt_status))
            nt_status = wine_nx_loader_fixup_main_imports();
        if (NT_SUCCESS(nt_status))
            nt_status = wine_nx_loader_attach_main();
    }
    if (nt_status != STATUS_SUCCESS)
        return wine_frontend_report_startup_status("prepare PE loader", nt_status);
    carafe_runtime_tracef("[BOOT] prepare PE loader done");
    status = logging_flush(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = wine_frontend_publish_bootstrap(launch->runtime, teb, (uintptr_t)main_image_info.TransferAddress);
    if (status != RUNTIME_STATUS_OK)
        return status;
    carafe_runtime_tracef("[BOOT] bootstrap published entry=%p", main_image_info.TransferAddress);
    status = logging_flush(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (mode == GUEST_EXECUTION_WOW64_X86)
        wine_frontend_enable_wow64_thread_start();
    s32 priority = -1;
    Result priority_query = svcGetThreadPriority(&priority, CUR_THREAD_HANDLE);
    Result priority_result = svcSetThreadPriority(CUR_THREAD_HANDLE, MAIN_THREAD_PROGRAM_PRIORITY);
    carafe_runtime_tracef("[BOOT] main thread priority %d -> %d rc=%x (query=%x)",
                          (int)priority, (int)MAIN_THREAD_PROGRAM_PRIORITY,
                          (unsigned int)priority_result, (unsigned int)priority_query);
    horizon_pin_current_thread(0);
#if CARAFE_ENABLE_ORCHESTRATOR
    wine_bridge_track_lock_wait_thread(launch->runtime, wine_bridge_current_process(),
                                       HandleToULong(teb->ClientId.UniqueThread), true);
#endif
    SERVER_START_REQ(init_process_done)
    {
        req->teb = wine_server_client_ptr(teb);
        req->peb = wine_server_client_ptr(teb->Peb);
        nt_status = wine_server_call(req);
        thread->suspend = reply->suspend;
    }
    SERVER_END_REQ;
    if (nt_status != STATUS_SUCCESS)
        return wine_frontend_report_startup_status("complete initial process", nt_status);
    carafe_runtime_tracef("[BOOT] enter PE %p", main_image_info.TransferAddress);
    wine_bridge_set_guest_thread_wait_active(true);
    if (mode != GUEST_EXECUTION_NATIVE_ARM64)
        return wine_bridge_fex_enter(launch->runtime, wine_bridge_current_process(),
                                     (uintptr_t)main_image_info.TransferAddress);
    signal_start_thread(main_image_info.TransferAddress, teb->Peb, teb);
}

static RuntimeStatus run_guest(void *context, const WineFrontendLaunch *launch)
{
    (void)context;
    RuntimeStatus status = wine_frontend_apply_compatibility_environment(launch->config);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = wine_frontend_open_runtime_log(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    RuntimeStatus indexed = file_system_index_romfs();
    if (indexed != RUNTIME_STATUS_OK && indexed != RUNTIME_STATUS_NOT_FOUND)
        carafe_runtime_tracef("[BOOT] RomFS index unavailable: %s", runtime_status_to_string(indexed));
#if CARAFE_ENABLE_ORCHESTRATOR
    bool balance = true;
#if CARAFE_ENABLE_CONFIG
    const char *orchestrator_option = launch->config ? config_option(launch->config, "orchestrator") : NULL;
    balance = !orchestrator_option || strcmp(orchestrator_option, "0");
#endif
    RuntimeStatus schedule_status = orchestrator_start_launch(launch->runtime, balance);
    if (schedule_status != RUNTIME_STATUS_OK)
        carafe_runtime_tracef("[BOOT] orchestrator unavailable: %s", runtime_status_to_string(schedule_status));
#endif
    status = file_system_mount_title_save(true);
    if (status != RUNTIME_STATUS_OK) {
        carafe_runtime_tracef("[FAIL] cannot mount title save: %s", runtime_status_to_string(status));
        return status;
    }
    status = wine_bridge_display_settings_start(launch->runtime, launch->config);
    if (status != RUNTIME_STATUS_OK)
        return status;
    wine_bridge_set_window_output(launch->config);
#if CARAFE_ENABLE_CONFIG
    if (launch->config) {
        if (launch->config->graphics.lsfg)
            carafe_runtime_tracef("[DISPLAY] LSFG requested but no LSFG backend is linked");
        const char *large_pages = config_option(launch->config, "large-pages");
        if (large_pages && setenv("CARAFE_LARGE_GUEST_PAGES", large_pages, 1))
            return RUNTIME_STATUS_IO_ERROR;
    }
#endif
    wine_bridge_present_loading(launch->runtime, true);
    if (!launch->argc || !launch->argv[0][0]) {
        carafe_runtime_tracef("[BOOT] no guest executable in carafe.json or loader arguments");
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    char packaged[FILE_SYSTEM_PATH_CAPACITY];
    const char *path = wine_frontend_resolve_guest_path(launch->argv[0], packaged, sizeof(packaged));
    carafe_runtime_tracef("[BOOT] guest %s", path);
    GuestMachine machine;
    GuestExecutionMode mode;
    NTSTATUS image_status = wine_frontend_read_guest_machine(path, &machine, &mode);
    if (image_status != STATUS_SUCCESS)
        return wine_frontend_report_startup_status("read guest PE header", image_status);
    carafe_runtime_tracef("[BOOT] PE machine %04x", (unsigned int)machine);
    WCHAR name[FILE_SYSTEM_PATH_CAPACITY];
    if (!wine_frontend_guest_nt_path(path, name, ARRAY_SIZE(name)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    UNICODE_STRING nt_name;
    init_unicode_string(&nt_name, name);
    status = wine_frontend_prepare_wine_profile();
    if (status != RUNTIME_STATUS_OK)
        return status;
    GuestObjectHandle process = {0}, thread = {0};
    WineBridgeConnection *connection = NULL;
    wine_frontend_open_child_launches();
    status = connect_root(launch->runtime, machine, &nt_name, &process, &thread, &connection);
    if (status == RUNTIME_STATUS_OK) {
        wine_bridge_present_loading(launch->runtime, false);
        status = launch_wine(launch, path, nt_name, machine, mode);
        wine_bridge_set_guest_thread_wait_active(false);
    }
#if CARAFE_ENABLE_ORCHESTRATOR
    wine_bridge_untrack_lock_wait_thread();
#endif
    wine_frontend_drain_children(status == RUNTIME_STATUS_OK ? EXIT_SUCCESS : wine_bridge_runtime_to_ntstatus(status));
    int clock_error = carafe_wine_stop_user_shared_data_clock();
    if (clock_error) {
        carafe_runtime_tracef("[BOOT] shared data clock stop: %d", clock_error);
        if (status == RUNTIME_STATUS_OK)
            status = RUNTIME_STATUS_IO_ERROR;
    }
    if (wine_nx_fex_active) {
        wine_nx_fex_active = 0;
        wine_nx_fex_exception_detach();
    }
    wine_frontend_reset_wow64();
    if (connection) {
        RuntimeStatus disconnected = wine_bridge_disconnect(connection);
        if (status == RUNTIME_STATUS_OK)
            status = disconnected;
    }
    if (thread.id) {
        RuntimeStatus exited = processes_guest_thread_exit(launch->runtime, thread.id, EXIT_FAILURE);
        if (status == RUNTIME_STATUS_OK)
            status = exited;
    }
    if (process.id) {
        RuntimeStatus destroyed = processes_guest_process_destroy_failed(launch->runtime, process.id, EXIT_FAILURE);
        if (status == RUNTIME_STATUS_OK)
            status = destroyed;
    }
    if (status != RUNTIME_STATUS_OK)
        carafe_runtime_tracef("[BOOT] startup ended: %s", runtime_status_to_string(status));
    return status;
}

static RuntimeStatus run_frontend(void *context, const WineFrontendLaunch *launch)
{
#if CARAFE_ENABLE_CONFIG
    wine_nx_runtime_verbose = launch->config && launch->config->verbose;
#endif
    startup_failure_code = 0;
    if (wine_bridge_display_recover_launch(launch))
        return RUNTIME_STATUS_OK;
    RuntimeStatus recovery = wine_bridge_native_error_start();
    if (recovery != RUNTIME_STATUS_OK && recovery != RUNTIME_STATUS_NOT_SUPPORTED)
        carafe_runtime_tracef("[BOOT] native error recovery unavailable: %s", runtime_status_to_string(recovery));
    RuntimeStatus status = run_guest(context, launch);
    wine_bridge_native_error_stop();
    if (status != RUNTIME_STATUS_OK)
        wine_bridge_display_show_error(launch, status, startup_failure_code, wine_frontend_runtime_log_path());
    return status;
}

static void shutdown_frontend(void *context, const WineFrontendLaunch *launch)
{
    (void)context;
    wine_bridge_display_settings_stop(launch->runtime);
    wine_frontend_release_registry();
    file_system_release_romfs_index();
}

const WineFrontendOps *wine_bridge_linked_frontend(void)
{
    static const WineFrontendOps operations = {.run = run_frontend, .shutdown = shutdown_frontend};
    return &operations;
}


GuestMachine wine_frontend_bootstrap_machine(void)
{
    return bootstrap_machine;
}

void wine_frontend_set_bootstrap_machine(GuestMachine machine)
{
    bootstrap_machine = machine;
}
