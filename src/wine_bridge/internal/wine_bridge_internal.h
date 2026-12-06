#ifndef CARAFE_WINE_BRIDGE_INTERNAL_H
#define CARAFE_WINE_BRIDGE_INTERNAL_H

#include <stdatomic.h>

#include "file_system.h"
#include "synchronization.h"
#include "wine_bridge.h"

enum {
    WINE_BRIDGE_DEVICE_COUNT = 6,
    WINE_BRIDGE_STATUS_SUCCESS = 0
};

#define WINE_BRIDGE_STATUS_UNSUCCESSFUL UINT32_C(0xc0000001)
#define WINE_BRIDGE_STATUS_NOT_IMPLEMENTED UINT32_C(0xc0000002)
#define WINE_BRIDGE_STATUS_INVALID_HANDLE UINT32_C(0xc0000008)
#define WINE_BRIDGE_STATUS_INVALID_PARAMETER UINT32_C(0xc000000d)
#define WINE_BRIDGE_STATUS_INVALID_SYSTEM_SERVICE UINT32_C(0xc000001c)
#define WINE_BRIDGE_STATUS_NO_MEMORY UINT32_C(0xc0000017)
#define WINE_BRIDGE_STATUS_ACCESS_DENIED UINT32_C(0xc0000022)
#define WINE_BRIDGE_STATUS_BUFFER_TOO_SMALL UINT32_C(0xc0000023)
#define WINE_BRIDGE_STATUS_NAME_COLLISION UINT32_C(0xc0000035)
#define WINE_BRIDGE_STATUS_NOT_SUPPORTED UINT32_C(0xc00000bb)
#define WINE_BRIDGE_STATUS_DEVICE_BUSY UINT32_C(0x80000011)
#define WINE_BRIDGE_STATUS_IO_DEVICE_ERROR UINT32_C(0xc0000185)
#define WINE_BRIDGE_ASYNC_APC UINTPTR_MAX

typedef struct PendingDescriptor {
    struct PendingDescriptor *next;
    uint64_t cookie;
    int descriptor;
} PendingDescriptor;

typedef struct DescriptorQueue {
    PendingDescriptor *head;
    PendingDescriptor first;
    bool first_queued;
} DescriptorQueue;

struct WineBridgeConnection {
    RuntimeContext *runtime;
    GuestProcess *process;
    ServerObject *process_reference;
    uint32_t thread_id;
    SynchronizationThread *synchronization_thread;
    struct WineBridgeConnection *next;
    DescriptorQueue outgoing;
    DescriptorQueue incoming;
    atomic_bool exited;
    bool root_guest;
    WineBridgeResolveHandleFd resolve_fd;
    void *resolver_context;
    WineBridgeResolveHandleFd resolve_queued_fd;
    void *queued_resolver_context;
    WineBridgeSessionOps session;
    void *session_context;
    IoCompletionReservation *completion_reservation;
    ServerHandle completion_port;
    uint32_t completion_wait_cookie;
    uint32_t async_apc_cookie;
    AsyncOperation async_apc_operation;
    bool async_apc_completed;
    bool async_read_delivered;
    int bootstrap_descriptor;
};

extern const WineBridgeProtocolCodec wine_bridge_protocol_963;
RuntimeContext *wine_bridge_active_runtime(void);
GuestProcess *wine_bridge_current_process(void);
WineBridgeConnection *wine_bridge_current_connection(void);
RuntimeStatus wine_bridge_bind_current_connection(WineBridgeConnection *connection);
RuntimeStatus wine_bridge_set_bootstrap_descriptor(WineBridgeConnection *connection, int descriptor);
int wine_bridge_take_bootstrap_descriptor(WineBridgeConnection *connection);
size_t wine_bridge_protocol_request_size(uint32_t opcode);
void wine_bridge_bind_session(WineBridgeConnection *connection);
void wine_bridge_release_completion(WineBridgeConnection *connection);
RuntimeStatus wine_bridge_publish_desktop_locator(WineBridgeConnection *connection, ServerHandle desktop,
                                                  WineBridgeDesktopLocator locator);
void wine_bridge_fd_connect(WineBridgeConnection *connection);
RuntimeStatus wine_bridge_fd_disconnect(WineBridgeConnection *connection);
RuntimeStatus wine_bridge_fd_process_exit(GuestProcess *process);
RuntimeStatus wine_bridge_fd_shutdown(RuntimeContext *runtime);
RuntimeStatus wine_bridge_fd_wake_async(RuntimeContext *runtime, const AsyncOperation *operation);
void wine_bridge_protocol_process_exit(GuestProcess *process);
void wine_bridge_protocol_shutdown(RuntimeContext *runtime);
RuntimeStatus wine_bridge_protocol_disconnect(WineBridgeConnection *connection);
RuntimeStatus wine_bridge_protocol_bind_delivery(RuntimeContext *runtime, GuestProcess *process,
                                                 const AsyncDeliveryOps *delivery,
                                                 void *context);
RuntimeStatus wine_bridge_resolve_descriptor(WineBridgeConnection *connection, uint64_t cookie,
                                              const WineBridgeHandleFdRequest *request,
                                              WineBridgeHandleFdReply *reply);

WineBridgeNtStatus wine_bridge_runtime_to_ntstatus(RuntimeStatus status);
RuntimeStatus wine_bridge_file_status(FileSystemStatus status);
FileSystemStatus wine_bridge_register_device(RuntimeContext *runtime, size_t index);
FileSystemStatus wine_bridge_unregister_device(RuntimeContext *runtime, size_t index);

#endif
