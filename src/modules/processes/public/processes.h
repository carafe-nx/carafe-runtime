#ifndef CARAFE_PROCESSES_H
#define CARAFE_PROCESSES_H

#include <stdbool.h>

#include "server_bus.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SynchronizationThread SynchronizationThread;
typedef uint16_t GuestMachine;

enum {
    GUEST_MACHINE_X86 = 0x014c,
    GUEST_MACHINE_X64 = 0x8664,
    GUEST_MACHINE_ARM64 = 0xaa64,
    GUEST_MACHINE_ARM64EC = 0xa641,
    GUEST_PE32_MAGIC = 0x010b,
    GUEST_PE32_PLUS_MAGIC = 0x020b,
    GUEST_STILL_ACTIVE = 0x103,
    GUEST_MAXIMUM_SUSPEND_COUNT = 127,
    GUEST_PROCESS_INHERIT_HANDLES = 0x00000004,
    GUEST_PROCESS_TERMINATE_ACCESS = 0x0001,
    GUEST_PROCESS_CREATE_THREAD_ACCESS = 0x0002,
    GUEST_PROCESS_DUPLICATE_ACCESS = 0x0040,
    GUEST_PROCESS_QUERY_ACCESS = 0x0400,
    GUEST_PROCESS_QUERY_LIMITED_ACCESS = 0x1000,
    GUEST_THREAD_TERMINATE_ACCESS = 0x0001,
    GUEST_THREAD_SUSPEND_RESUME_ACCESS = 0x0002,
    GUEST_THREAD_GET_CONTEXT_ACCESS = 0x0008,
    GUEST_THREAD_SET_CONTEXT_ACCESS = 0x0010,
    GUEST_THREAD_SET_ACCESS = 0x0020,
    GUEST_THREAD_QUERY_ACCESS = 0x0040,
    GUEST_THREAD_QUERY_LIMITED_ACCESS = 0x0800,
    GUEST_THREAD_ALL_ACCESS = 0x001fffff,
    GUEST_SYNCHRONIZE_ACCESS = 0x00100000,
    GUEST_DUPLICATE_CLOSE_SOURCE = 0x0001,
    GUEST_DUPLICATE_SAME_ACCESS = 0x0002
};

#define GUEST_CURRENT_PROCESS_HANDLE UINT64_MAX
#define GUEST_CURRENT_THREAD_HANDLE (UINT64_MAX - UINT64_C(1))

typedef enum GuestExecutionMode {
    GUEST_EXECUTION_WOW64_X86,
    GUEST_EXECUTION_ARM64EC_X64,
    GUEST_EXECUTION_NATIVE_ARM64
} GuestExecutionMode;

typedef enum GuestProcessPhase {
    GUEST_PROCESS_CREATED,
    GUEST_PROCESS_ARMED,
    GUEST_PROCESS_EXITING,
    GUEST_PROCESS_EXITED
} GuestProcessPhase;

typedef struct GuestProcessEnvironment {
    uint64_t native_peb;
    uint64_t wow64_peb;
    uint64_t process_parameters;
    uint64_t environment;
} GuestProcessEnvironment;

typedef struct GuestThreadEnvironment {
    uint64_t native_teb;
    uint64_t wow64_teb;
    uint64_t tls_slots;
    uint64_t wow64_cpu_reserved;
} GuestThreadEnvironment;

/* Normalized ClientId fields read by the adapter from the active native TEB. */
typedef struct GuestClientId {
    uint32_t process_id;
    uint32_t thread_id;
} GuestClientId;

typedef struct GuestProcessRecord {
    uint32_t process_id;
    uint32_t parent_process_id;
    uint32_t exit_code;
    uint32_t live_threads;
    uint64_t memory_context_id;
    uint64_t wow64_address_limit;
    GuestMachine image_machine;
    GuestExecutionMode execution_mode;
    GuestProcessPhase phase;
    GuestProcessEnvironment environment;
} GuestProcessRecord;

