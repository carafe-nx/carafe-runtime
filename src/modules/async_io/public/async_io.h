#ifndef CARAFE_ASYNC_IO_H
#define CARAFE_ASYNC_IO_H

#include <stdbool.h>

#include "server_bus.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AsyncQueue AsyncQueue;
typedef struct AsyncPoller AsyncPoller;
typedef struct IoCompletionPort IoCompletionPort;
typedef struct IoCompletionReservation IoCompletionReservation;
typedef struct SynchronizationDomain SynchronizationDomain;
typedef uint64_t AsyncEndpointId;
typedef uint64_t AsyncOperationId;
typedef uint32_t AsyncNtStatus;

#define ASYNC_STATUS_SUCCESS UINT32_C(0)
#define ASYNC_STATUS_ALERTED UINT32_C(0x00000101)
#define ASYNC_STATUS_PENDING UINT32_C(0x00000103)
#define ASYNC_STATUS_HANDLES_CLOSED UINT32_C(0x8000000a)
#define ASYNC_STATUS_CANCELLED UINT32_C(0xc0000120)
#define ASYNC_TIMEOUT_INFINITE UINT64_MAX

enum {
    ASYNC_READ = 1u << 0,
    ASYNC_WRITE = 1u << 1,
    ASYNC_LISTEN = 1u << 2,
    ASYNC_SKIP_COMPLETION_PORT_ON_SUCCESS = 1u << 0,
    ASYNC_SKIP_USER_EVENT_ON_IMMEDIATE_SUCCESS = 1u << 2
};

typedef struct AsyncResult {
    AsyncNtStatus status;
    uint64_t information;
} AsyncResult;

typedef struct AsyncRegistration {
    ServerHandle handle;
    ServerHandle event;
    uint64_t iosb;
    uint64_t user;
    uint64_t apc;
    uint64_t apc_context;
    uint32_t thread_id;
    uint32_t direction;
    uint32_t count;
} AsyncRegistration;

typedef struct AsyncOperation {
    AsyncOperationId id;
    uint32_t process_id;
    AsyncRegistration registration;
} AsyncOperation;

/* Start and ready run under the queue lock and must not block or reenter. Cancel,
 * complete and release run unlocked and may operate on other work in the queue.
 * Callback arguments are borrowed for the call. */
typedef struct AsyncEndpointOps {
    /* Optional initial attempt. PENDING arms readiness and ALERTED hands work to the caller. */
    AsyncResult (*start)(void *endpoint, const AsyncOperation *operation);
    /* PENDING leaves the operation queued, ALERTED schedules a retry APC, other statuses finish. */
    AsyncResult (*ready)(void *endpoint, const AsyncOperation *operation);
    /* Releases provider-side resources for an aborted operation before delivery. */
    void (*cancel)(void *endpoint, const AsyncOperation *operation);
    /* Observes a terminal result, including cancellation, after IOSB and before notification. */
    void (*complete)(void *endpoint, const AsyncOperation *operation, const AsyncResult *result);
    /* Releases the provider's registration reference after close and the last outstanding operation. */
    void (*release)(void *endpoint);
} AsyncEndpointOps;

/* The callback table is copied. Keep the context live through delivery or process
 * cleanup. Callbacks run without the
 * queue lock and may reenter. Terminal delivery waits for any in-flight wake.
 * Guest addresses are opaque and must be translated by the callback provider.
 * User APCs are enqueued, not invoked. IOSB precedes the user APC or port packet, then the event.
 */
typedef struct AsyncDeliveryOps {
    void (*write_iosb)(void *context, const AsyncOperation *operation, const AsyncResult *result);
    void (*reset_event)(void *context, const AsyncOperation *operation);
    void (*signal_event)(void *context, const AsyncOperation *operation);
    void (*queue_user_apc)(void *context, const AsyncOperation *operation, const AsyncResult *result);
    void (*wake_system_apc)(void *context, const AsyncOperation *operation);
    /* Reports terminal delivery after IOSB and guest notifications. */
    void (*completed)(void *context, const AsyncOperation *operation, const AsyncResult *result);
} AsyncDeliveryOps;

typedef struct AsyncSubmission {
    AsyncOperationId id;
    AsyncResult result;
} AsyncSubmission;

/* Creates an owned queue. Quiesce callers before destroying it. Destruction cancels pending work. */
RuntimeStatus async_queue_create(AsyncQueue **out_queue);
void async_queue_destroy(AsyncQueue *queue);
AsyncPoller *async_queue_poller(AsyncQueue *queue);

/* Checks whether any retry APC is ready without claiming it. NULL is not ready. */
bool async_io_any_ready(const AsyncQueue *queue);

/* Registers one operation in the given PID. The out ID is zero for a terminal result.
 * Delivery callbacks for supplied IOSB, event and APC tokens are required.
 */
