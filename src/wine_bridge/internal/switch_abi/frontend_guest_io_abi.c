#include <switch/kernel/svc.h>
#include <switch/result.h>

#include "frontend_abi_internal.h"

#include "synchronization.h"
#include "../protocol_internal.h"

extern void horizon_lock_session_views(void);
extern void horizon_unlock_session_views(void);
extern void horizon_trace(const char *format, ...);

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

RuntimeStatus wine_frontend_bind_guest_io(RuntimeContext *runtime, GuestProcess *guest)
{
    static const AsyncDeliveryOps delivery = {
        .write_iosb = write_guest_io_status, .reset_event = reset_guest_io_event, .signal_event = signal_guest_io_event
    };
    return wine_bridge_bind_process(runtime, guest, &delivery, guest);
}