typedef struct GuestThreadRecord {
    GuestClientId client_id;
    GuestThreadEnvironment environment;
    int64_t start_time;
    int64_t exit_time;
    uint64_t entry_point;
    uint64_t affinity;
    int32_t priority;
    int32_t base_priority;
    uint32_t suspend_count;
    uint32_t exit_code;
    bool termination_requested;
    bool exited;
    bool last_thread;
} GuestThreadRecord;

typedef struct GuestProcessCreateInfo {
    GuestProcessEnvironment environment;
    uint64_t wow64_address_limit;
    GuestMachine image_machine;
    uint32_t access;
    const uint16_t *image_name;
    uint16_t image_name_bytes;
} GuestProcessCreateInfo;

typedef struct GuestProcessCensusEntry {
    uint32_t process_id;
    uint32_t parent_process_id;
    uint32_t thread_count;
    size_t handle_count;
    int64_t start_time;
    const uint16_t *image_name;
    uint16_t image_name_bytes;
} GuestProcessCensusEntry;

typedef struct GuestProcessCensusVisitor {
    RuntimeStatus (*process)(void *context, const GuestProcessCensusEntry *entry);
    void (*thread)(void *context, const GuestThreadRecord *thread);
} GuestProcessCensusVisitor;

typedef struct GuestThreadCreateInfo {
    GuestThreadEnvironment environment;
    uint64_t entry_point;
    uint32_t access;
    bool suspended;
    bool is_system;
    bool inheritable;
    void (*request_checkpoint)(void *context);
    void *checkpoint_context;
} GuestThreadCreateInfo;

typedef struct GuestObjectHandle {
    ServerHandle handle;
    uint32_t id;
} GuestObjectHandle;

typedef struct GuestInheritedHandles {
    uint32_t process_flags;
    const ServerHandle *handles;
    size_t handle_count;
    const ServerHandle *standard_handles;
    size_t standard_handle_count;
} GuestInheritedHandles;

typedef struct GuestHandleDuplicate {
    ServerHandle source_process;
    ServerHandle destination_process;
    ServerHandle source_handle;
    uint32_t calling_thread_id;
    uint32_t access;
    uint32_t options;
    bool inheritable;
} GuestHandleDuplicate;

extern const RuntimeModule carafe_module_processes;

/* Returns the active TEB PID if nonzero, or the supplied root guest PID. */
uint32_t processes_current_process_id(const GuestClientId *active_teb, uint32_t root_process_id);

/* Returns the immutable PID of a borrowed core process identity, or zero for NULL. */
uint32_t processes_guest_process_id(const GuestProcess *process);

/* Returns the PID that selects the guest's memory context, or zero for the root or NULL. */
uint32_t processes_guest_memory_pid(const GuestProcess *process);

/* Matches the optional-header width to the COFF machine of a guest executable. */
RuntimeStatus processes_guest_pe_execution_mode(GuestMachine machine, uint16_t optional_header_magic,
                                                GuestExecutionMode *out_mode);

/* Returns the immutable execution mode of a borrowed, non-NULL process identity. */
GuestExecutionMode processes_guest_execution_mode(const GuestProcess *process);

/* A zero parent_id selects the root, registering it if none exists. Children
 * own a memory context and the returned handle belongs to the root or parent.
 * The root and shared WoW64 engine use memory context zero.
 * The optional counted UTF-16 image name is copied. Lifecycle hooks run before
 * return and must not invoke creation or finalization. */
RuntimeStatus processes_guest_process_create(RuntimeContext *runtime, uint32_t parent_id,
                                             const GuestProcessCreateInfo *info, GuestObjectHandle *out_process);

/* Visits each live process followed by its non-system threads under one lock.
 * The callbacks borrow their records and must not reenter the processes module.
 * A non-success process callback stops the visit and returns that status. */
RuntimeStatus processes_guest_visit_census(RuntimeContext *runtime, const GuestProcessCensusVisitor *visitor,
                                           void *context);

