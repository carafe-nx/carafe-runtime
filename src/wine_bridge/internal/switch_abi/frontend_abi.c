#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include "display_settings_abi.h"
#include "lock_wait_abi.h"
#include "../frontend_settings.h"
#include "../hid_devices.h"
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <switch/arm/thread_context.h>
#include <switch/kernel/svc.h>
#include <switch/result.h>

#include <ntstatus.h>
#define WIN32_NO_STATUS
#include <windef.h>
#include <winbase.h>
#include <winternl.h>
#include <../dlls/ntdll/unix/horizon_mman.h>
#include <../dlls/ntdll/unix/unix_private.h>

#include "file_system.h"
#include "logging.h"
#include "memory.h"
#include "registry.h"
#include "synchronization.h"
#include "../protocol_internal.h"
#include "../wine_bridge_internal.h"

#undef far

extern unixlib_handle_t __wine_unixlib_handle;
extern unixlib_handle_t wine_nx_get_ntdll_unixlib_handle(void);
extern void wine_nx_init_paths(void);
extern void __wine_syscall_dispatcher(void);
extern NTSTATUS WINAPI wine_nx_pe_unix_call_dispatcher(unixlib_handle_t handle, unsigned int code, void *arguments);
extern int carafe_wine_start_user_shared_data_clock(void);
extern int carafe_wine_stop_user_shared_data_clock(void);
extern void wine_nx_load_apiset_dll(void);
extern NTSTATUS wine_nx_prepare_arm64ec_ntdll(HMODULE module);
extern NTSTATUS wine_nx_init_wow64_peb(RTL_USER_PROCESS_PARAMETERS *parameters, void *module);
extern NTSTATUS wine_nx_virtual_alloc_first_teb(void);
extern void wine_nx_virtual_bind_child(DWORD process_id, ULONG_PTR wow_limit);
extern ULONG_PTR wine_nx_virtual_current_wow_limit(void);
extern NTSTATUS wine_nx_virtual_alloc_child_teb(struct thread_data *thread, DWORD thread_id, BOOL wow64);
extern NTSTATUS wine_nx_virtual_alloc_shared_wow64_teb(struct thread_data *thread, DWORD process_id);
extern void wine_nx_virtual_release_child_views(struct thread_data *thread);
extern void wine_nx_free_process_classes(PEB *peb);
extern void *wine_nx_virtual_arm64ec_bitmap(void);
extern NTSTATUS wine_nx_init_child_peb(TEB *teb, RTL_USER_PROCESS_PARAMETERS *parameters, void *module,
                                      const SECTION_IMAGE_INFORMATION *image_info);
extern NTSTATUS wine_nx_prepare_arm64ec_child_ntdll(HMODULE module, void *bitmap, void **initialize,
                                                  void **start, void **exception_dispatcher);
extern NTSTATUS wine_nx_prepare_wow64_child_ntdll(HMODULE native, HMODULE module, ULONG *initialize, ULONG *start);
extern NTSTATUS wine_nx_prepare_wow64_native_ntdll_local(HMODULE native, HMODULE module);
extern RuntimeStatus wine_bridge_protocol_inherit_handles(GuestProcess *parent, GuestProcess *child,
                                                         const uint32_t *cookies, size_t count)
    __attribute__((weak));
extern NTSTATUS wine_nx_loader_prepare_wow64(HMODULE *native_ntdll, HMODULE *cpu_module, void **initialize_thread,
                                             void **initialize_process, BOOL fex);
extern NTSTATUS wine_nx_prepare_wow64_ntdll(HMODULE native_ntdll, HMODULE guest_ntdll);
extern NTSTATUS wine_nx_loader_bootstrap(const UNICODE_STRING *name);
extern NTSTATUS wine_nx_loader_fixup_main_imports(void);
extern NTSTATUS wine_nx_loader_attach_main(void);
extern void wine_nx_set_active_pe_teb(TEB *teb);
extern void *wine_nx_current_teb(void);
extern void wine_nx_start_arm64ec_thread(PRTL_THREAD_START_ROUTINE entry, void *argument, BOOL suspend, TEB *teb)
    __attribute__((noreturn));
extern void (*wine_nx_wow64_thread_start)(PRTL_THREAD_START_ROUTINE entry, void *argument, BOOL suspend, TEB *teb);
extern int wine_nx_fex_exception_attach(void);
extern void wine_nx_fex_exception_detach(void);
extern void wine_nx_fex_continue_context(const CONTEXT *context) __attribute__((noreturn));
extern NTSTATUS wine_nx_set_fex_code_range(void *base, SIZE_T size, BOOL enable);
extern NTSTATUS wine_nx_fex_protect_code(void *base, BOOL enable);
extern void horizon_pin_current_thread(ULONG_PTR requested_mask);
extern void horizon_lock_session_views(void);
extern void horizon_unlock_session_views(void);
extern int horizon_mprotect(void *base, size_t size, int protection);
extern void horizon_trace(const char *format, ...);
extern void wine_bridge_present_loading(RuntimeContext *runtime, bool start, bool wait_for_picture);
extern __thread int horizon_suspend_pending;
extern RuntimeStatus wine_bridge_attach_thread(uint32_t thread_id, WineBridgeConnection **out_connection)
    __attribute__((weak));
extern RuntimeStatus wine_bridge_finish_thread(WineBridgeConnection *connection, uint32_t exit_code)
    __attribute__((weak));
extern RuntimeStatus wine_bridge_cancel_thread(uint32_t thread_id, uint32_t exit_code)
    __attribute__((weak));

extern void *wine_nx_syscall_dispatcher_ptr;
extern NTSTATUS (WINAPI *wine_nx_unix_call_dispatcher_ptr)(unixlib_handle_t, unsigned int, void *);

#define SWITCH_WINE_DRIVE_C "save:/switch/wine/drive_c"
#define SWITCH_WINE_SD_DRIVE_C "sdmc:/switch/wine/drive_c"
#define SWITCH_WINE_SAVE_HIVES "save:/switch/wine/horizon-dlls"
#define SWITCH_WINE_USER_HOME SWITCH_WINE_DRIVE_C "/users/steamuser"

static const char sd_prefix[] = SWITCH_WINE_SD_DRIVE_C "/";
static const char save_prefix[] = SWITCH_WINE_DRIVE_C "/";
static const char romfs_prefix[] = "romfs:/switch/wine/drive_c/";
static const char title_directory[] = "sdmc:/switch/carafe";
static const char standalone_log_directory[] = "sdmc:/switch/wine/logs";
static const char runtime_log_name[] = "autorun_runtime.log";

enum { PE_COMMAND_CAPACITY = 32767, PE_NT_PREFIX_LENGTH = 4, RUNTIME_DIRECTORY_PERMISSIONS = 0777 };

_Static_assert(GUEST_PE32_MAGIC == IMAGE_NT_OPTIONAL_HDR32_MAGIC &&
               GUEST_PE32_PLUS_MAGIC == IMAGE_NT_OPTIONAL_HDR64_MAGIC, "Wine PE header magic");

enum {
    WOW64_USER_ADDRESS_END = 0x7fffffff,
    WOW64_CHILD_NTDLL_TLS_SLOT = WOW64_TLS_MAX_NUMBER - 2,
    WOW64_CHILD_LOADER_TLS_SLOT = WOW64_TLS_MAX_NUMBER - 1,
    WOW64_NATIVE_ARGUMENT_COUNT = 6,
    WOW64_BOOTSTRAP_IMAGE_COUNT = 2,
    WOW64_STACK_ENTRY_SPACE = 16,
    WOW64_X86_CODE_SELECTOR = 0x23,
    WOW64_X86_DATA_SELECTOR = 0x2b,
    WOW64_X86_TEB_SELECTOR = 0x53,
    WOW64_X86_INITIAL_FLAGS = 0x202,
    WOW64_X87_CONTROL = 0x27f,
    WOW64_X87_EMPTY_TAG = 0xffff,
    WOW64_SSE_CONTROL = 0x1f80
};

enum { ARM64_STACK_ALIGNMENT = 16 };

int wine_nx_fex_active;
static void *wow64_initialize_shared_process;
static void *wow64_initialize_thread;
static HMODULE wow64_native_ntdll;
static HMODULE wow64_cpu_module;
static PEB *wow64_loader_peb;
static struct thread_data *wow64_loader_thread;
static RegistryStore *session_registry;
static pthread_mutex_t wow64_loader_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct WineChildLaunch {
    RuntimeContext *runtime;
    WineBridgeConnection *connection;
    GuestClientId client;
    GuestMachine machine;
    GuestExecutionMode mode;
    ULONG_PTR wow_limit;
    struct thread_data *thread;
    SECTION_IMAGE_INFORMATION image_info;
    void *entry;
    void *native_loader;
    void *native_thread_start;
    void *exception_dispatcher;
    ULONG wow64_loader;
    ULONG wow64_thread_start;
    MemoryView wow64_bootstrap_images[WOW64_BOOTSTRAP_IMAGE_COUNT];
    size_t notified_wow64_images;
    pthread_t worker;
    struct WineChildLaunch *next_finished;
    struct thread_data *last_worker;
    size_t workers;
} WineChildLaunch;

typedef struct WineChildReaper {
    pthread_mutex_t lock;
    pthread_cond_t ready;
    pthread_t thread;
    WineChildLaunch *finished;
    size_t running;
    bool started;
    bool stopping;
} WineChildReaper;

static WineChildReaper child_reaper = {.lock = PTHREAD_MUTEX_INITIALIZER, .ready = PTHREAD_COND_INITIALIZER};
static _Thread_local WineChildLaunch *active_child;
static _Thread_local WineChildLaunch *worker_child;
static _Thread_local GuestMachine bootstrap_machine;
static _Thread_local bool child_executing;
static _Thread_local bool shared_wow64_vm;
static _Thread_local WineBridgeConnection *worker_connection;

static void lock_child_reaper(void);
static void unlock_child_reaper(void);
extern unsigned int wine_nx_join_exited_thread(struct thread_data *data);

static WineChildLaunch *current_child(void)
{
    return active_child ? active_child : worker_child;
}

static void bind_child_memory(const WineChildLaunch *child)
{
    wine_nx_virtual_bind_child(child ? child->client.process_id : 0, child ? child->wow_limit : 0);
}

void *carafe_wine_hold_worker_owner(void)
{
    WineChildLaunch *child = current_child();
    if (!child)
        return NULL;
    lock_child_reaper();
    ++child->workers;
    unlock_child_reaper();
    return child;
}

