#include <stdarg.h>
#include <string.h>

#include <switch/kernel/svc.h>
#include <switch/result.h>

#include "../address_wait_exit.h"
#include "frontend_abi_internal.h"

static _Thread_local WineBridgeConnection *waiting_connection;

static bool address_has_permission(uintptr_t address, size_t length, uint32_t permission)
{
    MemoryInfo region;
    u32 pages;
    return address && R_SUCCEEDED(svcQueryMemory(&region, &pages, address)) && region.addr <= address &&
        address - region.addr <= region.size && length <= region.size - (address - region.addr) &&
        (region.perm & permission) == permission;
}

static void wake_ending_thread(void *address)
{
    int *futex = address;
    __atomic_store_n(futex, 1, __ATOMIC_RELEASE);
    (void)svcSignalToAddress(futex, SignalType_Signal, 0, 1);
}

void carafe_wine_enter_address_wait(const void *address, int *futex)
{
    WineBridgeConnection *connection = wine_bridge_current_connection();
    WineAddressWaitExit descriptor;
    if (!connection || !address_has_permission((uintptr_t)address, sizeof(descriptor), Perm_R))
        return;
    memcpy(&descriptor, address, sizeof(descriptor));
    if (!wine_address_wait_publish(&descriptor))
        return;
    RuntimeStatus status = processes_guest_thread_set_termination_wait(connection->runtime, connection->thread_id,
                                                                     wake_ending_thread, futex);
    if (status == RUNTIME_STATUS_OK)
        waiting_connection = connection;
    else
        wine_address_wait_clear();
}

static void clear_termination_wait(WineBridgeConnection *connection)
{
    waiting_connection = NULL;
    RuntimeStatus status = processes_guest_thread_set_termination_wait(connection->runtime, connection->thread_id,
                                                                      NULL, NULL);
    if (status != RUNTIME_STATUS_OK)
        wine_frontend_check_child_cleanup(status);
}

void carafe_wine_leave_address_wait(void)
{
    WineBridgeConnection *connection = waiting_connection;
    if (connection) {
        clear_termination_wait(connection);
        wine_frontend_address_wait_checkpoint(connection);
    }
    wine_frontend_unlink_address_wait();
}

static void yield_address_queue(void)
{
    (void)svcSleepThread(-1);
}

static bool address_queue_writable(uintptr_t address, size_t length)
{
    return address_has_permission(address, length, Perm_Rw);
}

void wine_frontend_unlink_address_wait(void)
{
    if (waiting_connection)
        clear_termination_wait(waiting_connection);
    wine_address_wait_unlink(yield_address_queue, address_queue_writable);
}
