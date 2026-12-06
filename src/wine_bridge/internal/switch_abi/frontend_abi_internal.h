#ifndef CARAFE_FRONTEND_ABI_INTERNAL_H
#define CARAFE_FRONTEND_ABI_INTERNAL_H

#include <pthread.h>

#include <ntstatus.h>
#define WIN32_NO_STATUS
#include <windef.h>
#include <winbase.h>
#include <winternl.h>
#include <../dlls/ntdll/unix/horizon_mman.h>
#include <../dlls/ntdll/unix/unix_private.h>

#include "../wine_bridge_internal.h"
#include "frontend_runtime_log.h"

#undef far

enum { PE_NT_PREFIX_LENGTH = 4, WOW64_USER_ADDRESS_END = 0x7fffffff, WOW64_BOOTSTRAP_IMAGE_COUNT = 2 };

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

__attribute__((visibility("hidden")))
RuntimeStatus wine_frontend_report_startup_status(const char *step, NTSTATUS status);
__attribute__((visibility("hidden")))
const char *wine_frontend_resolve_guest_path(const char *path, char *buffer, size_t capacity);
__attribute__((visibility("hidden")))
NTSTATUS wine_frontend_read_guest_machine(const char *path, GuestMachine *machine, GuestExecutionMode *mode);
__attribute__((visibility("hidden")))
RuntimeStatus wine_frontend_bind_root_registry(RuntimeContext *runtime, GuestProcess *guest);
__attribute__((visibility("hidden")))
RuntimeStatus wine_frontend_prepare_wine_profile(void);
__attribute__((visibility("hidden")))
RuntimeStatus wine_frontend_open_runtime_log(RuntimeContext *runtime);
__attribute__((visibility("hidden")))
bool wine_frontend_guest_nt_path(const char *path, WCHAR *buffer, size_t capacity);
__attribute__((visibility("hidden")))
RuntimeStatus wine_frontend_configure_peb(const WineFrontendLaunch *launch, TEB *teb, const WCHAR *path);
__attribute__((visibility("hidden")))
RuntimeStatus wine_frontend_publish_bootstrap(RuntimeContext *runtime, TEB *teb, uintptr_t entry);
__attribute__((visibility("hidden")))
NTSTATUS wine_frontend_clone_child_parameters(const RTL_USER_PROCESS_PARAMETERS *source,
                                              RTL_USER_PROCESS_PARAMETERS **out_parameters);
__attribute__((visibility("hidden")))
uint64_t wine_frontend_switch_fex_memory_context(void *bridge, uint64_t context_id);
__attribute__((visibility("hidden")))
void wine_frontend_check_child_cleanup(RuntimeStatus status);
__attribute__((visibility("hidden")))
void wine_frontend_release_child_thread(WineChildLaunch *child, uint32_t exit_code, bool armed);
__attribute__((visibility("hidden")))
void wine_frontend_stop_idle_child_reaper(void);
__attribute__((visibility("hidden")))
NTSTATUS wine_frontend_start_child_thread(WineChildLaunch *child);
__attribute__((visibility("hidden")))
NTSTATUS wine_frontend_prepare_child_bootstrap(WineChildLaunch *child, const char *path, const UNICODE_STRING *name,
                                               const RTL_USER_PROCESS_PARAMETERS *source_parameters,
                                               bool inherit_handles);
__attribute__((visibility("hidden")))
NTSTATUS wine_frontend_prepare_arm64ec(TEB *teb);
__attribute__((visibility("hidden")))
NTSTATUS wine_frontend_enter_x86_thread(BOOL suspend, TEB *teb);
__attribute__((visibility("hidden")))
NTSTATUS wine_frontend_prepare_wow64(TEB *teb, const UNICODE_STRING *name);
__attribute__((visibility("hidden")))
RuntimeStatus wine_frontend_initialize_shared_wow64(void *bridge);
__attribute__((visibility("hidden")))
NTSTATUS wine_frontend_notify_wow64_bootstrap_images(WineChildLaunch *child);
__attribute__((visibility("hidden")))
void wine_frontend_invalidate_wow64_bootstrap_images(WineChildLaunch *child);
__attribute__((visibility("hidden")))
NTSTATUS wine_frontend_ensure_child_wow64(WineBridgeConnection *parent);
__attribute__((visibility("hidden")))
NTSTATUS wine_frontend_prepare_child_ntdll(WineChildLaunch *child);
__attribute__((visibility("hidden")))
NTSTATUS wine_frontend_open_image_section(const char *path, const UNICODE_STRING *name, HANDLE *section);
__attribute__((visibility("hidden")))
NTSTATUS wine_frontend_map_image(const char *path, const UNICODE_STRING *name, ULONG_PTR limit,
                                 HMODULE *out_module, SIZE_T *out_size);
__attribute__((visibility("hidden")))
GuestMachine wine_frontend_bootstrap_machine(void);
__attribute__((visibility("hidden")))
void wine_frontend_set_bootstrap_machine(GuestMachine machine);
__attribute__((visibility("hidden")))
WineChildLaunch *wine_frontend_active_child(void);
__attribute__((visibility("hidden")))
WineChildLaunch *wine_frontend_worker_child(void);
__attribute__((visibility("hidden")))
void wine_frontend_enable_wow64_thread_start(void);
__attribute__((visibility("hidden")))
void wine_frontend_reset_wow64(void);
__attribute__((visibility("hidden")))
RuntimeStatus wine_frontend_bind_child_registry(RuntimeContext *runtime, GuestProcess *guest);
__attribute__((visibility("hidden")))
void wine_frontend_release_registry(void);
void wine_frontend_unlink_address_wait(void);
void wine_frontend_address_wait_checkpoint(WineBridgeConnection *connection);

__attribute__((visibility("hidden")))
RuntimeStatus wine_frontend_bind_guest_io(RuntimeContext *runtime, GuestProcess *guest);

extern int wine_nx_fex_active;
USHORT carafe_runtime_image_machine(void);

#endif
