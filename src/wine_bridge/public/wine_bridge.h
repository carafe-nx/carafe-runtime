#ifndef CARAFE_WINE_BRIDGE_H
#define CARAFE_WINE_BRIDGE_H

#include "async_io.h"
#include "graphics.h"
#include "memory.h"
#include "networking.h"
#include "processes.h"
#include "runtime.h"
#include "translation.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    WINE_BRIDGE_PROTOCOL_VERSION = 963,
    WINE_BRIDGE_REQUEST_GET_HANDLE_FD = 48,
    WINE_BRIDGE_MAX_REQUEST_SEGMENTS = 5
};

typedef uint32_t WineBridgeNtStatus;
typedef struct WineBridgeConnection WineBridgeConnection;
typedef struct CarafeConfig CarafeConfig;

typedef struct WineBridgeBytes {
    const void *data;
    size_t size;
} WineBridgeBytes;

typedef struct WineBridgeRequestHeader {
    uint32_t opcode;
    uint32_t request_size;
    uint32_t reply_size;
} WineBridgeRequestHeader;

typedef struct WineBridgeReplyHeader {
    uint32_t status;
    uint32_t reply_size;
} WineBridgeReplyHeader;

typedef struct WineBridgeProtocolReply {
    void *fixed;
    size_t fixed_capacity;
    void *data;
    size_t capacity;
    size_t size;
} WineBridgeProtocolReply;

/* The codec translates the pinned Wine layout and resolves handles before dispatch.
 * Fixed buffers exclude the header. Scattered request and variable reply sizes
 * follow the header. The codec writes the actual variable reply size. */
typedef struct WineBridgeProtocolCodec {
    WineBridgeNtStatus (*dispatch)(WineBridgeConnection *connection,
                                   const WineBridgeRequestHeader *header, WineBridgeBytes fixed,
                                   const WineBridgeBytes *segments, size_t segment_count,
                                   WineBridgeProtocolReply *reply, void *context);
    void *context;
} WineBridgeProtocolCodec;

typedef struct WineBridgeHandleFdRequest {
    ServerHandle handle;
    uint32_t access;
} WineBridgeHandleFdRequest;

typedef struct WineBridgeHandleFdReply {
    uint32_t type;
    uint32_t access;
    uint32_t options;
    bool cacheable;
} WineBridgeHandleFdReply;

typedef enum WineBridgeDescriptorType {
    WINE_BRIDGE_FD_FILE = 1,
    WINE_BRIDGE_FD_DIRECTORY,
    WINE_BRIDGE_FD_SOCKET,
    WINE_BRIDGE_FD_SERIAL,
    WINE_BRIDGE_FD_CHARACTER,
    WINE_BRIDGE_FD_DEVICE
} WineBridgeDescriptorType;

/* On success the provider transfers one descriptor to the connection. BUSY
 * leaves ownership unchanged and defers to the queued path if available. */
typedef RuntimeStatus (*WineBridgeResolveHandleFd)(void *context, GuestProcess *process,
                                                    const WineBridgeHandleFdRequest *request,
                                                    WineBridgeHandleFdReply *reply, int *out_fd);

/* Wire an initialized runtime and start the linked Wine frontend, when present.
 * The bridge runtime descriptor owns the adapter lifetime. */
extern const RuntimeModule carafe_wine_bridge_module;
RuntimeStatus wine_bridge_wire_modules(RuntimeContext *runtime);
RuntimeStatus wine_bridge_start(RuntimeContext *runtime, int argc, char **argv);
uint32_t wine_bridge_server_protocol_version(void);

typedef struct WineFrontendLaunch {
    RuntimeContext *runtime;
    int argc;
    char *const *argv;
    const CarafeConfig *config;
} WineFrontendLaunch;

typedef struct WineFrontendOps {
    RuntimeStatus (*initialize)(void *context, const WineFrontendLaunch *launch);
    RuntimeStatus (*run)(void *context, const WineFrontendLaunch *launch);
    void (*shutdown)(void *context, const WineFrontendLaunch *launch);
    void *context;
} WineFrontendOps;

/* Runs one frontend on an initialized runtime. Launch data is borrowed for the
 * call. With config enabled, argv uses configured launch overrides and config
 * carries the guest working directory, environment, audio, graphics and input
 * settings for the frontend to apply. Shutdown runs after successful setup even
 * on a run error. The caller shuts down the runtime after this call returns. */
RuntimeStatus wine_bridge_run_frontend(RuntimeContext *runtime, int argc, char **argv,
                                       const WineFrontendOps *operations);