void carafe_wine_drop_worker_owner(void *owner)
{
    WineChildLaunch *child = owner;
    if (!child)
        return;
    lock_child_reaper();
    if (!--child->workers && pthread_cond_broadcast(&child_reaper.ready))
        abort();
    unlock_child_reaper();
}

void carafe_wine_enter_worker_owner(void *owner)
{
    worker_child = owner;
    bind_child_memory(worker_child);
}

BOOL carafe_wine_exchange_child_worker(struct thread_data *current, struct thread_data **previous)
{
    if (!worker_child)
        return FALSE;
    lock_child_reaper();
    *previous = worker_child->last_worker;
    worker_child->last_worker = current;
    unlock_child_reaper();
    return TRUE;
}

NTSTATUS carafe_wine_attach_worker(DWORD thread_id)
{
    if (!wine_bridge_attach_thread || !wine_bridge_finish_thread || !wine_bridge_cancel_thread)
        return STATUS_NOT_SUPPORTED;
    RuntimeStatus status = wine_bridge_attach_thread(thread_id, &worker_connection);
    if (status == RUNTIME_STATUS_OK) {
        uint32_t memory_pid = processes_guest_memory_pid(worker_connection->process);
        if (memory_pid != (worker_child ? worker_child->client.process_id : 0))
            return STATUS_INVALID_CID;
#if CARAFE_ENABLE_ORCHESTRATOR
        wine_bridge_track_lock_wait_thread(worker_connection->runtime, worker_connection->process, false);
#endif
    }
    return (NTSTATUS)wine_bridge_runtime_to_ntstatus(status);
}

void carafe_wine_finish_worker(NTSTATUS exit_code)
{
#if CARAFE_ENABLE_ORCHESTRATOR
    wine_bridge_untrack_lock_wait_thread();
#endif
    if (worker_connection) {
        if (wine_nx_fex_active)
            wine_nx_fex_exception_detach();
        if (pthread_setspecific(thread_data_key, NULL))
            horizon_trace("[THREAD] failed to clear Wine worker TLS");
        WineBridgeConnection *connection = worker_connection;
        worker_connection = NULL;
        RuntimeStatus status = wine_bridge_finish_thread(connection, (uint32_t)exit_code);
        if (status != RUNTIME_STATUS_OK)
            horizon_trace("[THREAD] finish worker: %s", runtime_status_to_string(status));
    }
    WineChildLaunch *child = worker_child;
    worker_child = NULL;
    carafe_wine_drop_worker_owner(child);
}

void carafe_wine_cancel_worker(DWORD thread_id, NTSTATUS exit_code)
{
    if (!wine_bridge_cancel_thread)
        return;
    RuntimeStatus status = wine_bridge_cancel_thread(thread_id, (uint32_t)exit_code);
    if (status != RUNTIME_STATUS_OK)
        horizon_trace("[THREAD] cancel worker %u: %s", (unsigned int)thread_id, runtime_status_to_string(status));
}

USHORT wine_nx_runtime_image_machine(void)
{
    WineChildLaunch *child = current_child();
    return bootstrap_machine ? bootstrap_machine : child ? child->machine : main_image_info.Machine;
}

const SECTION_IMAGE_INFORMATION *wine_nx_runtime_image_info(void)
{
    WineChildLaunch *child = current_child();
    return child ? &child->image_info : &main_image_info;
}

void wine_nx_runtime_worker_entry_points(void **loader, void **start)
{
    WineChildLaunch *child = current_child();
    if (child && child->mode == GUEST_EXECUTION_ARM64EC_X64) {
        *loader = child->native_loader;
        *start = child->native_thread_start;
    }
}

void *carafe_wine_bind_shared_vm(void)
{
    WineBridgeConnection *connection = wine_bridge_current_connection();
    if (wine_bridge_bind_current_connection(NULL) != RUNTIME_STATUS_OK)
        abort();
    return connection;
}

void carafe_wine_restore_guest_vm(void *connection)
{
    if (wine_bridge_bind_current_connection(connection) != RUNTIME_STATUS_OK)
        abort();
}

GuestProcess *carafe_wine_current_memory_process(void)
{
    return shared_wow64_vm ? NULL : wine_bridge_current_process();
}

void *carafe_wine_map_bounded_vm(size_t size, size_t alignment, uintptr_t limit, int protection, BOOL top_down)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    GuestProcess *process = carafe_wine_current_memory_process();
    GuestMemoryContext *memory;
    RuntimeStatus status = memory_context_get(runtime, processes_guest_memory_pid(process) ? process : NULL, &memory);
    if (status != RUNTIME_STATUS_OK)
        return NULL;
    const MemoryAllocationRequest request = {.size = size,
        .placement = {.alignment = alignment, .address_limit = limit,
                      .flags = top_down ? MEMORY_PLACEMENT_TOP_DOWN : 0},
        .protection = (protection & PROT_READ ? MEMORY_PROTECTION_READ : 0) |
                      (protection & PROT_WRITE ? MEMORY_PROTECTION_WRITE : 0)};
    MemoryView view;
    status = memory_allocate(memory, &request, &view);
    return status == RUNTIME_STATUS_OK ? (void *)(uintptr_t)view.address : NULL;
}

int carafe_wine_transfer_vm_reservation(void *base, size_t size, int protection, BOOL claim)
{
    WineBridgeConnection *connection = wine_bridge_current_connection();
    uint32_t child_pid = connection ? processes_guest_memory_pid(connection->process) : 0;
    if (!child_pid) {
        errno = EINVAL;
        return -1;
    }

    GuestMemoryContext *root, *child;
    RuntimeContext *runtime = connection->runtime;
    RuntimeStatus status = memory_context_get(runtime, NULL, &root);
    if (status == RUNTIME_STATUS_OK)
        status = memory_context_get(runtime, connection->process, &child);
    if (status != RUNTIME_STATUS_OK) {
        errno = ENOMEM;
        return -1;
    }

    const uintptr_t address = (uintptr_t)base;
    MemoryAllocationRequest request = {.size = size, .placement.address = address,
        .protection = (protection & PROT_READ ? MEMORY_PROTECTION_READ : 0) |
                      (protection & PROT_WRITE ? MEMORY_PROTECTION_WRITE : 0)};
    MemoryView restored;
    horizon_lock_session_views();
    status = memory_release_owned_span(runtime, claim ? 0 : child_pid, (MemoryView){address, size});
    if (status == RUNTIME_STATUS_OK) {
        status = memory_allocate(claim ? child : root, &request, &restored);
        if (status != RUNTIME_STATUS_OK && claim) {
            request.protection = MEMORY_PROTECTION_NONE;
            RuntimeStatus rollback = memory_allocate(root, &request, &restored);
            if (rollback != RUNTIME_STATUS_OK)
                horizon_trace("[VA] restore reservation %p: %s", base, runtime_status_to_string(rollback));
        }
    }
    horizon_unlock_session_views();
    if (status != RUNTIME_STATUS_OK) {
        errno = status == RUNTIME_STATUS_ALREADY_EXISTS ? EEXIST : ENOMEM;
        return -1;
    }
    return 0;
}

static int change_wine_virtual_range(void *base, size_t size, int protection, bool discard)
{
    if (!base || (uintptr_t)base % MEMORY_PAGE_SIZE || size % MEMORY_PAGE_SIZE || !size ||
        size > UINTPTR_MAX - (uintptr_t)base || protection & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) {
        errno = EINVAL;
        return -1;
    }
    if (protection & PROT_WRITE)
        protection &= ~PROT_EXEC;
    MemoryProtection access = (protection & PROT_READ ? MEMORY_PROTECTION_READ : 0) |
                              (protection & PROT_WRITE ? MEMORY_PROTECTION_WRITE : 0) |
                              (protection & PROT_EXEC ? MEMORY_PROTECTION_EXECUTE : 0);
    RuntimeContext *runtime = wine_bridge_active_runtime();
    uint32_t guest_pid = processes_guest_memory_pid(carafe_wine_current_memory_process());
    horizon_lock_session_views();
    RuntimeStatus status = memory_protect_owned_span(runtime, guest_pid, (MemoryView){(uintptr_t)base, size},
                                                     access, discard);
    horizon_unlock_session_views();
    if (status == RUNTIME_STATUS_OK)
        return 0;
    errno = status == RUNTIME_STATUS_PERMISSION_DENIED ? EACCES : ENOMEM;
    return -1;
}

int carafe_wine_protect_virtual_range(void *base, size_t size, int protection)
{
    return change_wine_virtual_range(base, size, protection, false);
}

int carafe_wine_reuse_reserved_vm(void *base, size_t size, int protection)
{
    return change_wine_virtual_range(base, size, protection, true);
}

static const char *resolve_guest_path(const char *path, char *buffer, size_t capacity)
{
    if (strncmp(path, sd_prefix, sizeof(sd_prefix) - 1) != 0)
        return path;
    int saved = snprintf(buffer, capacity, "%s%s", save_prefix, path + sizeof(sd_prefix) - 1);
    if (saved >= 0 && (size_t)saved < capacity && access(buffer, R_OK) == 0)
        return buffer;
    if (access(path, R_OK) == 0)
        return path;
    int written = snprintf(buffer, capacity, "%s%s", romfs_prefix, path + sizeof(sd_prefix) - 1);
    if (written >= 0 && (size_t)written < capacity && access(buffer, R_OK) == 0)
        return buffer;
    return path;
}

static NTSTATUS read_guest_machine(const char *path, GuestMachine *machine, GuestExecutionMode *mode)
{
    FILE *image = fopen(path, "rb");
    if (!image)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    IMAGE_DOS_HEADER dos_header;
    DWORD signature;
    IMAGE_FILE_HEADER file_header;
    WORD magic;
    bool valid = fread(&dos_header, sizeof(dos_header), 1, image) == 1 &&
                 dos_header.e_magic == IMAGE_DOS_SIGNATURE && dos_header.e_lfanew >= (LONG)sizeof(dos_header) &&
                 fseek(image, dos_header.e_lfanew, SEEK_SET) == 0 && fread(&signature, sizeof(signature), 1, image) == 1 &&
                 signature == IMAGE_NT_SIGNATURE && fread(&file_header, sizeof(file_header), 1, image) == 1 &&
                 fread(&magic, sizeof(magic), 1, image) == 1;
    if (fclose(image) != 0)
        return STATUS_IO_DEVICE_ERROR;
    if (!valid || file_header.SizeOfOptionalHeader < sizeof(magic) ||
        (file_header.Characteristics & IMAGE_FILE_DLL))
        return STATUS_INVALID_IMAGE_FORMAT;
    if (processes_guest_pe_execution_mode(file_header.Machine, magic, mode) != RUNTIME_STATUS_OK)
        return STATUS_IMAGE_MACHINE_TYPE_MISMATCH;
    *machine = file_header.Machine;
    return STATUS_SUCCESS;
}

