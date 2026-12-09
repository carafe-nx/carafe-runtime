#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include "display_settings_abi.h"
#include "lock_wait_abi.h"
#include "thread_creation_abi.h"
#include <string.h>
#include "memory.h"

#include "frontend_abi_internal.h"

extern void wine_nx_virtual_bind_child(DWORD process_id, ULONG_PTR wow_limit);
extern ULONG_PTR wine_nx_virtual_current_wow_limit(void);
extern NTSTATUS wine_nx_virtual_alloc_child_teb(struct thread_data *thread, DWORD thread_id, BOOL wow64);
extern void wine_nx_virtual_release_child_views(struct thread_data *thread);
extern void wine_nx_free_process_classes(PEB *peb);
extern NTSTATUS wine_nx_init_child_peb(TEB *teb, RTL_USER_PROCESS_PARAMETERS *parameters, void *module,
                                      const SECTION_IMAGE_INFORMATION *image_info);
extern void wine_nx_set_active_pe_teb(TEB *teb);
extern void wine_nx_fex_exception_detach(void);
extern void horizon_pin_current_thread(ULONG_PTR requested_mask);
extern void horizon_lock_session_views(void);
extern void horizon_unlock_session_views(void);
extern void horizon_trace(const char *format, ...);
extern RuntimeStatus wine_bridge_attach_thread(uint32_t thread_id, WineBridgeConnection **out_connection)
    __attribute__((weak));
extern RuntimeStatus wine_bridge_finish_thread(WineBridgeConnection *connection, uint32_t exit_code)
    __attribute__((weak));
extern RuntimeStatus wine_bridge_cancel_thread(uint32_t thread_id, uint32_t exit_code)
    __attribute__((weak));
extern unsigned int wine_nx_join_exited_thread(struct thread_data *data);

typedef struct WineLiveChild {
    struct WineLiveChild *next;
    RuntimeContext *runtime;
    uint32_t process_id;
    bool stop_requested;
} WineLiveChild;

typedef struct WineChildReaper {
    pthread_mutex_t lock;
    pthread_cond_t ready;
    pthread_t thread;
    WineChildLaunch *finished;
    WineLiveChild *live;
    size_t running;
    bool started;
    bool stopping;
    bool accepting;
} WineChildReaper;

static WineChildReaper child_reaper = {.lock = PTHREAD_MUTEX_INITIALIZER, .ready = PTHREAD_COND_INITIALIZER};
static _Thread_local WineChildLaunch *active_child;
static _Thread_local WineChildLaunch *worker_child;

static _Thread_local bool child_executing;
static _Thread_local bool shared_wow64_vm;
static _Thread_local WineBridgeConnection *worker_connection;

static void lock_child_reaper(void);
static void unlock_child_reaper(void);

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
        wine_bridge_track_lock_wait_thread(worker_connection->runtime, worker_connection->process, thread_id, false);
#endif
    }
    return (NTSTATUS)wine_bridge_runtime_to_ntstatus(status);
}

void carafe_wine_finish_worker(NTSTATUS exit_code)
{
    wine_frontend_unlink_address_wait();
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

USHORT carafe_runtime_image_machine(void)
{
    WineChildLaunch *child = current_child();
    GuestMachine bootstrap = wine_frontend_bootstrap_machine();
    return bootstrap ? bootstrap : child ? child->machine : main_image_info.Machine;
}

const SECTION_IMAGE_INFORMATION *carafe_runtime_image_info(void)
{
    WineChildLaunch *child = current_child();
    return child ? &child->image_info : &main_image_info;
}

void carafe_runtime_worker_entry_points(void **loader, void **start)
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

uint64_t wine_frontend_switch_fex_memory_context(void *bridge, uint64_t context_id)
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
    return (DWORD)wine_frontend_switch_fex_memory_context(NULL, context_id);
}

void wine_frontend_check_child_cleanup(RuntimeStatus status)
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