/* A linked ELF frontend may supply this provider and return a static table. */
const WineFrontendOps *wine_bridge_linked_frontend(void);

/* Owns a reference to process and is confined to its client thread. The owner
 * must disconnect before runtime shutdown. A zero thread_id selects a client
 * without a guest thread. Optional fd resolver context is borrowed. Disconnect
 * consumes the connection even if closing an unclaimed descriptor fails. */
RuntimeStatus wine_bridge_connect(RuntimeContext *runtime, uint32_t caller_id, ServerHandle handle,
                                   uint32_t thread_id, WineBridgeConnection **out_connection);
RuntimeStatus wine_bridge_disconnect(WineBridgeConnection *connection);
GuestProcess *wine_bridge_connection_process(const WineBridgeConnection *connection);
RuntimeContext *wine_bridge_connection_runtime(const WineBridgeConnection *connection);
uint32_t wine_bridge_connection_thread(const WineBridgeConnection *connection);
RuntimeStatus wine_bridge_set_fd_resolver(WineBridgeConnection *connection, WineBridgeResolveHandleFd resolve,
                                           void *context);

/* The optional queued-path resolver runs on the same connection only when the
 * fast provider does not handle the request. It has the same fd ownership contract. */
RuntimeStatus wine_bridge_set_queued_fd_resolver(WineBridgeConnection *connection, WineBridgeResolveHandleFd resolve,
                                                 void *context);

/* Queue transfers ownership on success. Take transfers it back. The originating
 * connection and cookie must match. Disconnect and guest exit close unclaimed fds. */
RuntimeStatus wine_bridge_queue_fd(WineBridgeConnection *connection, uint64_t cookie, int descriptor);
RuntimeStatus wine_bridge_take_fd(WineBridgeConnection *connection, uint64_t cookie, int *out_descriptor);

/* Send and queue duplicate a borrowed descriptor. Each direction is FIFO.
 * A successful receive or take transfers the queued duplicate to the caller. */
RuntimeStatus horizon_server_send_fd(WineBridgeConnection *connection, int descriptor);
RuntimeStatus horizon_server_receive_fd(WineBridgeConnection *connection, uint32_t *out_handle, int *out_descriptor);
RuntimeStatus horizon_server_queue_fd(WineBridgeConnection *connection, int descriptor, uint32_t handle);
RuntimeStatus horizon_server_take_client_fd(WineBridgeConnection *connection, int *out_descriptor);

/* Dispatch normalized, trusted in-process payloads to their ServerBus owners.
 * The fast operation uses the same payload types and falls back on BUSY. */
WineBridgeNtStatus wine_bridge_server_call(WineBridgeConnection *connection,
                                            const ServerRequest *request, ServerReply *reply);
WineBridgeNtStatus wine_bridge_sync_call(WineBridgeConnection *connection,
                                          const ServerRequest *request, ServerReply *reply);

/* Validates framing. A NULL codec uses the built-in little-endian protocol-963
 * codec. Fixed buffers exclude the headers. The returned header gives the
 * protocol status and actual variable reply size. An unsupported request is a
 * well-framed call with STATUS_NOT_IMPLEMENTED in the reply header. */
RuntimeStatus wine_bridge_protocol_call(WineBridgeConnection *connection, const WineBridgeProtocolCodec *codec,
                                         const WineBridgeRequestHeader *header, WineBridgeBytes fixed,
                                         const WineBridgeBytes *segments, size_t segment_count,
                                         const WineBridgeProtocolReply *reply, WineBridgeReplyHeader *out_header);

typedef struct WineBridgeUnixTable {
    const TranslationUnixEntry *entries;
    size_t count;
} WineBridgeUnixTable;

/* A known library without linked Wine entries returns NOT_SUPPORTED.
 * Unknown keys return NOT_FOUND. A successful table has static lifetime. */
RuntimeStatus wine_bridge_lookup_unix_library(const char *dll_name, bool wow64, WineBridgeUnixTable *out_table);
WineBridgeNtStatus wine_bridge_call_unix_library(const WineBridgeUnixTable *table, uint32_t slot, void *arguments);

/* The caller owns the resolved Wine callbacks and their context until runtime shutdown.
 * Bind delivery to a live guest before arming it or submitting overlapped I/O.
 * A failed partial bind requires the caller to roll back the guest launch. */
RuntimeStatus wine_bridge_set_fex_callbacks(RuntimeContext *runtime,
                                            const TranslationFexBridge *operations, void *context);