/* Copies handles at identical guest values before arm. A nonempty explicit list
 * overrides the inheritable set. Missing standard handles are skipped. */
RuntimeStatus processes_guest_process_inherit_handles(RuntimeContext *runtime, uint32_t parent_id,
                                                      uint32_t child_id, const GuestInheritedHandles *info);
RuntimeStatus processes_guest_process_arm(RuntimeContext *runtime, uint32_t process_id);

/* Publishes the mapped environment and entry of the initial thread before arm. */
RuntimeStatus processes_guest_publish_bootstrap(RuntimeContext *runtime, GuestClientId client_id,
                                               const GuestProcessEnvironment *process_environment,
                                               const GuestThreadEnvironment *thread_environment,
                                               uint64_t entry_point);

/* Roll back an unarmed launch after execution has quiesced. Keeps published
 * parent handles valid and reports the failure as their signaled exit status. */
RuntimeStatus processes_guest_process_destroy_failed(RuntimeContext *runtime, uint32_t process_id,
                                                     uint32_t exit_code);

/* Transfers data to cleanup on success. Queue before reporting the thread gone.
 * Cleanup runs outside the process lock before signaling exit. If cleanup joins
 * its native thread, the execution owner must report exit from another thread. */
RuntimeStatus processes_guest_process_queue_exited_thread(RuntimeContext *runtime, uint32_t process_id,
                                                          void (*cleanup)(void *), void *data);
RuntimeStatus processes_guest_process_is_exiting(RuntimeContext *runtime, uint32_t process_id,
                                                 bool *out_exiting, uint32_t *out_exit_code);
RuntimeStatus processes_guest_process_begin_exit(RuntimeContext *runtime, uint32_t process_id,
                                                 uint32_t excluded_thread_id, uint32_t exit_code);
RuntimeStatus processes_guest_process_terminate_others(RuntimeContext *runtime, uint32_t process_id,
                                                       uint32_t excluded_thread_id, uint32_t exit_code);
RuntimeStatus processes_guest_process_terminate_handle(RuntimeContext *runtime, uint32_t caller_id,
                                                       ServerHandle handle, uint32_t exit_code);
RuntimeStatus processes_guest_process_query(RuntimeContext *runtime, uint32_t caller_id,
                                            ServerHandle handle, GuestProcessRecord *out_record);
RuntimeStatus processes_guest_process_open(RuntimeContext *runtime, uint32_t caller_id,
                                           uint32_t process_id, uint32_t access, ServerHandle *out_handle);

/* Retains the process identity for dispatch. Release out_reference after using
 * out_process. Do not dispatch guest requests after execution has stopped. */
RuntimeStatus processes_guest_process_reference(RuntimeContext *runtime, uint32_t caller_id, ServerHandle handle,
                                                GuestProcess **out_process, ServerObject **out_reference);

/* The checkpoint callback may wake or interrupt the host worker. It is borrowed
 * until thread exit and must not block or reenter the processes module. */
RuntimeStatus processes_guest_thread_create(RuntimeContext *runtime, uint32_t caller_id,
                                            uint32_t process_id, const GuestThreadCreateInfo *info,
                                            GuestObjectHandle *out_thread);
RuntimeStatus processes_guest_thread_open(RuntimeContext *runtime, uint32_t caller_id, uint32_t thread_id,
                                          uint32_t access, ServerHandle *out_handle);
/* Returns the lowest live thread ID greater than previous_tid in guest_pid. */
RuntimeStatus processes_get_next_thread(RuntimeContext *runtime, uint32_t guest_pid, uint32_t previous_tid,
                                       uint32_t *out_next_tid);
RuntimeStatus processes_guest_thread_query(RuntimeContext *runtime, uint32_t caller_id, ServerHandle handle,
                                           GuestThreadRecord *out_record);

/* Records the Wine startup environment once, before the worker enters guest code. */
RuntimeStatus processes_guest_thread_initialize(RuntimeContext *runtime, GuestClientId client_id,
                                                uint64_t native_teb, uint64_t entry_point);