RuntimeStatus async_queue_register(AsyncQueue *queue, uint32_t process_id,
                                    const AsyncRegistration *registration, const AsyncDeliveryOps *delivery,
                                    void *delivery_context, AsyncSubmission *out_submission);

/* Claims the oldest retry APC for this PID and thread. The operation must report a result. */
RuntimeStatus async_queue_take_ready(AsyncQueue *queue, uint32_t process_id, uint32_t thread_id,
                                      AsyncOperation *out_operation, AsyncResult *out_result);
/* Reads the snapshot of an outstanding operation. Terminal work is removed before delivery. */
RuntimeStatus async_queue_get_result(AsyncQueue *queue, uint32_t process_id, AsyncOperationId id,
                                      AsyncResult *out_result);
/* Reports a running operation's result. PENDING re-arms it and ALERTED is invalid.
 * mark_pending applies deferred notification rules to a terminal direct result.
 */
RuntimeStatus async_queue_set_result(AsyncQueue *queue, uint32_t process_id, AsyncOperationId id,
                                      AsyncResult result, bool mark_pending);

/* Cancels queued or ready operations for handle. Zero IOSB or thread ID is a wildcard. */
RuntimeStatus async_queue_cancel(AsyncQueue *queue, uint32_t process_id, ServerHandle handle,
                                  uint64_t iosb, uint32_t thread_id, size_t *out_count);
/* Cancels all operations, removes endpoints, and drains callbacks for this PID.
 * Quiesce its I/O callers first. Do not call from a queue callback. */
RuntimeStatus async_queue_cancel_process(AsyncQueue *queue, uint32_t process_id, size_t *out_count);

/* Registers a PID-scoped endpoint using a copied callback table. Keep the provider context
 * alive until release, or through the last outstanding operation if release is NULL.
 * Synchronous endpoints cannot be port-associated.
 */
RuntimeStatus async_poller_register(AsyncPoller *poller, uint32_t process_id, ServerHandle handle,
                                     uint32_t directions, bool overlapped, const AsyncEndpointOps *operations,
                                     void *endpoint, AsyncEndpointId *out_id);
/* Closes the endpoint, aborts queued and ready work, and invalidates its readiness ID.
 * Running work can report a terminal result but cannot re-arm a closed endpoint.
 */
RuntimeStatus async_poller_unregister(AsyncPoller *poller, AsyncEndpointId id);
/* Feeds the shared dispatcher one level-readiness observation. It services at most the oldest
 * operation per indicated direction. A still-ready endpoint may be reported again.
 */
RuntimeStatus async_poller_notify(AsyncPoller *poller, AsyncEndpointId id, uint32_t directions);

typedef struct IoCompletionPacket {
    uint64_t key;
    uint64_t value;
    AsyncResult result;
} IoCompletionPacket;

typedef enum IoCompletionWait {
    IO_COMPLETION_PACKET,
    IO_COMPLETION_TIMED_OUT,
    IO_COMPLETION_CLOSED
} IoCompletionWait;

/* Creates one owned reference. Each concurrent caller needs a live reference. Close discards
 * queued packets and wakes waiters; release frees the port at the last reference.
 */
RuntimeStatus io_completion_port_create(IoCompletionPort **out_port);
RuntimeStatus io_completion_port_retain(IoCompletionPort *port);
void io_completion_port_release(IoCompletionPort *port);
RuntimeStatus io_completion_port_close(IoCompletionPort *port);
RuntimeStatus io_completion_port_post(IoCompletionPort *port, const IoCompletionPacket *packet);
/* Dequeues the oldest packet. Zero nanoseconds does not wait. Only PACKET fills out_packet. */
RuntimeStatus io_completion_port_dequeue(IoCompletionPort *port, uint64_t timeout_nanoseconds,
                                          IoCompletionPacket *out_packet, IoCompletionWait *out_wait);
RuntimeStatus io_completion_port_depth(IoCompletionPort *port, size_t *out_depth);

/* Creates a one-shot reservation for the oldest unreserved packet. Its borrowed
 * waitable signals on reservation or port close. Keep the reservation alive
 * through the wait. Release returns an unclaimed packet to an open port. */
RuntimeStatus io_completion_port_reserve(IoCompletionPort *, SynchronizationDomain *,
                                         IoCompletionReservation **out_reservation);
ServerObject *io_completion_reservation_waitable(IoCompletionReservation *);
/* Returns TIMED_OUT while pending, CLOSED after close, or one packet on success.
 * A packet previously acquired by the reservation survives port close. */
RuntimeStatus io_completion_reservation_take(IoCompletionReservation *, IoCompletionPacket *, IoCompletionWait *);
void io_completion_reservation_release(IoCompletionReservation *);