RuntimeStatus wine_bridge_bind_process(RuntimeContext *runtime, GuestProcess *process,
                                       const AsyncDeliveryOps *delivery, void *delivery_context);

/* In-process device controls after the Wine decoder has translated EA and NSI
 * layouts. AFD takes NetworkSocketParameters. NSI takes WineBridgeNsiQuery
 * and writes the module's row type selected by table. */
enum {
    WINE_BRIDGE_AFD_ATTACH_SOCKET = 1,
    WINE_BRIDGE_NSI_QUERY = 1
};

typedef struct WineBridgeNsiQuery {
    NetworkNsiTable table;
    uint16_t family;
    uint32_t interface_index;
} WineBridgeNsiQuery;

/* Direct VM operations take the owner of the view. NULL process selects context zero. */
RuntimeStatus horizon_mmap(RuntimeContext *runtime, GuestProcess *process, const MemoryAllocationRequest *request,
                            MemoryView *out_view);
RuntimeStatus horizon_munmap(RuntimeContext *runtime, GuestProcess *process, MemoryView view);
RuntimeStatus horizon_mprotect(RuntimeContext *runtime, GuestProcess *process, MemoryView view,
                                MemoryProtection protection);
RuntimeStatus virtual_alloc_horizon_native(RuntimeContext *runtime, size_t size, size_t alignment,
                                           void **out_address);
RuntimeStatus virtual_free_horizon_native(RuntimeContext *runtime, void *address, size_t size);
RuntimeStatus horizon_anon_mmap_fixed(RuntimeContext *runtime, GuestProcess *process,
                                      const MemoryAllocationRequest *request, MemoryView *out_view);
RuntimeStatus horizon_anon_mmap_alloc(RuntimeContext *runtime, GuestProcess *process,
                                      const MemoryAllocationRequest *request, MemoryView *out_view);
RuntimeStatus horizon_protect_fex_page(RuntimeContext *runtime, const TranslationGuest *guest,
                                       uintptr_t address, uint32_t enable);

/* Process lifecycle calls borrow their arguments and return the process owner's status. */
RuntimeStatus horizon_guest_process_create(RuntimeContext *runtime, uint32_t parent_id,
                                             const GuestProcessCreateInfo *info, GuestObjectHandle *out_process);
RuntimeStatus horizon_guest_process_inherit_handles(RuntimeContext *runtime, uint32_t parent_id, uint32_t child_id,
                                                      const GuestInheritedHandles *info);
RuntimeStatus horizon_guest_process_arm(RuntimeContext *runtime, uint32_t process_id);
RuntimeStatus horizon_guest_process_destroy_failed(RuntimeContext *runtime, uint32_t process_id, uint32_t exit_code);
RuntimeStatus horizon_guest_process_queue_exited_thread(RuntimeContext *runtime, uint32_t process_id,
                                                          void (*cleanup)(void *), void *data);
RuntimeStatus horizon_guest_process_is_exiting(RuntimeContext *runtime, uint32_t process_id,
                                                 bool *out_exiting, uint32_t *out_exit_code);
RuntimeStatus horizon_guest_process_begin_exit(RuntimeContext *runtime, uint32_t process_id,
                                                 uint32_t excluded_thread_id, uint32_t exit_code);
RuntimeStatus horizon_guest_process_terminate_others(RuntimeContext *runtime, uint32_t process_id,
                                                       uint32_t excluded_thread_id, uint32_t exit_code);
RuntimeStatus horizon_guest_process_terminate_handle(RuntimeContext *runtime, uint32_t caller_id,
                                                       ServerHandle handle, uint32_t exit_code);
RuntimeStatus horizon_guest_process_query(RuntimeContext *runtime, uint32_t caller_id, ServerHandle handle,
                                            GuestProcessRecord *out_record);

/* Direct FEX and surface operations use the same ownership as their module APIs. */
RuntimeStatus wine_nx_fex_jit_create(RuntimeContext *runtime, const TranslationGuest *guest,
                                     size_t size, TranslationCodeRange *out_range);
RuntimeStatus wine_nx_fex_jit_close(RuntimeContext *runtime, const TranslationGuest *guest,
                                    uintptr_t executable, size_t size);
RuntimeStatus wine_nx_fex_jit_flush(RuntimeContext *runtime, const TranslationGuest *guest,
                                    uintptr_t executable, size_t size);
RuntimeStatus wine_nx_fex_jit_find(RuntimeContext *runtime, const TranslationGuest *guest,
                                   uintptr_t executable, TranslationCodeRange *out_range);