static RuntimeStatus read_persistent_hive(void *context, const char *scope, const char *name,
                                       const void **out_data, size_t *out_size)
{
    (void)context;
    (void)scope;
    char path[FILE_SYSTEM_PATH_CAPACITY];
    int length = snprintf(path, sizeof(path), "%s/%s", SWITCH_WINE_SAVE_HIVES, name);
    if (length < 0 || (size_t)length >= sizeof(path))
        return RUNTIME_STATUS_LIMIT_REACHED;
    FILE *file = fopen(path, "rb");
    if (!file && errno == ENOENT) {
        length = snprintf(path, sizeof(path), "romfs:/switch/wine/horizon-dlls/%s", name);
        if (length < 0 || (size_t)length >= sizeof(path))
            return RUNTIME_STATUS_LIMIT_REACHED;
        file = fopen(path, "rb");
    }
    if (!file)
        return errno == ENOENT ? RUNTIME_STATUS_NOT_FOUND : RUNTIME_STATUS_IO_ERROR;
    struct stat information;
    RuntimeStatus status = RUNTIME_STATUS_IO_ERROR;
    void *data = NULL;
    size_t size = 0;
    if (!fstat(fileno(file), &information) && information.st_size > 0 &&
        (uintmax_t)information.st_size <= SIZE_MAX) {
        size = (size_t)information.st_size;
        data = malloc(size);
        status = !data ? RUNTIME_STATUS_OUT_OF_MEMORY :
                 fread(data, 1, size, file) == size ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
    }
    if (fclose(file))
        status = RUNTIME_STATUS_IO_ERROR;
    if (status != RUNTIME_STATUS_OK) {
        free(data);
        return status;
    }
    *out_data = data;
    *out_size = size;
    return RUNTIME_STATUS_OK;
}

static void release_persistent_hive(void *context, const void *data, size_t size)
{
    (void)context;
    (void)size;
    free((void *)data);
}

static RuntimeStatus write_persistent_hive(void *context, const char *scope, const char *name,
                                            const void *data, size_t size)
{
    (void)context;
    (void)scope;
    char path[FILE_SYSTEM_PATH_CAPACITY];
    int length = snprintf(path, sizeof(path), "%s/%s", SWITCH_WINE_SAVE_HIVES, name);
    if (length < 0 || (size_t)length >= sizeof(path))
        return RUNTIME_STATUS_LIMIT_REACHED;
    return file_system_replace_title_save(path, data, size);
}

static RuntimeStatus bind_root_registry(RuntimeContext *runtime, GuestProcess *guest)
{
    const RegistryStoreOptions options = {.persistence = {
        .read = read_persistent_hive, .release = release_persistent_hive, .write = write_persistent_hive
    }};
    RegistryStore *store;
    RuntimeStatus status = registry_store_create(&options, &store);
    if (status == RUNTIME_STATUS_OK) {
        if (windowing_hid_presented(runtime))
            status = wine_hid_register_interfaces(store);
        if (status == RUNTIME_STATUS_OK)
            status = registry_bind_guest(runtime, guest, store);
        if (status == RUNTIME_STATUS_OK)
            session_registry = store;
        else
            registry_store_release(store);
    }
    return status;
}

static void write_guest_io_status(void *context, const AsyncOperation *operation, const AsyncResult *result)
{
    const GuestProcess *guest = context;
    uintptr_t address = (uintptr_t)operation->registration.iosb;
    bool wow64 = processes_guest_execution_mode(guest) == GUEST_EXECUTION_WOW64_X86;
    size_t size = wow64 ? sizeof(IO_STATUS_BLOCK32) : sizeof(IO_STATUS_BLOCK);
    size_t alignment = wow64 ? _Alignof(IO_STATUS_BLOCK32) : _Alignof(IO_STATUS_BLOCK);
    if (!address || address % alignment || size > UINTPTR_MAX - address)
        return;
    horizon_lock_session_views();
    MemoryInfo region;
    uint32_t page_info;
    if (R_FAILED(svcQueryMemory(&region, &page_info, address)) || region.addr > address ||
        address - region.addr >= region.size || size > region.size - (address - region.addr) ||
        !(region.perm & Perm_W)) {
        horizon_unlock_session_views();
        return;
    }
    if (wow64) {
        IO_STATUS_BLOCK32 *status = (void *)address;
        status->Information = (ULONG)result->information;
        __atomic_store_n(&status->Status, (NTSTATUS)result->status, __ATOMIC_RELEASE);
    } else {
        IO_STATUS_BLOCK *status = (void *)address;
        status->Information = result->information;
        __atomic_store_n(&status->Status, (NTSTATUS)result->status, __ATOMIC_RELEASE);
    }
    horizon_unlock_session_views();
}

static void change_guest_io_event(const AsyncOperation *operation, SynchronizationEventOperation action)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    if (!runtime)
        return;
    ServerObject *event;
    RuntimeStatus status = processes_handle_lookup(runtime, operation->process_id,
                                                  operation->registration.event, 0, &event);
    if (status != RUNTIME_STATUS_OK)
        return;
    const SynchronizationEventRequest request = {.object = event, .operation = action};
    bool previous;
    status = synchronization_operate_event(&request, &previous);
    server_object_release(event);
    if (status != RUNTIME_STATUS_OK)
        horizon_trace("[IO] change event state: %s", runtime_status_to_string(status));
}

static void reset_guest_io_event(void *context, const AsyncOperation *operation)
{
    (void)context;
    change_guest_io_event(operation, SYNCHRONIZATION_RESET_EVENT);
}

static void signal_guest_io_event(void *context, const AsyncOperation *operation)
{
    (void)context;
    change_guest_io_event(operation, SYNCHRONIZATION_SET_EVENT);
}

static RuntimeStatus bind_guest_io(RuntimeContext *runtime, GuestProcess *guest)
{
    static const AsyncDeliveryOps delivery = {
        .write_iosb = write_guest_io_status, .reset_event = reset_guest_io_event, .signal_event = signal_guest_io_event
    };
    return wine_bridge_bind_process(runtime, guest, &delivery, guest);
}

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
    status = bind_root_registry(runtime, guest);
    if (status == RUNTIME_STATUS_OK)
        status = bind_guest_io(runtime, guest);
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