typedef enum GuestThreadUpdateMask {
    GUEST_THREAD_UPDATE_PRIORITY = 1u << 0,
    GUEST_THREAD_UPDATE_BASE_PRIORITY = 1u << 1,
    GUEST_THREAD_UPDATE_AFFINITY = 1u << 2,
    GUEST_THREAD_UPDATE_ENTRY_POINT = 1u << 4
} GuestThreadUpdateMask;

typedef struct GuestThreadUpdate {
    uint32_t mask;
    int32_t priority;
    int32_t base_priority;
    uint64_t affinity;
    uint64_t entry_point;
} GuestThreadUpdate;

/* Updates selected metadata through a thread handle or the calling thread pseudohandle. */
RuntimeStatus processes_guest_thread_update(RuntimeContext *runtime, uint32_t caller_id, ServerHandle handle,
                                            uint32_t calling_thread_id, const GuestThreadUpdate *update);

/* Records a termination request without signaling completed exit. Reports whether
 * the target is self. A live remote target requires an interruptible stop point. */
RuntimeStatus processes_guest_thread_request_termination(RuntimeContext *runtime, uint32_t caller_id,
                                                          ServerHandle handle, uint32_t calling_thread_id,
                                                          uint32_t exit_code, bool *out_self);

RuntimeStatus processes_guest_thread_suspend(RuntimeContext *runtime, uint32_t thread_id, uint32_t *out_previous);
RuntimeStatus processes_guest_thread_resume(RuntimeContext *runtime, uint32_t thread_id, uint32_t *out_previous);
RuntimeStatus processes_guest_thread_terminate(RuntimeContext *runtime, uint32_t thread_id, uint32_t exit_code);

/* Registers the current thread's borrowed native wait until cleared with a NULL callback.
 * The callback runs under the process lock and must not block or reenter the module. */
RuntimeStatus processes_guest_thread_set_termination_wait(RuntimeContext *runtime, uint32_t thread_id,
                                                          void (*wake)(void *), void *context);

/* Waits at a start or stop gate. Returns PERMISSION_DENIED with the requested
 * exit code if guest execution must not continue. */
RuntimeStatus processes_guest_thread_wait_until_runnable(RuntimeContext *runtime, uint32_t thread_id,
                                                         uint32_t *out_exit_code);

typedef void (*GuestStoppedContextPrepare)(void *frame);

/* Publishes a borrowed register frame while the calling thread is suspended.
 * The optional prepare function runs once, under the stop lock, before publication. */
RuntimeStatus processes_guest_thread_wait_with_context(RuntimeContext *runtime, uint32_t thread_id,
                                                       void *frame, GuestStoppedContextPrepare prepare,
                                                       uint32_t *out_exit_code);

typedef RuntimeStatus (*GuestStoppedContextOperation)(const GuestThreadEnvironment *environment,
                                                       void *frame, void *operation_context);

/* Resolves the handle with GET_CONTEXT or SET_CONTEXT access. Self is reported
 * without invoking the operation. For a suspended target, waits for its checkpoint
 * and returns BUSY if suspension is canceled or cannot be confirmed.
 * The operation may access the borrowed frame and environment under the stop lock
 * only. It must not block or call back into processes. */
RuntimeStatus processes_guest_thread_access_context(RuntimeContext *runtime, uint32_t caller_id,
                                                     ServerHandle handle, uint32_t calling_thread_id, bool set,
                                                     GuestStoppedContextOperation operation, void *operation_context,
                                                     bool *out_self);

/* Borrows the wait token until successful exit. */
RuntimeStatus processes_guest_thread_synchronization(RuntimeContext *runtime, uint32_t thread_id,
                                                     SynchronizationThread **out_thread);
/* Queues a copy of the user APC and reports whether the target is the calling thread.
 * A zero-length call only resolves the target. */
RuntimeStatus processes_guest_thread_queue_apc(RuntimeContext *, uint32_t caller_id, ServerHandle target,
                                               uint32_t calling_thread, const void *data, size_t size, bool *self);