void wine_frontend_release_child_thread(WineChildLaunch *child, uint32_t exit_code, bool armed)
{
    RuntimeContext *runtime = child->runtime;
    WineBridgeConnection *previous_connection = wine_bridge_current_connection();
    WineChildLaunch *previous_child = active_child;
    struct thread_data *previous_thread = get_thread_data();
    if (child->connection) {
        NTSTATUS status = bind_child_thread(child);
        if (status != STATUS_SUCCESS) {
            horizon_trace("[CHILD] bind teardown context: %08x", (unsigned int)status);
            abort();
        }
        wine_nx_join_exited_thread(child->last_worker);
        wine_frontend_invalidate_wow64_bootstrap_images(child);
        RuntimeStatus drained = translation_release_guest_jit(runtime, child->connection->process);
        if (drained != RUNTIME_STATUS_OK) {
            wine_frontend_check_child_cleanup(drained);
            abort();
        }
        if (child->thread && child->thread->teb)
            wine_nx_free_process_classes(child->thread->teb->Peb);
        wine_nx_virtual_release_child_views(child->thread);
        if (pthread_setspecific(thread_data_key, previous_thread))
            abort();
        active_child = previous_child;
        bind_child_memory(current_child());
        wine_frontend_check_child_cleanup(wine_bridge_disconnect(child->connection));
        wine_frontend_check_child_cleanup(wine_bridge_bind_current_connection(previous_connection));
    }
    if (child->client.thread_id)
        wine_frontend_check_child_cleanup(processes_guest_thread_exit(runtime, child->client.thread_id, exit_code));
    if (!armed)
        wine_frontend_check_child_cleanup(processes_guest_process_destroy_failed(runtime, child->client.process_id, exit_code));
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
    if (pthread_cond_broadcast(&child_reaper.ready))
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

BOOL carafe_runtime_exit_guest_thread(NTSTATUS exit_code)
{
    if (!active_child || !child_executing)
        return FALSE;
    wine_frontend_unlink_address_wait();
    wine_nx_fex_exception_detach();
    pthread_exit(finish_child_thread(active_child, (ULONG)exit_code));
}

void wine_frontend_open_child_launches(void)
{
    lock_child_reaper();
    if (child_reaper.started || child_reaper.running)
        abort();
    child_reaper.accepting = true;
    unlock_child_reaper();
}

void wine_frontend_drain_children(uint32_t exit_code)
{
    lock_child_reaper();
    while (child_reaper.stopping) {
        if (pthread_cond_wait(&child_reaper.ready, &child_reaper.lock))
            abort();
    }
    child_reaper.accepting = false;
    if (!child_reaper.started) {
        unlock_child_reaper();
        return;
    }
    child_reaper.stopping = true;
    for (;;) {
        WineLiveChild *child = child_reaper.live;
        while (child && child->stop_requested)
            child = child->next;
        if (!child)
            break;
        child->stop_requested = true;
        RuntimeContext *runtime = child->runtime;
        uint32_t process_id = child->process_id;
        unlock_child_reaper();
        RuntimeStatus status = processes_guest_process_begin_exit(runtime, process_id, 0, exit_code);
        if (status != RUNTIME_STATUS_NOT_FOUND)
            wine_frontend_check_child_cleanup(status);
        lock_child_reaper();
    }
    signal_child_reaper();
    unlock_child_reaper();
    if (pthread_join(child_reaper.thread, NULL))
        abort();
    lock_child_reaper();
    child_reaper.started = false;
    child_reaper.stopping = false;
    signal_child_reaper();
    unlock_child_reaper();
}

BOOL carafe_runtime_exit_guest_child(HANDLE handle, NTSTATUS exit_code, NTSTATUS *out_status)
{
    WineChildLaunch *child = current_child();
    if (!child || (!child_executing && !worker_connection)) {
        if (handle == NtCurrentProcess())
            wine_frontend_drain_children((uint32_t)exit_code);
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
    return carafe_runtime_exit_guest_thread(exit_code);
}

void *carafe_runtime_child_exception_dispatcher(void)
{
    WineChildLaunch *child = current_child();
    return child ? child->exception_dispatcher : NULL;
}

void carafe_runtime_child_checkpoint(void)
{
    WineChildLaunch *child = active_child;
    if (!child || !child_executing)
        return;
    uint32_t exit_code;
    RuntimeStatus status = processes_guest_thread_wait_until_runnable(child->runtime, child->client.thread_id, &exit_code);
    if (status == RUNTIME_STATUS_PERMISSION_DENIED) {
        NTSTATUS exit_status;
        carafe_runtime_exit_guest_child(NtCurrentProcess(), (NTSTATUS)exit_code, &exit_status);
    }
}

void wine_frontend_address_wait_checkpoint(WineBridgeConnection *connection)
{
    uint32_t exit_code;
    if (processes_guest_thread_wait_until_runnable(connection->runtime, connection->thread_id, &exit_code) !=
        RUNTIME_STATUS_PERMISSION_DENIED)
        return;
    if (connection == worker_connection) {
        extern void carafe_wine_exit_waiting_worker(NTSTATUS exit_code) __attribute__((noreturn));
        carafe_wine_exit_waiting_worker((NTSTATUS)exit_code);
    }
    (void)carafe_runtime_exit_guest_thread((NTSTATUS)exit_code);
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
    wine_bridge_track_lock_wait_thread(child->runtime, child->connection->process, child->client.thread_id, true);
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
        while (!child_reaper.finished && (!child_reaper.stopping || child_reaper.running))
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
        WineLiveChild **live = &child_reaper.live;
        while (*live && (*live)->process_id != child->client.process_id)
            live = &(*live)->next;
        if (!*live)
            abort();
        WineLiveChild *retired = *live;
        *live = retired->next;
        unlock_child_reaper();
        free(retired);
        wine_frontend_release_child_thread(child, PtrToUlong(result), true);
        lock_child_reaper();
        --child_reaper.running;
        unlock_child_reaper();
    }
}

static int try_start_child_thread(WineChildLaunch *child, WineLiveChild *live, const pthread_attr_t *attributes,
                                  bool *quota_exhausted)
{
    *quota_exhausted = false;
    if (!child_reaper.accepting || child_reaper.stopping)
        return EBUSY;
    if (!child_reaper.started) {
        int error = wine_bridge_try_thread_create(&child_reaper.thread, NULL, reap_child_threads, NULL, quota_exhausted);
        if (error)
            return error;
        child_reaper.started = true;
    }
    pthread_t worker;
    int error = wine_bridge_try_thread_create(&worker, attributes, run_child_thread, child, quota_exhausted);
    if (!error) {
        *live = (WineLiveChild){.next = child_reaper.live, .runtime = child->runtime,
                                .process_id = child->client.process_id};
        child_reaper.live = live;
        ++child_reaper.running;
    }
    return error;
}

NTSTATUS wine_frontend_start_child_thread(WineChildLaunch *child)
{
    WineLiveChild *live = calloc(1, sizeof(*live));
    if (!live)
        return STATUS_NO_MEMORY;
    pthread_attr_t attributes;
    int error = pthread_attr_init(&attributes);
    if (error) {
        free(live);
        return STATUS_NO_MEMORY;
    }
    error = pthread_attr_setstacksize(&attributes, kernel_stack_size);
    if (!error) {
        WineThreadCreationRetry retry = {0};
        bool quota_exhausted;
        do {
            lock_child_reaper();
            error = try_start_child_thread(child, live, &attributes, &quota_exhausted);
            unlock_child_reaper();
        } while (wine_bridge_wait_for_thread_slot(&retry, quota_exhausted));
        wine_bridge_report_thread_wait(&retry, !error);
    }
    pthread_attr_destroy(&attributes);
    if (error)
        free(live);
    return error == EBUSY ? STATUS_PROCESS_IS_TERMINATING : error ? STATUS_NO_MEMORY : STATUS_SUCCESS;
}

static NTSTATUS map_child_image(WineChildLaunch *child, const char *path, const UNICODE_STRING *name,
                                SECTION_IMAGE_INFORMATION *image_info, HMODULE *out_module)
{
    HANDLE section;
    NTSTATUS status = wine_frontend_open_image_section(path, name, &section);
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

NTSTATUS wine_frontend_prepare_child_bootstrap(WineChildLaunch *child, const char *path, const UNICODE_STRING *name,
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
        status = wine_frontend_clone_child_parameters(source_parameters, &parameters);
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
                status = wine_frontend_prepare_child_ntdll(child);
            if (!status)
                status = (NTSTATUS)wine_bridge_runtime_to_ntstatus(wine_frontend_publish_bootstrap(child->runtime, teb,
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


WineChildLaunch *wine_frontend_active_child(void)
{
    return active_child;
}

WineChildLaunch *wine_frontend_worker_child(void)
{
    return worker_child;
}