RuntimeStatus wine_nx_fex_jit_size(RuntimeContext *runtime, const TranslationGuest *guest,
                                   uintptr_t executable, size_t *out_size);
RuntimeStatus wine_nx_fex_enter(RuntimeContext *runtime, GuestProcess *process, uintptr_t entry_point);
RuntimeStatus wine_nx_fex_exception(RuntimeContext *runtime, GuestProcess *process, void *exception_context);
WineBridgeNtStatus wine_nx_fex_protect_code(TranslationFexProtection *protection);
WineBridgeNtStatus wine_nx_fex_exception_attach(void);
RuntimeStatus wine_nx_vk_reserve_window(RuntimeContext *runtime, const GraphicsWindowRequest *request,
                                       void **out_native_window);
RuntimeStatus wine_nx_vk_take_window(RuntimeContext *runtime, GraphicsWindow window);
RuntimeStatus wine_nx_vk_release_window(RuntimeContext *runtime, GraphicsWindow window);
RuntimeStatus wine_nx_vk_swapchain_create(RuntimeContext *runtime, const GraphicsSwapchainRequest *request,
                                         GraphicsSwapchainResult *out_swapchain);
RuntimeStatus wine_nx_vk_swapchain_made(RuntimeContext *runtime, const GraphicsSwapchainRequest *request,
                                       uint64_t native_swapchain, GraphicsSwapchain *out_swapchain);
RuntimeStatus wine_nx_vk_swapchain_gone(RuntimeContext *runtime, GraphicsWindow window, GraphicsSwapchain swapchain);
RuntimeStatus wine_nx_vk_swapchain_destroy(RuntimeContext *runtime, GraphicsWindow window, GraphicsSwapchain swapchain);
RuntimeStatus wine_nx_vk_displace_screen(RuntimeContext *runtime, GraphicsWindow window);
RuntimeStatus wine_nx_vk_present(RuntimeContext *runtime, const GraphicsPresentRequest *request);
RuntimeStatus wine_nx_vk_submit(RuntimeContext *runtime, const GraphicsSubmitRequest *request);
RuntimeStatus wine_nx_vk_export_memory(RuntimeContext *runtime, GuestProcess *process, uint64_t native_memory,
                                       GraphicsSharedMemory *out_memory);
RuntimeStatus wine_nx_vk_retain_memory_reference(RuntimeContext *runtime, GuestProcess *process,
                                                 GraphicsMemoryExport handle);
RuntimeStatus wine_nx_vk_release_memory_reference(RuntimeContext *runtime, GuestProcess *process,
                                                  GraphicsMemoryExport handle);
RuntimeStatus wine_nx_gl_acquire_window(RuntimeContext *runtime, const GraphicsWindowRequest *request,
                                       void **out_native_window);
RuntimeStatus wine_nx_gl_release_window(RuntimeContext *runtime, GraphicsWindow window);
RuntimeStatus wine_nx_gl_present(RuntimeContext *runtime, const GraphicsPresentRequest *request);
RuntimeStatus wine_nx_window_picture_presented(RuntimeContext *runtime, GraphicsWindow window);

#if CARAFE_ENABLE_OVERLAY
#include "overlay.h"

/* Mounts a borrowed overlay whose storage maps to the supplied absolute layer roots.
 * Reads follow overlay precedence. Writes through the file adapter are accepted
 * only for files already in the saves layer. Quiesce file I/O before changing
 * the overlay or detaching it. The roots are borrowed until detach. */
RuntimeStatus wine_bridge_mount_overlay(RuntimeContext *runtime, Overlay *overlay,
                                         const char *saves_root, const char *sdmc_root, const char *romfs_root);
RuntimeStatus wine_bridge_unmount_overlay(RuntimeContext *runtime);
#endif

#if CARAFE_ENABLE_ORCHESTRATOR
#include "orchestrator.h"

/* The platform thread owner serializes registrations and exits with scheduler calls. */
RuntimeStatus wine_bridge_thread_created(RuntimeContext *runtime,
                                          const OrchestratorThreadRegistration *registration);
RuntimeStatus wine_bridge_thread_exited(RuntimeContext *runtime, OrchestratorThreadId thread_id);
RuntimeStatus wine_bridge_mesa_worker_registered(RuntimeContext *runtime, OrchestratorThreadId thread_id,
                                                 OrchestratorThreadRole role);
#endif

#ifdef __cplusplus
}
#endif

#endif
