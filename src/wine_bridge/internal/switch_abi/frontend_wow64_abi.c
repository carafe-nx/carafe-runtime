#include <stdlib.h>
#include <string.h>

#include "frontend_abi_internal.h"

extern void wine_nx_load_apiset_dll(void);
extern NTSTATUS wine_nx_prepare_arm64ec_ntdll(HMODULE module);
extern NTSTATUS wine_nx_init_wow64_peb(RTL_USER_PROCESS_PARAMETERS *parameters, void *module);
extern void wine_nx_virtual_bind_child(DWORD process_id, ULONG_PTR wow_limit);
extern ULONG_PTR wine_nx_virtual_current_wow_limit(void);
extern NTSTATUS wine_nx_virtual_alloc_shared_wow64_teb(struct thread_data *thread, DWORD process_id);
extern void *wine_nx_virtual_arm64ec_bitmap(void);
extern NTSTATUS wine_nx_prepare_arm64ec_child_ntdll(HMODULE module, void *bitmap, void **initialize,
                                                  void **start, void **exception_dispatcher);
extern NTSTATUS wine_nx_prepare_wow64_child_ntdll(HMODULE native, HMODULE module, ULONG *initialize, ULONG *start);
extern NTSTATUS wine_nx_prepare_wow64_native_ntdll_local(HMODULE native, HMODULE module);
extern NTSTATUS wine_nx_loader_prepare_wow64(HMODULE *native_ntdll, HMODULE *cpu_module, void **initialize_thread,
                                             void **initialize_process, BOOL fex);
extern NTSTATUS wine_nx_prepare_wow64_ntdll(HMODULE native_ntdll, HMODULE guest_ntdll);
extern NTSTATUS wine_nx_loader_bootstrap(const UNICODE_STRING *name);
extern void wine_nx_set_active_pe_teb(TEB *teb);
extern void *wine_nx_current_teb(void);
extern void (*wine_nx_wow64_thread_start)(PRTL_THREAD_START_ROUTINE entry, void *argument, BOOL suspend, TEB *teb);
extern int wine_nx_fex_exception_attach(void);
extern void horizon_trace(const char *format, ...);

enum {
    WOW64_CHILD_NTDLL_TLS_SLOT = WOW64_TLS_MAX_NUMBER - 2,
    WOW64_CHILD_LOADER_TLS_SLOT = WOW64_TLS_MAX_NUMBER - 1,
    WOW64_NATIVE_ARGUMENT_COUNT = 6,
    WOW64_STACK_ENTRY_SPACE = 16,
    WOW64_X86_CODE_SELECTOR = 0x23,
    WOW64_X86_DATA_SELECTOR = 0x2b,
    WOW64_X86_TEB_SELECTOR = 0x53,
    WOW64_X86_INITIAL_FLAGS = 0x202,
    WOW64_X87_CONTROL = 0x27f,
    WOW64_X87_EMPTY_TAG = 0xffff,
    WOW64_SSE_CONTROL = 0x1f80
};

static void *wow64_initialize_shared_process;
static void *wow64_initialize_thread;
static HMODULE wow64_native_ntdll;
static HMODULE wow64_cpu_module;
static PEB *wow64_loader_peb;
static struct thread_data *wow64_loader_thread;

static pthread_mutex_t wow64_loader_lock = PTHREAD_MUTEX_INITIALIZER;