static NTSTATUS open_image_section(const char *path, const UNICODE_STRING *name, HANDLE *section)
{
    HANDLE file;
    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, (UNICODE_STRING *)name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    NTSTATUS status = open_unix_file(&file, path, FILE_READ_DATA | SYNCHRONIZE, &attributes, FILE_ATTRIBUTE_NORMAL,
                                    FILE_SHARE_READ | FILE_SHARE_DELETE, FILE_OPEN,
                                    FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (status != STATUS_SUCCESS) {
        horizon_trace("[BOOT] open image %s: %08x", path, (unsigned int)status);
        return status;
    }
    status = NtCreateSection(section, SECTION_MAP_READ | SECTION_MAP_EXECUTE | SECTION_QUERY,
                             NULL, NULL, PAGE_EXECUTE_READ, SEC_IMAGE, file);
    NTSTATUS closed = NtClose(file);
    if (status != STATUS_SUCCESS)
        horizon_trace("[BOOT] create SEC_IMAGE %s: %08x", path, (unsigned int)status);
    return status == STATUS_SUCCESS ? closed : status;
}

static NTSTATUS map_guest_image(const char *path, const UNICODE_STRING *name, GuestMachine machine)
{
    HANDLE section;
    NTSTATUS status = open_image_section(path, name, &section);
    if (status != STATUS_SUCCESS)
        return status;
    status = virtual_map_main_module(section, machine);
    horizon_trace("[BOOT] mapped main image %p: %08x", main_module, (unsigned int)status);
    NTSTATUS closed = NtClose(section);
    horizon_trace("[BOOT] closed main image section: %08x", (unsigned int)closed);
    return status == STATUS_SUCCESS || status == STATUS_IMAGE_NOT_AT_BASE ? closed : status;
}

static bool guest_nt_path(const char *path, WCHAR *buffer, size_t capacity)
{
    unsigned int drive = 'C';
    if (strncmp(path, sd_prefix, sizeof(sd_prefix) - 1) == 0)
        path += sizeof(sd_prefix) - 1;
    else if (strncmp(path, save_prefix, sizeof(save_prefix) - 1) == 0)
        path += sizeof(save_prefix) - 1;
    else if (strncmp(path, romfs_prefix, sizeof(romfs_prefix) - 1) == 0)
        path += sizeof(romfs_prefix) - 1;
    else if (strncmp(path, "sdmc:/", sizeof("sdmc:/") - 1) == 0) {
        drive = 'Z';
        path += sizeof("sdmc:/") - 1;
    } else
        return false;
    const WCHAR prefix[] = {'\\', '?', '?', '\\', drive, ':', '\\'};
    size_t bytes = strlen(path);
    if (bytes >= capacity - ARRAY_SIZE(prefix))
        return false;
    memcpy(buffer, prefix, sizeof(prefix));
    size_t end = ARRAY_SIZE(prefix) + ntdll_umbstowcs(path, bytes, buffer + ARRAY_SIZE(prefix),
                                                       capacity - ARRAY_SIZE(prefix) - 1);
    for (size_t index = ARRAY_SIZE(prefix); index < end; ++index)
        if (buffer[index] == '/')
            buffer[index] = '\\';
    buffer[end] = 0;
    return true;
}

static bool append_command_character(WCHAR *command, size_t *used, WCHAR character)
{
    if (*used == PE_COMMAND_CAPACITY - 1)
        return false;
    command[(*used)++] = character;
    return true;
}

static bool quote_argument(WCHAR *command, size_t *used, const WCHAR *argument)
{
    if ((*used && !append_command_character(command, used, ' ')) || !append_command_character(command, used, '"'))
        return false;
    for (;;) {
        size_t slashes = 0;
        while (*argument == '\\') {
            ++slashes;
            ++argument;
        }
        if (*argument == '"' || !*argument)
            slashes = slashes * 2 + (*argument == '"');
        for (size_t index = 0; index < slashes; ++index)
            if (!append_command_character(command, used, '\\'))
                return false;
        if (!*argument)
            return append_command_character(command, used, '"');
        if (!append_command_character(command, used, *argument++))
            return false;
    }
}

static RuntimeStatus build_command(const WineFrontendLaunch *launch, const WCHAR *dos_path, WCHAR *command)
{
    size_t used = 0;
    if (!quote_argument(command, &used, dos_path))
        return RUNTIME_STATUS_LIMIT_REACHED;
    for (int index = 1; index < launch->argc; ++index) {
        size_t bytes = strlen(launch->argv[index]);
        if (bytes >= PE_COMMAND_CAPACITY)
            return RUNTIME_STATUS_LIMIT_REACHED;
        WCHAR *argument = malloc((bytes + 1) * sizeof(*argument));
        if (!argument)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        argument[ntdll_umbstowcs(launch->argv[index], bytes, argument, bytes)] = 0;
        bool appended = quote_argument(command, &used, argument);
        free(argument);
        if (!appended)
            return RUNTIME_STATUS_LIMIT_REACHED;
    }
    command[used] = 0;
    return RUNTIME_STATUS_OK;
}

static void set_parameter_string_capacity(WCHAR **cursor, UNICODE_STRING *output, const WCHAR *value,
                                          size_t length, size_t capacity)
{
    output->Buffer = *cursor;
    output->Length = (USHORT)(length * sizeof(WCHAR));
    output->MaximumLength = (USHORT)(capacity * sizeof(WCHAR));
    memcpy(*cursor, value, output->Length);
    (*cursor)[length] = 0;
    *cursor += capacity;
}

static void set_parameter_string(WCHAR **cursor, UNICODE_STRING *output, const WCHAR *value, size_t length)
{
    set_parameter_string_capacity(cursor, output, value, length, length + 1);
}

typedef struct WineGuestEnvironment {
    WCHAR *data;
    size_t length, capacity;
} WineGuestEnvironment;

static void remove_guest_environment_key(WineGuestEnvironment *environment, const WCHAR *name, size_t length)
{
    for (WCHAR *entry = environment->data; *entry; entry += wcslen(entry) + 1) {
        WCHAR *separator = wcschr(entry, '=');
        if (!separator || (size_t)(separator - entry) != length || wcsnicmp(entry, name, length))
            continue;
        size_t entry_length = wcslen(entry) + 1;
        size_t tail = environment->length - (size_t)(entry - environment->data) - entry_length;
        memmove(entry, entry + entry_length, tail * sizeof(*entry));
        environment->length -= entry_length;
        return;
    }
}

static RuntimeStatus set_guest_environment(void *context, const char *name, const char *value)
{
    WineGuestEnvironment *environment = context;
#if CARAFE_ENABLE_CONFIG
    WCHAR key[CARAFE_CONFIG_NAME_CAPACITY];
#else
    enum { WINE_COMPAT_ENVIRONMENT_NAME_CAPACITY = 64 };
    WCHAR key[WINE_COMPAT_ENVIRONMENT_NAME_CAPACITY];
#endif
    size_t name_bytes = strlen(name), value_bytes = strlen(value);
    if (!name_bytes || name_bytes >= sizeof(key) / sizeof(*key))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    size_t key_length = ntdll_umbstowcs(name, name_bytes, key, sizeof(key) / sizeof(*key));
    if (key_length > name_bytes)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    remove_guest_environment_key(environment, key, key_length);
    if (environment->capacity - environment->length < key_length + value_bytes + 2)
        return RUNTIME_STATUS_LIMIT_REACHED;
    WCHAR *entry = environment->data + environment->length - 1;
    memcpy(entry, key, key_length * sizeof(*entry));
    entry[key_length] = '=';
    size_t converted = ntdll_umbstowcs(value, value_bytes, entry + key_length + 1, value_bytes);
    if (converted > value_bytes)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    entry[key_length + 1 + converted] = 0;
    entry[key_length + 2 + converted] = 0;
    environment->length += key_length + 2 + converted;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus configure_peb(const WineFrontendLaunch *launch, TEB *teb, const WCHAR *path)
{
    WCHAR *command = malloc(PE_COMMAND_CAPACITY * sizeof(*command));
    if (!command)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    RuntimeStatus status = build_command(launch, path, command);
    if (status != RUNTIME_STATUS_OK) {
        free(command);
        return status;
    }
    size_t path_length = wcslen(path), command_length = wcslen(command), directory_length = path_length;
    while (directory_length && path[directory_length - 1] != '\\')
        --directory_length;
    size_t directory_capacity = directory_length + 1 > MAX_PATH ? directory_length + 1 : MAX_PATH;
    static const WCHAR environment[] =
        u"ALLUSERSPROFILE=C:\\ProgramData\0"
        u"APPDATA=C:\\users\\steamuser\\AppData\\Roaming\0"
        u"HOMEDRIVE=C:\0"
        u"HOMEPATH=\\users\\steamuser\0"
        u"LOCALAPPDATA=C:\\users\\steamuser\\AppData\\Local\0"
        u"PATH=C:\\windows\\system32;C:\\windows\0"
        u"ProgramData=C:\\ProgramData\0"
        u"PUBLIC=C:\\users\\Public\0"
        u"SystemDrive=C:\0"
        u"SystemRoot=C:\\windows\0"
        u"TEMP=C:\\windows\\temp\0"
        u"TMP=C:\\windows\\temp\0"
        u"USERNAME=steamuser\0"
        u"USERPROFILE=C:\\users\\steamuser\0"
        u"windir=C:\\windows\0";
    static const WCHAR system_dll_path[] = u";C:\\windows\\system32;C:\\windows";
    const WCHAR *guest_environment = environment;
    size_t environment_bytes = sizeof(environment);
    WCHAR *configured_environment = NULL;
    {
        enum { GUEST_ENVIRONMENT_CAPACITY = 64 * 1024 };
        configured_environment = malloc(GUEST_ENVIRONMENT_CAPACITY * sizeof(*configured_environment));
        if (!configured_environment) {
            free(command);
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        }
        memcpy(configured_environment, environment, sizeof(environment));
        WineGuestEnvironment settings = {configured_environment, ARRAY_SIZE(environment), GUEST_ENVIRONMENT_CAPACITY};
        status = wine_frontend_emit_environment(launch->config, set_guest_environment, &settings);
        if (status != RUNTIME_STATUS_OK) {
            free(configured_environment);
            free(command);
            return status;
        }
        guest_environment = configured_environment;
        environment_bytes = settings.length * sizeof(*configured_environment);
    }
    SIZE_T size = sizeof(RTL_USER_PROCESS_PARAMETERS) + environment_bytes + sizeof(system_dll_path) +
                  directory_length * sizeof(WCHAR) +
                  (2 * path_length + command_length + directory_capacity + 3) * sizeof(WCHAR);
    RTL_USER_PROCESS_PARAMETERS *parameters = NULL;
    NTSTATUS allocated = NtAllocateVirtualMemory(NtCurrentProcess(), (void **)&parameters, 0, &size,
                                                  MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!NT_SUCCESS(allocated)) {
        free(configured_environment);
        free(command);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    *parameters = (RTL_USER_PROCESS_PARAMETERS){.AllocationSize = size, .Size = size,
        .Flags = PROCESS_PARAMS_FLAG_NORMALIZED, .ProcessGroupId = HandleToULong(teb->ClientId.UniqueProcess)};
    WCHAR *cursor = (WCHAR *)(parameters + 1);
    set_parameter_string(&cursor, &parameters->ImagePathName, path, path_length);
    set_parameter_string_capacity(&cursor, &parameters->CurrentDirectory.DosPath, path,
                                  directory_length, directory_capacity);
    set_parameter_string(&cursor, &parameters->WindowTitle, path, path_length);
    set_parameter_string(&cursor, &parameters->CommandLine, command, command_length);
    size_t dll_path_length = directory_length + ARRAY_SIZE(system_dll_path) - 1;
    parameters->DllPath = (UNICODE_STRING){.Buffer = cursor, .Length = (USHORT)(dll_path_length * sizeof(WCHAR)),
        .MaximumLength = (USHORT)((dll_path_length + 1) * sizeof(WCHAR))};
    memcpy(cursor, path, directory_length * sizeof(WCHAR));
    memcpy(cursor + directory_length, system_dll_path, sizeof(system_dll_path));
    cursor += dll_path_length + 1;
    free(command);
    parameters->Environment = cursor;
    parameters->EnvironmentSize = environment_bytes;
    memcpy(cursor, guest_environment, environment_bytes);
    free(configured_environment);
    teb->Peb->ProcessParameters = parameters;
    teb->Peb->ImageBaseAddress = main_module;
    teb->Peb->NumberOfProcessors = cpu_count;
    teb->Peb->ImageSubSystem = main_image_info.SubSystemType;
    teb->Peb->ImageSubSystemMajorVersion = main_image_info.MajorSubsystemVersion;
    teb->Peb->ImageSubSystemMinorVersion = main_image_info.MinorSubsystemVersion;
    set_load_order_app_name(parameters->ImagePathName.Buffer);
    return RUNTIME_STATUS_OK;
}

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

static NTSTATUS map_image(const char *path, const UNICODE_STRING *name, ULONG_PTR limit,
                          HMODULE *out_module, SIZE_T *out_size)
{
    HANDLE section;
    NTSTATUS status = open_image_section(path, name, &section);
    if (status != STATUS_SUCCESS)
        return status;
    status = NtMapViewOfSection(section, NtCurrentProcess(), (void **)out_module, limit, 0, NULL, out_size,
                                ViewShare, 0, PAGE_EXECUTE_READ);
    NTSTATUS closed = NtClose(section);
    if (!NT_SUCCESS(status) || !*out_module)
        return status ? status : STATUS_INVALID_ADDRESS;
    return closed;
}

static NTSTATUS map_system_ntdll(const char *sd_path, ULONG_PTR limit, HMODULE *out_module, SIZE_T *out_size)
{
    char packaged[FILE_SYSTEM_PATH_CAPACITY];
    const char *path = resolve_guest_path(sd_path, packaged, sizeof(packaged));
    WCHAR name[FILE_SYSTEM_PATH_CAPACITY];
    if (!guest_nt_path(path, name, ARRAY_SIZE(name)))
        return STATUS_OBJECT_PATH_SYNTAX_BAD;
    UNICODE_STRING nt_name;
    init_unicode_string(&nt_name, name);
    NTSTATUS status = map_image(path, &nt_name, limit, out_module, out_size);
    return status == STATUS_SUCCESS ? virtual_relocate_module(*out_module) : status;
}

static NTSTATUS prepare_arm64ec(TEB *teb)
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

static NTSTATUS enter_x86_thread(BOOL suspend, TEB *teb)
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
    if (worker_child) {
        start = worker_child->wow64_thread_start;
        teb->TlsSlots[WOW64_CHILD_NTDLL_TLS_SLOT] = (void *)worker_child->wow64_bootstrap_images[1].address;
        teb->TlsSlots[WOW64_CHILD_LOADER_TLS_SLOT] = ULongToPtr(worker_child->wow64_loader);
    }
    NTSTATUS status = initialize_x86_context(teb, (uintptr_t)entry, (uintptr_t)argument, start);
    if (status == STATUS_SUCCESS && wine_nx_fex_exception_attach())
        status = STATUS_NO_MEMORY;
    if (status == STATUS_SUCCESS)
        status = enter_x86_thread(suspend, teb);
    horizon_trace("[WOW64] thread entry returned: %08x", (unsigned int)status);
    NtTerminateThread(GetCurrentThread(), status);
}

static NTSTATUS prepare_wow64(TEB *teb, const UNICODE_STRING *name)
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

static RuntimeStatus report_startup_status(const char *step, NTSTATUS status)
{
    horizon_trace("[BOOT] %s: %08x", step, (unsigned int)status);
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

static uint64_t switch_fex_memory_context(void *bridge, uint64_t context_id)
{
    (void)bridge;
    WineChildLaunch *child = current_child();
    const uint32_t guest_context = child ? child->client.process_id : 0;
    const uint32_t previous_context = shared_wow64_vm ? 0 : guest_context;
    if (context_id != previous_context) {
        const ULONG_PTR guest_wow_limit = child ? child->wow_limit : wine_nx_virtual_current_wow_limit();
        shared_wow64_vm = context_id == 0;
        wine_nx_virtual_bind_child((DWORD)context_id, guest_wow_limit);
    }
    return previous_context;
}

DWORD carafe_wine_switch_memory_context(DWORD context_id)
{
    return (DWORD)switch_fex_memory_context(NULL, context_id);
}

static RuntimeStatus initialize_shared_wow64(void *bridge)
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
    return report_startup_status("initialize shared WoW64", status);
}

static NTSTATUS notify_wow64_bootstrap_images(WineChildLaunch *child)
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

static void invalidate_wow64_bootstrap_images(WineChildLaunch *child)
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

static RuntimeStatus enter_fex_guest(void *bridge, const TranslationGuest *guest, uintptr_t entry)
{
    (void)bridge;
    struct thread_data *thread = get_thread_data();
    TEB *teb = thread->teb;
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
        NTSTATUS status = notify_wow64_bootstrap_images(active_child);
        if (status)
            return report_startup_status("register WoW64 executable views", status);
    }
    NTSTATUS status = enter_x86_thread(thread->suspend, teb);
    horizon_trace("[WOW64] entry returned: %08x", (unsigned int)status);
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
            wine_nx_runtime_image_machine() == GUEST_MACHINE_X64) {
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
    return report_startup_status("dispatch guest exception", call_user_exception_dispatcher(thread, &record, &context));
}

void __libnx_exception_handler(ThreadExceptionDump *dump)
{
    if (wine_nx_fex_active && ((const uint32_t *)dump)[3] == FEX_EXCEPTION_MARKER)
        wine_bridge_fex_exception(wine_bridge_active_runtime(), wine_bridge_current_process(), dump);
    horizon_trace("[EXC] unhandled pc=%llx address=%llx esr=%08x",
                  (unsigned long long)dump->pc.x, (unsigned long long)dump->far.x, dump->esr);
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
    const bool shared_engine = wine_nx_runtime_image_machine() == GUEST_MACHINE_X86;
    if (shared_engine)
        previous_context = switch_fex_memory_context(bridge, 0);
    NTSTATUS status;
    if (!base && view->wide) {
        MEM_ADDRESS_REQUIREMENTS bounds = {.LowestStartingAddress = (void *)(uintptr_t)MEMORY_WIDE_BASE};
        MEM_EXTENDED_PARAMETER placement = {.Type = MemExtendedParameterAddressRequirements, .Pointer = &bounds};
        status = NtAllocateVirtualMemoryEx(NtCurrentProcess(), &base, &size, type, PAGE_READWRITE, &placement, 1);
    } else {
        status = NtAllocateVirtualMemory(NtCurrentProcess(), &base, 0, &size, type, PAGE_READWRITE);
    }
    if (shared_engine)
        switch_fex_memory_context(bridge, previous_context);
    if (status != STATUS_SUCCESS) {
        if (status == STATUS_CONFLICTING_ADDRESSES)
            return RUNTIME_STATUS_ALREADY_EXISTS;
        if (status == STATUS_INVALID_PARAMETER)
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        return report_startup_status("allocate FEX engine view", status);
    }
    view->address = (uintptr_t)base;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus configure_fex(RuntimeContext *runtime)
{
    static const TranslationFexBridge operations = {
        .identify_guest = identify_fex_guest, .current_guest = identify_current_fex_guest,
        .switch_memory_context = switch_fex_memory_context,
        .initialize_wow64_process = initialize_shared_wow64, .enter = enter_fex_guest,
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

static RuntimeStatus publish_bootstrap(RuntimeContext *runtime, TEB *teb, uintptr_t entry)
{
    WOW_TEB *wow_teb = get_wow_teb(teb);
    const GuestClientId client = {HandleToULong(teb->ClientId.UniqueProcess), HandleToULong(teb->ClientId.UniqueThread)};
    const GuestProcessEnvironment process = {.native_peb = (uintptr_t)teb->Peb,
        .wow64_peb = wow_teb ? wow_teb->Peb : 0,
        .process_parameters = (uintptr_t)teb->Peb->ProcessParameters,
        .environment = (uintptr_t)teb->Peb->ProcessParameters->Environment};
    const GuestThreadEnvironment thread = {.native_teb = (uintptr_t)teb,
        .wow64_teb = (uintptr_t)wow_teb,
        .tls_slots = (uintptr_t)teb->TlsSlots,
        .wow64_cpu_reserved = wow_teb ? (uintptr_t)teb->TlsSlots[WOW64_TLS_CPURESERVED] : 0};
    return processes_guest_publish_bootstrap(runtime, client, &process, &thread, entry);
}

static void check_child_cleanup(RuntimeStatus status)
{
    if (status != RUNTIME_STATUS_OK)
        horizon_trace("[CHILD] cleanup: %s", runtime_status_to_string(status));
}

static NTSTATUS bind_child_thread(WineChildLaunch *child)
{
    RuntimeStatus status = wine_bridge_bind_current_connection(child->connection);
    if (status != RUNTIME_STATUS_OK)
        return (NTSTATUS)wine_bridge_runtime_to_ntstatus(status);
    active_child = child;
    bind_child_memory(child);
    if (pthread_setspecific(thread_data_key, child->thread))
        return STATUS_NO_MEMORY;
    return STATUS_SUCCESS;
}

static void release_child_thread(WineChildLaunch *child, uint32_t exit_code, bool armed)
{
    RuntimeContext *runtime = child->runtime;
    WineBridgeConnection *previous_connection = wine_bridge_current_connection();
    WineChildLaunch *previous_child = active_child;
    struct thread_data *previous_thread = get_thread_data();
    if (child->connection) {
        NTSTATUS status = bind_child_thread(child);
        if (status == STATUS_SUCCESS) {
            wine_nx_join_exited_thread(child->last_worker);
            invalidate_wow64_bootstrap_images(child);
            if (child->thread && child->thread->teb)
                wine_nx_free_process_classes(child->thread->teb->Peb);
            wine_nx_virtual_release_child_views(child->thread);
        } else {
            horizon_trace("[CHILD] bind teardown context: %08x", (unsigned int)status);
        }
        if (pthread_setspecific(thread_data_key, previous_thread))
            abort();
        active_child = previous_child;
        bind_child_memory(current_child());
        check_child_cleanup(wine_bridge_disconnect(child->connection));
        check_child_cleanup(wine_bridge_bind_current_connection(previous_connection));
    }
    if (child->client.thread_id)
        check_child_cleanup(processes_guest_thread_exit(runtime, child->client.thread_id, exit_code));
    if (!armed)
        check_child_cleanup(processes_guest_process_destroy_failed(runtime, child->client.process_id, exit_code));
    free(child);
}

static void lock_child_reaper(void)
{
    if (pthread_mutex_lock(&child_reaper.lock))
        abort();
}

static void unlock_child_reaper(void)
{
    if (pthread_mutex_unlock(&child_reaper.lock))
        abort();
}

static void signal_child_reaper(void)
{
    if (pthread_cond_signal(&child_reaper.ready))
        abort();
}

static void *finish_child_thread(WineChildLaunch *child, uint32_t exit_code)
{
#if CARAFE_ENABLE_ORCHESTRATOR
    wine_bridge_untrack_lock_wait_thread();
#endif
    lock_child_reaper();
    child->next_finished = child_reaper.finished;
    child_reaper.finished = child;
    signal_child_reaper();
    unlock_child_reaper();
    return UIntToPtr(exit_code);
}

BOOL wine_nx_runtime_exit_guest_thread(NTSTATUS exit_code)
{
    if (!active_child || !child_executing)
        return FALSE;
    wine_nx_fex_exception_detach();
    pthread_exit(finish_child_thread(active_child, (ULONG)exit_code));
}

static void stop_idle_child_reaper(void)
{
    lock_child_reaper();
    if (!child_reaper.started || child_reaper.stopping || child_reaper.running) {
        unlock_child_reaper();
        return;
    }
    child_reaper.stopping = true;
    signal_child_reaper();
    unlock_child_reaper();
    if (pthread_join(child_reaper.thread, NULL))
        abort();
    lock_child_reaper();
    child_reaper.started = false;
    child_reaper.stopping = false;
    unlock_child_reaper();
}

BOOL wine_nx_runtime_exit_guest_child(HANDLE handle, NTSTATUS exit_code, NTSTATUS *out_status)
{
    WineChildLaunch *child = current_child();
    if (!child || (!child_executing && !worker_connection)) {
        if (handle == NtCurrentProcess())
            stop_idle_child_reaper();
        return FALSE;
    }
    uint32_t thread_id = worker_child ? worker_connection->thread_id : child->client.thread_id;
    if (!handle) {
        *out_status = (NTSTATUS)wine_bridge_runtime_to_ntstatus(processes_guest_process_terminate_others(
            child->runtime, child->client.process_id, thread_id, exit_code));
        return TRUE;
    }
    *out_status = (NTSTATUS)wine_bridge_runtime_to_ntstatus(processes_guest_process_begin_exit(
        child->runtime, child->client.process_id, thread_id, exit_code));
    if (*out_status != STATUS_SUCCESS)
        return TRUE;
    if (worker_child) {
        *out_status = NtTerminateThread(GetCurrentThread(), exit_code);
        return TRUE;
    }
    return wine_nx_runtime_exit_guest_thread(exit_code);
}

void *wine_nx_runtime_child_exception_dispatcher(void)
{
    WineChildLaunch *child = current_child();
    return child ? child->exception_dispatcher : NULL;
}

void wine_nx_runtime_child_checkpoint(void)
{
    WineChildLaunch *child = active_child;
    if (!child || !child_executing)
        return;
    uint32_t exit_code;
    RuntimeStatus status = processes_guest_thread_wait_until_runnable(child->runtime, child->client.thread_id, &exit_code);
    if (status == RUNTIME_STATUS_PERMISSION_DENIED) {
        NTSTATUS exit_status;
        wine_nx_runtime_exit_guest_child(NtCurrentProcess(), (NTSTATUS)exit_code, &exit_status);
    }
}

static void *run_child_thread(void *argument)
{
    WineChildLaunch *child = argument;
    child->worker = pthread_self();
    uint32_t exit_code = 0;
    RuntimeStatus status = processes_guest_thread_wait_until_runnable(child->runtime, child->client.thread_id, &exit_code);
    if (status != RUNTIME_STATUS_OK)
        return finish_child_thread(child, status == RUNTIME_STATUS_PERMISSION_DENIED ?
                                   exit_code : wine_bridge_runtime_to_ntstatus(status));
    NTSTATUS bound = bind_child_thread(child);
    if (!NT_SUCCESS(bound))
        return finish_child_thread(child, (ULONG)bound);
    wine_nx_set_active_pe_teb(child->thread->teb);
    horizon_pin_current_thread(0);
#if CARAFE_ENABLE_ORCHESTRATOR
    wine_bridge_track_lock_wait_thread(child->runtime, child->connection->process, true);
#endif
    child_executing = true;
    horizon_trace("[CHILD] enter PE %p pid=%u", child->entry, child->client.process_id);
    status = wine_bridge_fex_enter(child->runtime, child->connection->process, (uintptr_t)child->entry);
    wine_nx_fex_exception_detach();
    return finish_child_thread(child, wine_bridge_runtime_to_ntstatus(status));
}

static void *reap_child_threads(void *argument)
{
    (void)argument;
    for (;;) {
        lock_child_reaper();
        while (!child_reaper.finished && !child_reaper.stopping)
            if (pthread_cond_wait(&child_reaper.ready, &child_reaper.lock))
                abort();
        WineChildLaunch *child = child_reaper.finished;
        if (child)
            child_reaper.finished = child->next_finished;
        unlock_child_reaper();
        if (!child)
            return NULL;
        void *result;
        if (pthread_join(child->worker, &result))
            abort();
        lock_child_reaper();
        while (child->workers) {
            if (pthread_cond_wait(&child_reaper.ready, &child_reaper.lock))
                abort();
        }
        --child_reaper.running;
        unlock_child_reaper();
        release_child_thread(child, PtrToUlong(result), true);
    }
}

static NTSTATUS start_child_thread(WineChildLaunch *child)
{
    pthread_attr_t attributes;
    int error = pthread_attr_init(&attributes);
    if (error)
        return STATUS_NO_MEMORY;
    error = pthread_attr_setstacksize(&attributes, kernel_stack_size);
    lock_child_reaper();
    if (!error && !child_reaper.started) {
        error = pthread_create(&child_reaper.thread, NULL, reap_child_threads, NULL);
        child_reaper.started = !error;
    }
    if (!error && !child_reaper.stopping) {
        pthread_t worker;
        error = pthread_create(&worker, &attributes, run_child_thread, child);
        if (!error)
            ++child_reaper.running;
    } else if (!error) {
        error = EBUSY;
    }
    unlock_child_reaper();
    pthread_attr_destroy(&attributes);
    return error == EBUSY ? STATUS_PROCESS_IS_TERMINATING : error ? STATUS_NO_MEMORY : STATUS_SUCCESS;
}

static size_t child_parameter_string_capacity(const UNICODE_STRING *string)
{
    size_t terminated_size = (size_t)string->Length + sizeof(WCHAR);
    return string->MaximumLength > terminated_size ? string->MaximumLength : terminated_size;
}

static NTSTATUS clone_child_parameters(const RTL_USER_PROCESS_PARAMETERS *source,
                                       RTL_USER_PROCESS_PARAMETERS **out_parameters)
{
    static const size_t string_offsets[] = {
        offsetof(RTL_USER_PROCESS_PARAMETERS, CurrentDirectory.DosPath), offsetof(RTL_USER_PROCESS_PARAMETERS, DllPath),
        offsetof(RTL_USER_PROCESS_PARAMETERS, ImagePathName), offsetof(RTL_USER_PROCESS_PARAMETERS, CommandLine),
        offsetof(RTL_USER_PROCESS_PARAMETERS, WindowTitle), offsetof(RTL_USER_PROCESS_PARAMETERS, Desktop),
        offsetof(RTL_USER_PROCESS_PARAMETERS, ShellInfo), offsetof(RTL_USER_PROCESS_PARAMETERS, RuntimeInfo)
    };
    size_t size = sizeof(*source);
    for (size_t index = 0; index < ARRAY_SIZE(string_offsets); ++index) {
        const UNICODE_STRING *string = (const void *)((const char *)source + string_offsets[index]);
        if (string->Length % sizeof(WCHAR) || string->MaximumLength % sizeof(WCHAR) ||
            string->Length > string->MaximumLength ||
            (string->Length && !string->Buffer) || string->Length > USHRT_MAX - sizeof(WCHAR))
            return STATUS_INVALID_PARAMETER;
        size += child_parameter_string_capacity(string);
    }
    if ((source->EnvironmentSize && !source->Environment) || source->EnvironmentSize > UINT32_MAX - size)
        return STATUS_INVALID_PARAMETER;
    size += source->EnvironmentSize;
    SIZE_T mapped_size = size;
    RTL_USER_PROCESS_PARAMETERS *parameters = NULL;
    NTSTATUS status = NtAllocateVirtualMemory(NtCurrentProcess(), (void **)&parameters, 0, &mapped_size,
                                               MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!NT_SUCCESS(status))
        return status;
    *parameters = *source;
    parameters->Size = (ULONG)size;
    parameters->AllocationSize = (ULONG)mapped_size;
    parameters->CurrentDirectory.Handle = NULL;
    parameters->PackageDependencyData = NULL;
    memset(parameters->DLCurrentDirectory, 0, sizeof(parameters->DLCurrentDirectory));
    WCHAR *cursor = (WCHAR *)(parameters + 1);
    for (size_t index = 0; index < ARRAY_SIZE(string_offsets); ++index) {
        UNICODE_STRING *string = (void *)((char *)parameters + string_offsets[index]);
        const WCHAR *input = string->Buffer;
        if (input && !(source->Flags & PROCESS_PARAMS_FLAG_NORMALIZED))
            input = (const void *)((const char *)source + (uintptr_t)input);
        if (input)
            set_parameter_string_capacity(&cursor, string, input, string->Length / sizeof(WCHAR),
                                          child_parameter_string_capacity(string) / sizeof(WCHAR));
    }
    parameters->Flags |= PROCESS_PARAMS_FLAG_NORMALIZED;
    parameters->Environment = source->EnvironmentSize ? cursor : NULL;
    if (source->EnvironmentSize)
        memcpy(cursor, source->Environment, source->EnvironmentSize);
    *out_parameters = parameters;
    return STATUS_SUCCESS;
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
    bootstrap_machine = GUEST_MACHINE_X86;
    NTSTATUS status = wine_nx_virtual_alloc_shared_wow64_teb(bootstrap, processes_guest_process_id(parent->process));
    if (!status && pthread_setspecific(thread_data_key, bootstrap))
        status = STATUS_NO_MEMORY;
    HMODULE native = NULL, guest = NULL, cpu_module = NULL;
    void *initialize_thread = NULL, *initialize_process = NULL;
    SIZE_T size = 0;
    TEB *teb = bootstrap->teb;
    if (!status) {
        RTL_USER_PROCESS_PARAMETERS *parameters;
        status = clone_child_parameters(previous_teb->Peb->ProcessParameters, &parameters);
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
    bootstrap_machine = 0;
    wine_nx_virtual_bind_child(0, previous_wow_limit);
    wine_nx_set_active_pe_teb(previous_active_teb);
    return status;
}

static NTSTATUS ensure_child_wow64(WineBridgeConnection *parent)
{
    if (pthread_mutex_lock(&wow64_loader_lock))
        return STATUS_UNSUCCESSFUL;
    NTSTATUS status = prepare_shared_wow64_loader(parent);
    if (pthread_mutex_unlock(&wow64_loader_lock))
        abort();
    return status;
}

static NTSTATUS prepare_child_ntdll(WineChildLaunch *child)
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

static NTSTATUS map_child_image(WineChildLaunch *child, const char *path, const UNICODE_STRING *name,
                                SECTION_IMAGE_INFORMATION *image_info, HMODULE *out_module)
{
    HANDLE section;
    NTSTATUS status = open_image_section(path, name, &section);
    if (status)
        return status;
    status = NtQuerySection(section, SectionImageInformation, image_info, sizeof(*image_info), NULL);
    SIZE_T size = 0;
    if (!status)
        status = NtMapViewOfSection(section, NtCurrentProcess(), (void **)out_module, child->wow_limit, 0,
                                    NULL, &size, ViewShare, 0, PAGE_EXECUTE_READ);
    NTSTATUS closed = NtClose(section);
    if (!NT_SUCCESS(status) || !*out_module)
        return status ? status : STATUS_INVALID_ADDRESS;
    if (closed)
        return closed;
    const IMAGE_DOS_HEADER *dos = (const void *)*out_module;
    if (size < sizeof(*dos) || dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < (LONG)sizeof(*dos) ||
        (SIZE_T)dos->e_lfanew > size || size - dos->e_lfanew < sizeof(IMAGE_NT_HEADERS32))
        return STATUS_INVALID_IMAGE_FORMAT;
    const IMAGE_NT_HEADERS32 *headers = (const void *)((const char *)*out_module + dos->e_lfanew);
    if (headers->Signature != IMAGE_NT_SIGNATURE || headers->OptionalHeader.AddressOfEntryPoint >= size ||
        (status == STATUS_IMAGE_NOT_AT_BASE && (headers->FileHeader.Characteristics & IMAGE_FILE_RELOCS_STRIPPED)))
        return STATUS_INVALID_IMAGE_FORMAT;
    child->entry = (char *)*out_module + headers->OptionalHeader.AddressOfEntryPoint;
    if (child->mode == GUEST_EXECUTION_WOW64_X86)
        child->wow64_bootstrap_images[0] = (MemoryView){(uintptr_t)*out_module, size};
    image_info->TransferAddress = child->entry;
    return STATUS_SUCCESS;
}

static NTSTATUS prepare_child_bootstrap(WineChildLaunch *child, const char *path, const UNICODE_STRING *name,
                                       const RTL_USER_PROCESS_PARAMETERS *source_parameters, bool inherit_handles)
{
    WineBridgeConnection *parent_connection = wine_bridge_current_connection();
    WineChildLaunch *parent_child = active_child;
    struct thread_data *parent_thread = get_thread_data();
    NTSTATUS status = bind_child_thread(child);
    SECTION_IMAGE_INFORMATION *image_info = &child->image_info;
    HMODULE module = NULL;
    if (!status) {
        child->thread = virtual_alloc_thread_data();
        status = child->thread ? bind_child_thread(child) : STATUS_NO_MEMORY;
    }
    if (!status)
        status = wine_nx_virtual_alloc_child_teb(child->thread, child->client.thread_id, child->wow_limit != 0);
    if (!status)
        status = map_child_image(child, path, name, image_info, &module);
    if (!status) {
        RTL_USER_PROCESS_PARAMETERS *parameters;
        status = clone_child_parameters(source_parameters, &parameters);
        if (!status) {
            if (!inherit_handles)
                parameters->hStdInput = parameters->hStdOutput = parameters->hStdError = NULL;
            TEB *teb = child->thread->teb;
            get_teb_data(child->thread)->syscall_table = KeServiceDescriptorTable;
            status = wine_nx_init_child_peb(teb, parameters, module, image_info);
            if (!status)
                status = init_thread_stack(teb, child->wow_limit, image_info->MaximumStackSize,
                                           image_info->CommittedStackSize);
            if (!status)
                status = prepare_child_ntdll(child);
            if (!status)
                status = (NTSTATUS)wine_bridge_runtime_to_ntstatus(publish_bootstrap(child->runtime, teb,
                                                                                   (uintptr_t)child->entry));
        }
    }
    if (pthread_setspecific(thread_data_key, parent_thread))
        abort();
    active_child = parent_child;
    bind_child_memory(current_child());
    carafe_wine_restore_guest_vm(parent_connection);
    return status;
}

static RuntimeStatus bind_child_process(WineBridgeConnection *parent, uint32_t child_id, GuestProcess *child)
{
    RuntimeStatus status = registry_bind_guest(parent->runtime, child, session_registry);
    if (status != RUNTIME_STATUS_OK)
        return status;
    return processes_guest_process_id(child) == child_id ?
        bind_guest_io(parent->runtime, child) : RUNTIME_STATUS_INVALID_ARGUMENT;
}

static RuntimeStatus inherit_child_handles(WineBridgeConnection *parent, GuestProcess *child,
                                           const uint32_t *cookies, size_t count)
{
    if (!wine_bridge_protocol_inherit_handles)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    return wine_bridge_protocol_inherit_handles(parent->process, child, cookies, count);
}

static RuntimeStatus connect_child(WineBridgeConnection *parent, WineChildLaunch *child,
                                   ULONG process_flags, const obj_handle_t *cookies, size_t count,
                                   ACCESS_MASK thread_access, GuestObjectHandle *thread)
{
    GuestProcess *process;
    ServerObject *reference;
    const uint32_t child_id = child->client.process_id;
    RuntimeStatus status = processes_guest_process_reference(parent->runtime, child_id, GUEST_CURRENT_PROCESS_HANDLE,
                                                              &process, &reference);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = bind_child_process(parent, child_id, process);
    if (status == RUNTIME_STATUS_OK && (process_flags & GUEST_PROCESS_INHERIT_HANDLES))
        status = inherit_child_handles(parent, process, cookies, count);
    server_object_release(reference);
    if (status != RUNTIME_STATUS_OK)
        return status;
    const GuestThreadCreateInfo creation = {.access = thread_access, .suspended = true};
    status = processes_guest_thread_create(parent->runtime, processes_guest_process_id(parent->process), child_id,
                                           &creation, thread);
    child->client.thread_id = thread->id;
    if (status == RUNTIME_STATUS_OK)
        status = wine_bridge_connect(parent->runtime, child_id, GUEST_CURRENT_PROCESS_HANDLE, thread->id,
                                     &child->connection);
    return status;
}

NTSTATUS wine_nx_runtime_spawn_guest_child(const char *unix_path, const UNICODE_STRING *name, USHORT machine,
                                          RTL_USER_PROCESS_PARAMETERS *parameters, ACCESS_MASK process_access,
                                          ACCESS_MASK thread_access, ULONG process_flags, ULONG thread_flags,
                                          const obj_handle_t *cookies, size_t count, HANDLE *process_out,
                                          HANDLE *thread_out, ULONG *pid_out, ULONG *tid_out)
{
    WineBridgeConnection *parent = wine_bridge_current_connection();
    if (!parent || !unix_path || !name || !parameters || !process_out || !thread_out || !pid_out || !tid_out ||
        (count && !cookies))
        return STATUS_INVALID_PARAMETER;
    if ((machine != GUEST_MACHINE_X86 && machine != GUEST_MACHINE_X64 && machine != GUEST_MACHINE_ARM64EC) ||
        (thread_flags & ~THREAD_CREATE_FLAGS_CREATE_SUSPENDED) || !wine_nx_fex_active)
        return STATUS_NOT_SUPPORTED;
    GuestMachine actual_machine;
    GuestExecutionMode mode;
    NTSTATUS status = read_guest_machine(unix_path, &actual_machine, &mode);
    if (status)
        return status;
    if (mode == GUEST_EXECUTION_NATIVE_ARM64)
        return STATUS_NOT_SUPPORTED;
    if ((machine == GUEST_MACHINE_X86) != (mode == GUEST_EXECUTION_WOW64_X86))
        return STATUS_IMAGE_MACHINE_TYPE_MISMATCH;
    if (mode == GUEST_EXECUTION_WOW64_X86) {
        status = ensure_child_wow64(parent);
        if (status)
            return status;
    }
    WineChildLaunch *child = calloc(1, sizeof(*child));
    if (!child)
        return STATUS_NO_MEMORY;
    RuntimeContext *runtime = parent->runtime;
    WireFrame frame = {.connection = parent};
    const uint32_t parent_id = wire_pid(&frame);
    const ULONG_PTR wow_limit = mode == GUEST_EXECUTION_WOW64_X86 ? WOW64_USER_ADDRESS_END : 0;
    const GuestProcessCreateInfo creation = {.image_machine = actual_machine, .access = process_access,
                                             .image_name = name->Buffer, .image_name_bytes = name->Length,
                                             .wow64_address_limit = wow_limit ? wow_limit + 1 : 0};
    GuestObjectHandle process, thread = {0};
    RuntimeStatus result = processes_guest_process_create(runtime, parent_id, &creation, &process);
    if (result != RUNTIME_STATUS_OK) {
        free(child);
        return (NTSTATUS)wine_bridge_runtime_to_ntstatus(result);
    }
    *child = (WineChildLaunch){.runtime = runtime, .client.process_id = process.id, .mode = mode,
        .machine = mode == GUEST_EXECUTION_ARM64EC_X64 ? GUEST_MACHINE_X64 : actual_machine, .wow_limit = wow_limit};
    result = connect_child(parent, child, process_flags, cookies, count, thread_access, &thread);
    status = (NTSTATUS)wine_bridge_runtime_to_ntstatus(result);
    if (!status)
        status = prepare_child_bootstrap(child, unix_path, name, parameters,
                                         (process_flags & GUEST_PROCESS_INHERIT_HANDLES) != 0);
    uint32_t process_cookie = 0, thread_cookie = 0;
    if (!status)
        status = (NTSTATUS)wine_bridge_runtime_to_ntstatus(wire_publish(&frame, (WireHandle){
            .kind = WIRE_HANDLE_PROCESS, .native = process.handle, .identity = process.id}, false, &process_cookie));
    if (!status)
        status = (NTSTATUS)wine_bridge_runtime_to_ntstatus(wire_publish(&frame, (WireHandle){
            .kind = WIRE_HANDLE_THREAD, .native = thread.handle, .identity = thread.id}, false, &thread_cookie));
    bool armed = false;
    if (!status) {
        result = processes_guest_process_arm(runtime, process.id);
        armed = result == RUNTIME_STATUS_OK;
        status = (NTSTATUS)wine_bridge_runtime_to_ntstatus(result);
    }
    if (!status) {
        status = start_child_thread(child);
        if (!status)
            child = NULL;
    }
    if (!status && !(thread_flags & THREAD_CREATE_FLAGS_CREATE_SUSPENDED)) {
        uint32_t previous;
        status = (NTSTATUS)wine_bridge_runtime_to_ntstatus(processes_guest_thread_resume(runtime, thread.id, &previous));
    }
    if (status) {
        horizon_trace("[CHILD] prepare startup: %08x", (unsigned int)status);
        if (child)
            release_child_thread(child, (ULONG)status, armed);
        else
            check_child_cleanup(processes_guest_thread_terminate(runtime, thread.id, (ULONG)status));
        WireHandle removed;
        if (thread_cookie)
            check_child_cleanup(wire_remove(&frame, thread_cookie, WIRE_HANDLE_THREAD, &removed));
        if (process_cookie)
            check_child_cleanup(wire_remove(&frame, process_cookie, WIRE_HANDLE_PROCESS, &removed));
        if (thread.handle)
            check_child_cleanup(processes_handle_close(runtime, parent_id, thread.handle));
        check_child_cleanup(processes_handle_close(runtime, parent_id, process.handle));
        return status;
    }
    *process_out = wine_server_ptr_handle(process_cookie);
    *thread_out = wine_server_ptr_handle(thread_cookie);
    *pid_out = process.id;
    *tid_out = thread.id;
    return STATUS_SUCCESS;
}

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
    horizon_trace("[BOOT] Wine virtual_init");
    RuntimeStatus status = logging_flush(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    virtual_init();
    horizon_trace("[BOOT] Wine virtual_alloc_first_thread_data");
    status = logging_flush(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    struct thread_data *thread = virtual_alloc_first_thread_data();
    horizon_trace("[BOOT] Wine server_init_process");
    status = logging_flush(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    server_init_process(thread);
    horizon_trace("[BOOT] Wine init_environment");
    status = logging_flush(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    init_environment();
    NTSTATUS nt_status = map_guest_image(path, &nt_name, machine);
    if (nt_status != STATUS_SUCCESS)
        return report_startup_status("map main image", nt_status);
    main_image_info.Machine = wine_machine;
    nt_status = wine_nx_virtual_alloc_first_teb();
    if (nt_status != STATUS_SUCCESS)
        return report_startup_status("allocate initial TEB/PEB", nt_status);
    TEB *teb = thread->teb;
    horizon_trace("[BOOT] initial TEB %p PEB %p", teb, teb->Peb);
    wine_nx_set_active_pe_teb(teb);
    init_cpu_info();
    status = configure_peb(launch, teb, nt_name.Buffer + PE_NT_PREFIX_LENGTH);
    horizon_trace("[BOOT] configure initial PEB: %s", runtime_status_to_string(status));
    if (status != RUNTIME_STATUS_OK)
        return status;
    get_teb_data(thread)->syscall_table = KeServiceDescriptorTable;
    int clock_error = carafe_wine_start_user_shared_data_clock();
    if (clock_error) {
        horizon_trace("[BOOT] shared data clock start: %d", clock_error);
        return clock_error == ENOMEM || clock_error == EAGAIN ? RUNTIME_STATUS_OUT_OF_MEMORY : RUNTIME_STATUS_IO_ERROR;
    }
    if (mode == GUEST_EXECUTION_WOW64_X86) {
        nt_status = prepare_wow64(teb, &nt_name);
    } else if (mode == GUEST_EXECUTION_ARM64EC_X64) {
        nt_status = prepare_arm64ec(teb);
    } else {
        nt_status = wine_nx_loader_bootstrap(&nt_name);
        if (NT_SUCCESS(nt_status))
            nt_status = wine_nx_loader_fixup_main_imports();
        if (NT_SUCCESS(nt_status))
            nt_status = wine_nx_loader_attach_main();
    }
    if (nt_status != STATUS_SUCCESS)
        return report_startup_status("prepare PE loader", nt_status);
    status = publish_bootstrap(launch->runtime, teb, (uintptr_t)main_image_info.TransferAddress);
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (mode == GUEST_EXECUTION_WOW64_X86)
        wine_nx_wow64_thread_start = start_x86_thread;
    horizon_pin_current_thread(0);
#if CARAFE_ENABLE_ORCHESTRATOR
    wine_bridge_track_lock_wait_thread(launch->runtime, wine_bridge_current_process(), true);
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
        return report_startup_status("complete initial process", nt_status);
    wine_bridge_present_loading(launch->runtime, false, true);
    horizon_trace("[BOOT] enter PE %p", main_image_info.TransferAddress);
    if (mode != GUEST_EXECUTION_NATIVE_ARM64)
        return wine_bridge_fex_enter(launch->runtime, wine_bridge_current_process(),
                                     (uintptr_t)main_image_info.TransferAddress);
    signal_start_thread(main_image_info.TransferAddress, teb->Peb, teb);
}

static bool ensure_directory(const char *path)
{
    if (mkdir(path, RUNTIME_DIRECTORY_PERMISSIONS) == 0)
        return true;
    struct stat information;
    return errno == EEXIST && stat(path, &information) == 0 && S_ISDIR(information.st_mode);
}

static RuntimeStatus prepare_wine_profile(void)
{
    static const char *const directories[] = {
        "save:/switch", "save:/switch/wine", SWITCH_WINE_SAVE_HIVES, SWITCH_WINE_DRIVE_C,
        SWITCH_WINE_DRIVE_C "/windows", SWITCH_WINE_DRIVE_C "/windows/temp",
        SWITCH_WINE_DRIVE_C "/ProgramData", SWITCH_WINE_DRIVE_C "/users",
        SWITCH_WINE_DRIVE_C "/users/Public", SWITCH_WINE_DRIVE_C "/users/Public/Documents",
        SWITCH_WINE_USER_HOME, SWITCH_WINE_USER_HOME "/AppData", SWITCH_WINE_USER_HOME "/AppData/Local",
        SWITCH_WINE_USER_HOME "/AppData/LocalLow", SWITCH_WINE_USER_HOME "/AppData/Roaming",
        SWITCH_WINE_USER_HOME "/Desktop", SWITCH_WINE_USER_HOME "/Documents", SWITCH_WINE_USER_HOME "/Downloads",
        SWITCH_WINE_USER_HOME "/Music", SWITCH_WINE_USER_HOME "/Pictures", SWITCH_WINE_USER_HOME "/Saved Games",
        SWITCH_WINE_USER_HOME "/Videos"
    };
    for (size_t index = 0; index < ARRAY_SIZE(directories); ++index) {
        if (!ensure_directory(directories[index])) {
            horizon_trace("[BOOT] cannot prepare Windows profile directory: %s", directories[index]);
            return RUNTIME_STATUS_IO_ERROR;
        }
    }
    return file_system_commit_title_save();
}

static RuntimeStatus open_runtime_log(RuntimeContext *runtime)
{
    static const char *const directories[] = {
        "sdmc:/switch", "sdmc:/switch/wine"
    };
    for (size_t index = 0; index < ARRAY_SIZE(directories); ++index)
        if (!ensure_directory(directories[index]))
            return RUNTIME_STATUS_IO_ERROR;

    uint64_t program_id = 0;
    char directory[FILE_SYSTEM_PATH_CAPACITY];
    if (R_SUCCEEDED(svcGetInfo(&program_id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0)) && program_id) {
        int length = snprintf(directory, sizeof(directory), "%s/%016" PRIx64, title_directory, program_id);
        if (length < 0 || (size_t)length > sizeof(directory) - sizeof("/logs"))
            return RUNTIME_STATUS_LIMIT_REACHED;
        if (!ensure_directory(title_directory) || !ensure_directory(directory))
            return RUNTIME_STATUS_IO_ERROR;
        memcpy(directory + length, "/logs", sizeof("/logs"));
    } else {
        memcpy(directory, standalone_log_directory, sizeof(standalone_log_directory));
    }
    if (!ensure_directory(directory))
        return RUNTIME_STATUS_IO_ERROR;
    char path[FILE_SYSTEM_PATH_CAPACITY];
    int length = snprintf(path, sizeof(path), "%s/%s", directory, runtime_log_name);
    if (length < 0 || (size_t)length >= sizeof(path))
        return RUNTIME_STATUS_LIMIT_REACHED;
    return logging_open(runtime, path, 0);
}

static RuntimeStatus run_frontend(void *context, const WineFrontendLaunch *launch)
{
    (void)context;
    RuntimeStatus status = wine_frontend_apply_compatibility_environment(launch->config);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = open_runtime_log(launch->runtime);
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = file_system_mount_title_save(true);
    if (status != RUNTIME_STATUS_OK) {
        horizon_trace("[FAIL] cannot mount title save: %s", runtime_status_to_string(status));
        return status;
    }
    status = wine_bridge_display_settings_start(launch->runtime, launch->config);
    if (status != RUNTIME_STATUS_OK)
        return status;
#if CARAFE_ENABLE_CONFIG
    if (launch->config) {
        const char *large_pages = config_option(launch->config, "large-pages");
        if (large_pages && setenv("CARAFE_LARGE_GUEST_PAGES", large_pages, 1))
            return RUNTIME_STATUS_IO_ERROR;
    }
#endif
    wine_bridge_present_loading(launch->runtime, true, false);
    if (!launch->argc || !launch->argv[0][0]) {
        horizon_trace("[BOOT] no guest executable in carafe.json or loader arguments");
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    char packaged[FILE_SYSTEM_PATH_CAPACITY];
    const char *path = resolve_guest_path(launch->argv[0], packaged, sizeof(packaged));
    horizon_trace("[BOOT] guest %s", path);
    GuestMachine machine;
    GuestExecutionMode mode;
    NTSTATUS image_status = read_guest_machine(path, &machine, &mode);
    if (image_status != STATUS_SUCCESS)
        return report_startup_status("read guest PE header", image_status);
    horizon_trace("[BOOT] PE machine %04x", (unsigned int)machine);
    WCHAR name[FILE_SYSTEM_PATH_CAPACITY];
    if (!guest_nt_path(path, name, ARRAY_SIZE(name)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    UNICODE_STRING nt_name;
    init_unicode_string(&nt_name, name);
    status = prepare_wine_profile();
    if (status != RUNTIME_STATUS_OK)
        return status;
    GuestObjectHandle process = {0}, thread = {0};
    WineBridgeConnection *connection = NULL;
    status = connect_root(launch->runtime, machine, &nt_name, &process, &thread, &connection);
    if (status == RUNTIME_STATUS_OK) {
        wine_bridge_present_loading(launch->runtime, false, false);
        status = launch_wine(launch, path, nt_name, machine, mode);
    }
#if CARAFE_ENABLE_ORCHESTRATOR
    wine_bridge_untrack_lock_wait_thread();
#endif
    stop_idle_child_reaper();
    int clock_error = carafe_wine_stop_user_shared_data_clock();
    if (clock_error) {
        horizon_trace("[BOOT] shared data clock stop: %d", clock_error);
        if (status == RUNTIME_STATUS_OK)
            status = RUNTIME_STATUS_IO_ERROR;
    }
    if (wine_nx_fex_active) {
        wine_nx_fex_active = 0;
        wine_nx_fex_exception_detach();
    }
    wine_nx_wow64_thread_start = NULL;
    wow64_initialize_thread = NULL;
    wow64_initialize_shared_process = NULL;
    wow64_native_ntdll = NULL;
    wow64_cpu_module = NULL;
    wow64_loader_peb = NULL;
    wow64_loader_thread = NULL;
    registry_store_release(session_registry);
    session_registry = NULL;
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
        horizon_trace("[BOOT] startup ended: %s", runtime_status_to_string(status));
    return status;
}

static void shutdown_frontend(void *context, const WineFrontendLaunch *launch)
{
    (void)context;
    wine_bridge_display_settings_stop(launch->runtime);
}

const WineFrontendOps *wine_bridge_linked_frontend(void)
{
    static const WineFrontendOps operations = {.run = run_frontend, .shutdown = shutdown_frontend};
    return &operations;
}