/* Copies up to capacity bytes of the oldest delivered user APC and consumes it. */
RuntimeStatus processes_guest_thread_take_apc(RuntimeContext *, uint32_t thread_id, void *data,
                                              size_t capacity, size_t *written);
/* Reports exit once no guest code can execute, outside any native thread that process cleanup must join.
 * If a wait is still draining, unlinks and interrupts it and returns BUSY.
 * Retry after all wait token calls have returned. */
RuntimeStatus processes_guest_thread_exit(RuntimeContext *runtime, uint32_t thread_id, uint32_t exit_code);

typedef struct GuestThreadHandleInfo {
    uint32_t access;
    size_t reference_count;
    size_t handle_count;
} GuestThreadHandleInfo;

/* Reports access and counts for a thread handle, including the current thread pseudohandle. */
RuntimeStatus processes_guest_thread_handle_info(RuntimeContext *runtime, uint32_t process_id, ServerHandle handle,
                                                 uint32_t calling_thread_id, GuestThreadHandleInfo *out_info);

/* The guest table takes its own reference. Lookup returns an owned reference
 * if all required access bits are granted. A close callback must not reenter. */
RuntimeStatus processes_handle_allocate(RuntimeContext *runtime, uint32_t process_id, ServerObject *object,
                                        uint32_t access, bool inheritable, ServerHandle *out_handle);
RuntimeStatus processes_handle_lookup(RuntimeContext *runtime, uint32_t process_id, ServerHandle handle,
                                      uint32_t required_access, ServerObject **out_object);
RuntimeStatus processes_handle_close(RuntimeContext *runtime, uint32_t process_id, ServerHandle handle);
RuntimeStatus processes_handle_set_inheritable(RuntimeContext *runtime, uint32_t process_id,
                                               ServerHandle handle, bool inheritable);
RuntimeStatus processes_handle_duplicate(RuntimeContext *runtime, uint32_t caller_id,
                                         const GuestHandleDuplicate *info, ServerHandle *out_handle);

/* Native bridge payloads. Pointers are borrowed for dispatch. Handle values
 * are relative to the dispatching process. Only creation can use a NULL caller. */
typedef enum ProcessesOpcode {
    PROCESSES_CREATE_THREAD = 2,
    PROCESSES_TERMINATE_THREAD = 8,
    PROCESSES_QUERY_THREAD = 14,
    PROCESSES_SUSPEND_THREAD = 17,
    PROCESSES_RESUME_THREAD = 18,
    PROCESSES_DUPLICATE_HANDLE = 23,
    PROCESSES_OPEN_PROCESS = 27,
    PROCESSES_OPEN_THREAD = 28,
    PROCESSES_CREATE_PROCESS = 512,
    PROCESSES_QUERY_PROCESS = 513,
    PROCESSES_TERMINATE_PROCESS = 514,
    PROCESSES_QUERY_ENVIRONMENT = 515,
    PROCESSES_QUERY_SYSTEM = 516
} ProcessesOpcode;

typedef struct GuestThreadCreateRequest {
    ServerHandle process;
    GuestThreadCreateInfo info;
} GuestThreadCreateRequest;

typedef struct GuestOpenRequest {
    uint32_t id;
    uint32_t access;
} GuestOpenRequest;

typedef struct GuestThreadHandleRequest {
    ServerHandle handle;
    uint32_t calling_thread_id;
    uint32_t access;
} GuestThreadHandleRequest;

typedef struct GuestTerminateRequest {
    ServerHandle handle;
    uint32_t exit_code;
    uint32_t calling_thread_id;
} GuestTerminateRequest;

typedef struct GuestSystemInfo {
    GuestMachine image_machine;
    GuestMachine native_machine;
    GuestExecutionMode execution_mode;
    uint32_t guest_pointer_bits;
    uint64_t wow64_address_limit;
} GuestSystemInfo;

#ifdef __cplusplus
}
#endif

#endif