static NTSTATUS install_arm64ec_cpu(void)
{
    static const char key_path[] = "\\Registry\\Machine\\Software\\Microsoft\\Wow64\\amd64";
    static const WCHAR library[] = {'l','i','b','a','r','m','6','4','e','c','f','e','x','.','d','l','l',0};
    WCHAR path[sizeof(key_path)];
    for (size_t index = 0; index < sizeof(key_path); ++index)
        path[index] = (unsigned char)key_path[index];
    for (size_t index = 1; index < sizeof(key_path); ++index) {
        if (path[index] && path[index] != '\\')
            continue;
        UNICODE_STRING name = {.Buffer = path, .Length = index * sizeof(WCHAR),
                               .MaximumLength = sizeof(path)};
        OBJECT_ATTRIBUTES attributes;
        InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
        HANDLE key;
        NTSTATUS status = NtCreateKey(&key, KEY_CREATE_SUB_KEY | KEY_SET_VALUE, &attributes,
                                      0, NULL, REG_OPTION_NON_VOLATILE, NULL);
        if (!NT_SUCCESS(status))
            return status;
        if (!path[index]) {
            UNICODE_STRING default_value = {0};
            status = NtSetValueKey(key, &default_value, 0, REG_SZ, library, sizeof(library));
        }
        NTSTATUS closed = NtClose(key);
        if (!NT_SUCCESS(status) || !NT_SUCCESS(closed))
            return NT_SUCCESS(status) ? closed : status;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS map_system_ntdll(const char *sd_path, ULONG_PTR limit, HMODULE *out_module, SIZE_T *out_size)
{
    char packaged[FILE_SYSTEM_PATH_CAPACITY];
    const char *path = wine_frontend_resolve_guest_path(sd_path, packaged, sizeof(packaged));
    WCHAR name[FILE_SYSTEM_PATH_CAPACITY];
    if (!wine_frontend_guest_nt_path(path, name, ARRAY_SIZE(name)))
        return STATUS_OBJECT_PATH_SYNTAX_BAD;
    UNICODE_STRING nt_name;
    init_unicode_string(&nt_name, name);
    NTSTATUS status = wine_frontend_map_image(path, &nt_name, limit, out_module, out_size);
    return status == STATUS_SUCCESS ? virtual_relocate_module(*out_module) : status;
}

NTSTATUS wine_frontend_prepare_arm64ec(TEB *teb)
{
    NTSTATUS status = install_arm64ec_cpu();
    if (status != STATUS_SUCCESS)
        return status;
    wine_nx_load_apiset_dll();
    HMODULE ntdll = NULL;
    SIZE_T size = 0;
    status = map_system_ntdll("sdmc:/switch/wine/drive_c/windows/system32/ntdll.dll", 0, &ntdll, &size);
    if (status != STATUS_SUCCESS)
        return status;
    status = wine_nx_prepare_arm64ec_ntdll(ntdll);
    if (status != STATUS_SUCCESS)
        return status;
    return init_thread_stack(teb, 0, main_image_info.MaximumStackSize, main_image_info.CommittedStackSize);
}

static NTSTATUS call_wow64_entry(void *entry, TEB *teb, const ULONG_PTR arguments[WOW64_NATIVE_ARGUMENT_COUNT])
{
    ULONG_PTR result;
    wine_nx_set_active_pe_teb(teb);
    __asm__ volatile(
        "mov x16, %[entry]\n\t"
        "mov x17, %[arguments]\n\t"
        "mov x20, x18\n\t"
        "mov x18, %[teb]\n\t"
        "ldp x0, x1, [x17]\n\t"
        "ldp x2, x3, [x17, #16]\n\t"
        "ldp x4, x5, [x17, #32]\n\t"
        "blr x16\n\t"
        "mov x18, x20\n\t"
        "mov %[result], x0\n\t"
        : [result] "=r"(result)
        : [entry] "r"(entry), [teb] "r"(teb), [arguments] "r"(arguments)
        : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12",
          "x13", "x14", "x15", "x16", "x17", "x20", "x30", "v0", "v1", "v2", "v3", "v4", "v5",
          "v6", "v7", "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18",
          "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31",
          "memory", "cc");
    return (NTSTATUS)result;
}

static NTSTATUS call_wow64_initializer(void *entry, TEB *teb)
{
    return call_wow64_entry(entry, teb, (const ULONG_PTR[WOW64_NATIVE_ARGUMENT_COUNT]){0});
}

static NTSTATUS initialize_x86_context(TEB *teb, uintptr_t entry, uintptr_t argument, ULONG start)
{
    WOW_TEB *guest_teb = get_wow_teb(teb);
    if (!guest_teb || !teb->TlsSlots[WOW64_TLS_CPURESERVED] || !start ||
        guest_teb->Tib.StackBase < WOW64_STACK_ENTRY_SPACE ||
        !entry || entry > UINT32_MAX || argument > UINT32_MAX)
        return STATUS_INVALID_PARAMETER;

    I386_CONTEXT *context = get_cpu_area(get_thread_data(), IMAGE_FILE_MACHINE_I386);
    if (!context)
        return STATUS_INVALID_PARAMETER;
    *context = (I386_CONTEXT){
        .ContextFlags = CONTEXT_I386_ALL,
        .Eax = (DWORD)entry,
        .Ebx = (DWORD)argument,
        .Esp = guest_teb->Tib.StackBase - WOW64_STACK_ENTRY_SPACE,
        .Eip = start,
        .SegCs = WOW64_X86_CODE_SELECTOR,
        .SegDs = WOW64_X86_DATA_SELECTOR,
        .SegEs = WOW64_X86_DATA_SELECTOR,
        .SegGs = WOW64_X86_DATA_SELECTOR,
        .SegSs = WOW64_X86_DATA_SELECTOR,
        .SegFs = WOW64_X86_TEB_SELECTOR,
        .EFlags = WOW64_X86_INITIAL_FLAGS,
        .FloatSave = {.ControlWord = WOW64_X87_CONTROL, .TagWord = WOW64_X87_EMPTY_TAG}
    };
    const XMM_SAVE_AREA32 extended = {.ControlWord = WOW64_X87_CONTROL, .MxCsr = WOW64_SSE_CONTROL};
    memcpy(context->ExtendedRegisters, &extended, sizeof(extended));
    return STATUS_SUCCESS;
}

NTSTATUS wine_frontend_enter_x86_thread(BOOL suspend, TEB *teb)
{
    if (suspend) {
        uint32_t exit_code = 0;
        RuntimeStatus runnable = processes_guest_thread_wait_until_runnable(wine_bridge_active_runtime(),
            HandleToULong(teb->ClientId.UniqueThread), &exit_code);
        if (runnable == RUNTIME_STATUS_PERMISSION_DENIED)
            return (NTSTATUS)exit_code;
        if (runnable != RUNTIME_STATUS_OK)
            return (NTSTATUS)wine_bridge_runtime_to_ntstatus(runnable);
    }
    horizon_trace("[WOW64] enter guest loader for tid=%u", HandleToULong(teb->ClientId.UniqueThread));
    call_wow64_initializer(wow64_initialize_thread, teb);
    return STATUS_UNSUCCESSFUL;
}

static void start_x86_thread(PRTL_THREAD_START_ROUTINE entry, void *argument, BOOL suspend, TEB *teb)
{
    ULONG start = pLdrSystemDllInitBlock ? pLdrSystemDllInitBlock->pRtlUserThreadStart : 0;
    WineChildLaunch *worker_child = wine_frontend_worker_child();
    if (worker_child) {
        start = worker_child->wow64_thread_start;
        teb->TlsSlots[WOW64_CHILD_NTDLL_TLS_SLOT] = (void *)worker_child->wow64_bootstrap_images[1].address;
        teb->TlsSlots[WOW64_CHILD_LOADER_TLS_SLOT] = ULongToPtr(worker_child->wow64_loader);
    }
    NTSTATUS status = initialize_x86_context(teb, (uintptr_t)entry, (uintptr_t)argument, start);
    if (status == STATUS_SUCCESS && wine_nx_fex_exception_attach())
        status = STATUS_NO_MEMORY;
    if (status == STATUS_SUCCESS)
        status = wine_frontend_enter_x86_thread(suspend, teb);
    horizon_trace("[WOW64] thread entry returned: %08x", (unsigned int)status);
    NtTerminateThread(GetCurrentThread(), status);
}

NTSTATUS wine_frontend_prepare_wow64(TEB *teb, const UNICODE_STRING *name)
{
    NTSTATUS status = wine_nx_init_wow64_peb(teb->Peb->ProcessParameters, main_module);
    horizon_trace("[WOW64] prepare guest PEB: %08x", (unsigned int)status);
    if (status != STATUS_SUCCESS)
        return status;
    wine_nx_load_apiset_dll();
    status = wine_nx_loader_bootstrap(name);
    if (status != STATUS_SUCCESS)
        return status;
    status = wine_nx_loader_prepare_wow64(&wow64_native_ntdll, &wow64_cpu_module, &wow64_initialize_thread,
                                          &wow64_initialize_shared_process, TRUE);
    if (status != STATUS_SUCCESS)
        return status;

    HMODULE guest_ntdll = NULL;
    SIZE_T size = 0;
    status = map_system_ntdll("sdmc:/switch/wine/drive_c/windows/syswow64/ntdll.dll",
                              WOW64_USER_ADDRESS_END, &guest_ntdll, &size);
    if (status != STATUS_SUCCESS)
        return status;
    if ((uintptr_t)guest_ntdll > UINT32_MAX || size > UINT64_C(0x100000000) - (uintptr_t)guest_ntdll)
        return STATUS_INVALID_ADDRESS;
    status = wine_nx_prepare_wow64_ntdll(wow64_native_ntdll, guest_ntdll);
    if (status != STATUS_SUCCESS)
        return status;
    status = init_thread_stack(teb, WOW64_USER_ADDRESS_END, main_image_info.MaximumStackSize,
                               main_image_info.CommittedStackSize);
    horizon_trace("[WOW64] initialize guest stacks: %08x", (unsigned int)status);
    if (status != STATUS_SUCCESS)
        return status;
    wow64_loader_peb = teb->Peb;
    return initialize_x86_context(teb, (uintptr_t)main_image_info.TransferAddress, (uintptr_t)wow_peb,
                                  pLdrSystemDllInitBlock->pRtlUserThreadStart);
}

RuntimeStatus wine_frontend_initialize_shared_wow64(void *bridge)
{
    (void)bridge;
    if (!wow64_initialize_shared_process)
        return RUNTIME_STATUS_NOT_FOUND;
    struct thread_data *previous_thread = get_thread_data();
    struct thread_data *loader_thread = wow64_loader_thread ? wow64_loader_thread : previous_thread;
    TEB *previous_teb = wine_nx_current_teb();
    if (loader_thread != previous_thread && pthread_setspecific(thread_data_key, loader_thread))
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    NTSTATUS status = call_wow64_initializer(wow64_initialize_shared_process, loader_thread->teb);
    if (loader_thread != previous_thread && pthread_setspecific(thread_data_key, previous_thread))
        abort();
    wine_nx_set_active_pe_teb(previous_teb);
    return wine_frontend_report_startup_status("initialize shared WoW64", status);
}

NTSTATUS wine_frontend_notify_wow64_bootstrap_images(WineChildLaunch *child)
{
    void *notify = RtlFindExportedRoutineByName(wow64_cpu_module, "BTCpuNotifyMapViewOfSection");
    if (!notify)
        return STATUS_PROCEDURE_NOT_FOUND;
    for (size_t index = 0; index < WOW64_BOOTSTRAP_IMAGE_COUNT; ++index) {
        MemoryView image = child->wow64_bootstrap_images[index];
        const ULONG_PTR arguments[WOW64_NATIVE_ARGUMENT_COUNT] = {0, image.address, 0, image.size, 0, PAGE_EXECUTE_READ};
        NTSTATUS status = call_wow64_entry(notify, child->thread->teb, arguments);
        if (status)
            return status;
        ++child->notified_wow64_images;
    }
    return STATUS_SUCCESS;
}

void wine_frontend_invalidate_wow64_bootstrap_images(WineChildLaunch *child)
{
    if (!child->notified_wow64_images)
        return;
    void *notify = RtlFindExportedRoutineByName(wow64_cpu_module, "BTCpuNotifyUnmapViewOfSection");
    if (!notify)
        return;
    TEB *previous_teb = wine_nx_current_teb();
    for (size_t index = 0; index < child->notified_wow64_images; ++index) {
        ULONG_PTR arguments[WOW64_NATIVE_ARGUMENT_COUNT] = {child->wow64_bootstrap_images[index].address};
        call_wow64_entry(notify, child->thread->teb, arguments);
        arguments[1] = TRUE;
        call_wow64_entry(notify, child->thread->teb, arguments);
    }
    wine_nx_set_active_pe_teb(previous_teb);
}

static NTSTATUS prepare_shared_wow64_loader(WineBridgeConnection *parent)
{
    if (wow64_loader_peb)
        return STATUS_SUCCESS;
    if (!parent->root_guest)
        return STATUS_NOT_SUPPORTED;

    struct thread_data *previous_thread = get_thread_data();
    TEB *previous_teb = previous_thread->teb;
    TEB *previous_active_teb = wine_nx_current_teb();
    ULONG_PTR previous_wow_limit = wine_nx_virtual_current_wow_limit();
    struct thread_data *bootstrap = virtual_alloc_thread_data();
    if (!bootstrap)
        return STATUS_NO_MEMORY;
    bootstrap->tid = parent->thread_id;
    wine_nx_virtual_bind_child(0, WOW64_USER_ADDRESS_END);
    wine_frontend_set_bootstrap_machine(GUEST_MACHINE_X86);
    NTSTATUS status = wine_nx_virtual_alloc_shared_wow64_teb(bootstrap, processes_guest_process_id(parent->process));
    if (!status && pthread_setspecific(thread_data_key, bootstrap))
        status = STATUS_NO_MEMORY;
    HMODULE native = NULL, guest = NULL, cpu_module = NULL;
    void *initialize_thread = NULL, *initialize_process = NULL;
    SIZE_T size = 0;
    TEB *teb = bootstrap->teb;
    if (!status) {
        RTL_USER_PROCESS_PARAMETERS *parameters;
        status = wine_frontend_clone_child_parameters(previous_teb->Peb->ProcessParameters, &parameters);
        if (!status) {
            teb->Peb->ProcessParameters = parameters;
            teb->Peb->ImageBaseAddress = previous_teb->Peb->ImageBaseAddress;
            get_teb_data(bootstrap)->syscall_table = KeServiceDescriptorTable;
            wine_nx_set_active_pe_teb(teb);
            status = wine_nx_loader_bootstrap(NULL);
        }
    }
    if (!status)
        status = wine_nx_loader_prepare_wow64(&native, &cpu_module, &initialize_thread, &initialize_process, TRUE);
    if (!status)
        status = map_system_ntdll("sdmc:/switch/wine/drive_c/windows/syswow64/ntdll.dll",
                                  WOW64_USER_ADDRESS_END, &guest, &size);
    if (!status)
        status = wine_nx_prepare_wow64_native_ntdll_local(native, guest);
    if (!status) {
        wow64_native_ntdll = native;
        wow64_cpu_module = cpu_module;
        wow64_initialize_thread = initialize_thread;
        wow64_initialize_shared_process = initialize_process;
        wow64_loader_peb = teb->Peb;
        wow64_loader_thread = bootstrap;
        wine_nx_wow64_thread_start = start_x86_thread;
    }
    if (pthread_setspecific(thread_data_key, previous_thread))
        abort();
    wine_frontend_set_bootstrap_machine(0);
    wine_nx_virtual_bind_child(0, previous_wow_limit);
    wine_nx_set_active_pe_teb(previous_active_teb);
    return status;
}

NTSTATUS wine_frontend_ensure_child_wow64(WineBridgeConnection *parent)
{
    if (pthread_mutex_lock(&wow64_loader_lock))
        return STATUS_UNSUCCESSFUL;
    NTSTATUS status = prepare_shared_wow64_loader(parent);
    if (pthread_mutex_unlock(&wow64_loader_lock))
        abort();
    return status;
}

NTSTATUS wine_frontend_prepare_child_ntdll(WineChildLaunch *child)
{
    TEB *teb = child->thread->teb;
    HMODULE ntdll = NULL;
    SIZE_T size = 0;
    if (child->mode == GUEST_EXECUTION_ARM64EC_X64) {
        NTSTATUS status = install_arm64ec_cpu();
        if (!status)
            status = map_system_ntdll("sdmc:/switch/wine/drive_c/windows/system32/ntdll.dll", 0, &ntdll, &size);
        teb->Peb->EcCodeBitMap = wine_nx_virtual_arm64ec_bitmap();
        if (!status)
            status = wine_nx_prepare_arm64ec_child_ntdll(ntdll, teb->Peb->EcCodeBitMap, &child->native_loader,
                                                         &child->native_thread_start, &child->exception_dispatcher);
        return status;
    }
    if (!wow64_native_ntdll || !wow64_loader_peb)
        return STATUS_NOT_SUPPORTED;
    NTSTATUS status = map_system_ntdll("sdmc:/switch/wine/drive_c/windows/syswow64/ntdll.dll",
                                       child->wow_limit, &ntdll, &size);
    ULONG loader, start;
    if (!status)
        status = wine_nx_prepare_wow64_child_ntdll(wow64_native_ntdll, ntdll, &loader, &start);
    if (status)
        return status;
    child->exception_dispatcher = RtlFindExportedRoutineByName(wow64_native_ntdll, "KiUserExceptionDispatcher");
    if (!child->exception_dispatcher)
        return STATUS_PROCEDURE_NOT_FOUND;
    teb->Peb->LdrData = wow64_loader_peb->LdrData;
    teb->Peb->FastPebLock = wow64_loader_peb->FastPebLock;
    teb->Peb->TlsBitmap = wow64_loader_peb->TlsBitmap;
    teb->Peb->TlsExpansionBitmap = wow64_loader_peb->TlsExpansionBitmap;
    teb->Peb->LoaderLock = wow64_loader_peb->LoaderLock;
    teb->Peb->ProcessHeap = wow64_loader_peb->ProcessHeap;
    teb->Peb->KernelCallbackTable = wow64_loader_peb->KernelCallbackTable;
    child->wow64_bootstrap_images[1] = (MemoryView){(uintptr_t)ntdll, size};
    child->wow64_loader = loader;
    child->wow64_thread_start = start;
    teb->TlsSlots[WOW64_CHILD_NTDLL_TLS_SLOT] = ntdll;
    teb->TlsSlots[WOW64_CHILD_LOADER_TLS_SLOT] = ULongToPtr(loader);
    return initialize_x86_context(teb, (uintptr_t)child->entry, get_wow_teb(teb)->Peb, start);
}


void wine_frontend_enable_wow64_thread_start(void)
{
    wine_nx_wow64_thread_start = start_x86_thread;
}

void wine_frontend_reset_wow64(void)
{
    wine_nx_wow64_thread_start = NULL;
    wow64_initialize_thread = NULL;
    wow64_initialize_shared_process = NULL;
    wow64_native_ntdll = NULL;
    wow64_cpu_module = NULL;
    wow64_loader_peb = NULL;
    wow64_loader_thread = NULL;
}