/* Resolves a guest completion-port handle and creates an owned reservation. */
RuntimeStatus async_io_reserve_completion(RuntimeContext *, GuestProcess *, ServerHandle,
                                           IoCompletionReservation **out_reservation);

/* Associates an overlapped handle once. The endpoint and its operations retain the port. */
RuntimeStatus async_queue_associate_port(AsyncQueue *queue, uint32_t process_id, ServerHandle handle,
                                         IoCompletionPort *port, uint64_t key);
/* Adds notification modes to an overlapped handle. New operations snapshot the modes. */
RuntimeStatus async_queue_set_completion_mode(AsyncQueue *queue, uint32_t process_id, ServerHandle handle,
                                               uint32_t flags);
/* Posts a provider-completed result using the handle's current association and modes. */
RuntimeStatus async_queue_post_completion(AsyncQueue *queue, uint32_t process_id, ServerHandle handle,
                                           uint64_t value, AsyncResult result, bool was_pending);

enum {
    ASYNC_OPCODE_REGISTER = 132,
    ASYNC_OPCODE_CANCEL = 133,
    ASYNC_OPCODE_GET_ASYNC_RESULT = 134,
    ASYNC_OPCODE_SET_ASYNC_DIRECT_RESULT = 135,
    ASYNC_OPCODE_CREATE_COMPLETION = 264,
    ASYNC_OPCODE_ADD_COMPLETION = 266,
    ASYNC_OPCODE_REMOVE_COMPLETION = 267,
    ASYNC_OPCODE_QUERY_COMPLETION = 269,
    ASYNC_OPCODE_SET_COMPLETION_INFO = 270,
    ASYNC_OPCODE_ADD_FD_COMPLETION = 271,
    ASYNC_OPCODE_SET_FD_COMPLETION_MODE = 272
};

/* Native ServerBus payloads. The Wine bridge translates wire requests and owns guest addresses.
 * REGISTER uses AsyncRegistration / AsyncSubmission. GET uses AsyncOperationId / AsyncResult.
 * CREATE takes no payload and returns ServerHandle. QUERY takes ServerHandle and returns size_t.
 * CANCEL returns size_t. Other replies are empty except REMOVE.
 */
typedef struct AsyncCancelRequest {
    ServerHandle handle;
    uint64_t iosb;
    uint32_t thread_id;
} AsyncCancelRequest;

typedef struct AsyncSetResultRequest {
    AsyncOperationId id;
    AsyncResult result;
    bool mark_pending;
} AsyncSetResultRequest;

typedef struct IoCompletionPostRequest {
    ServerHandle port;
    IoCompletionPacket packet;
} IoCompletionPostRequest;

typedef struct IoCompletionRemoveRequest {
    ServerHandle port;
    uint64_t timeout_nanoseconds;
} IoCompletionRemoveRequest;

typedef struct IoCompletionRemoveReply {
    IoCompletionPacket packet;
    IoCompletionWait wait;
} IoCompletionRemoveReply;

typedef struct IoCompletionAssociateRequest {
    ServerHandle handle;
    ServerHandle port;
    uint64_t key;
} IoCompletionAssociateRequest;

typedef struct IoCompletionFilePostRequest {
    ServerHandle handle;
    uint64_t value;
    AsyncResult result;
    bool was_pending;
} IoCompletionFilePostRequest;

typedef struct IoCompletionModeRequest {
    ServerHandle handle;
    uint32_t flags;
} IoCompletionModeRequest;

extern const RuntimeModule async_io_module;

/* The process provider binds a live GuestProcess to its PID before async dispatch and
 * quiesces its I/O callers before exit. The callback table is copied per process.
 * On exit the module cancels its operations and closes its ports.
 */
RuntimeStatus async_io_bind_process(RuntimeContext *context, GuestProcess *process, uint32_t process_id,
                                    const AsyncDeliveryOps *delivery, void *delivery_context);
/* Returns the shared queue borrowed for the initialized runtime's lifetime. */
AsyncQueue *async_io_runtime_queue(RuntimeContext *context);
RuntimeStatus async_io_close_port(RuntimeContext *context, GuestProcess *process, ServerHandle handle);
/* Creates or opens a named port. The returned handle owns one reference until close. */
RuntimeStatus async_io_named_completion(RuntimeContext *, GuestProcess *, const char *name, bool ignore_case,
    bool create, bool open_existing, ServerHandle *out_handle, bool *created);
/* Returns a retained waitable signaled while the port has queued packets. */
RuntimeStatus async_io_completion_waitable(RuntimeContext *, GuestProcess *, ServerHandle, ServerObject **);
/* Compares the port objects held by two handles of the given process. */
RuntimeStatus async_io_same_completion(RuntimeContext *, GuestProcess *, ServerHandle, ServerHandle, bool *same);

#ifdef __cplusplus
}
#endif

#endif
