#ifndef CARAFE_SYNCHRONIZATION_H
#define CARAFE_SYNCHRONIZATION_H

#include <stdbool.h>
#include "server_bus.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SynchronizationDomain SynchronizationDomain;
typedef struct SynchronizationThread SynchronizationThread;
typedef struct WaitQueue WaitQueue;

enum { SYNCHRONIZATION_MAX_WAIT_OBJECTS = 64 };
#define SYNCHRONIZATION_INFINITE UINT64_MAX

typedef enum SynchronizationOpcode {
    SYNCHRONIZATION_SELECT = 29,
    SYNCHRONIZATION_CREATE_EVENT = 30,
    SYNCHRONIZATION_EVENT_OP = 31,
    SYNCHRONIZATION_QUERY_EVENT = 32,
    SYNCHRONIZATION_OPEN_EVENT = 33,
    SYNCHRONIZATION_CREATE_KEYED_EVENT = 34,
    SYNCHRONIZATION_OPEN_KEYED_EVENT = 35,
    SYNCHRONIZATION_CREATE_MUTEX = 36,
    SYNCHRONIZATION_RELEASE_MUTEX = 37,
    SYNCHRONIZATION_OPEN_MUTEX = 38,
    SYNCHRONIZATION_QUERY_MUTEX = 39,
    SYNCHRONIZATION_CREATE_SEMAPHORE = 40,
    SYNCHRONIZATION_RELEASE_SEMAPHORE = 41,
    SYNCHRONIZATION_QUERY_SEMAPHORE = 42,
    SYNCHRONIZATION_OPEN_SEMAPHORE = 43,
    SYNCHRONIZATION_CREATE_TIMER = 100,
    SYNCHRONIZATION_OPEN_TIMER = 101,
    SYNCHRONIZATION_SET_TIMER = 102,
    SYNCHRONIZATION_CANCEL_TIMER = 103,
    SYNCHRONIZATION_QUERY_TIMER = 104
} SynchronizationOpcode;

typedef enum SynchronizationKind {
    SYNCHRONIZATION_EVENT,
    SYNCHRONIZATION_MUTEX,
    SYNCHRONIZATION_SEMAPHORE,
    SYNCHRONIZATION_KEYED_EVENT,
    SYNCHRONIZATION_TIMER
} SynchronizationKind;

typedef enum SynchronizationEventOperation {
    SYNCHRONIZATION_PULSE_EVENT,
    SYNCHRONIZATION_SET_EVENT,
    SYNCHRONIZATION_RESET_EVENT
} SynchronizationEventOperation;

typedef enum SynchronizationWaitReason {
    SYNCHRONIZATION_SIGNALED,
    SYNCHRONIZATION_ABANDONED,
    SYNCHRONIZATION_TIMED_OUT,
    SYNCHRONIZATION_ALERTED,
    SYNCHRONIZATION_USER_APC,
    SYNCHRONIZATION_KERNEL_APC,
    SYNCHRONIZATION_THREAD_EXITED,
    SYNCHRONIZATION_THREAD_STOPPED
} SynchronizationWaitReason;

typedef struct SynchronizationWaitResult {
    SynchronizationWaitReason reason;
    size_t index;
    uintptr_t apc;
} SynchronizationWaitResult;

/* Readiness does not consume. Both callbacks run under the domain lock, and
 * ready state must remain consumable until consume runs. Neither may block or reenter.
 * Consume returns true when acquiring abandoned state. Destroy is optional. */
typedef struct WaitableOps {
    bool (*is_ready)(void *state, const SynchronizationThread *thread);
    bool (*consume)(void *state, SynchronizationThread *thread);
    void (*destroy)(void *state);
} WaitableOps;

/* Creates an owned reference usable in waits or in a core handle table.
 * Borrows ops until final release and transfers state cleanup on success. */
RuntimeStatus synchronization_waitable_create(SynchronizationDomain *domain, const WaitableOps *operations,
                                              void *state, ServerObject **out_object);
WaitQueue *synchronization_wait_queue(const ServerObject *object);

/* Updates a custom waitable and reevaluates queued waits under its domain lock.
 * The queue is borrowed from a live reference. Update must not block or reenter. */
RuntimeStatus synchronization_wait_queue_update(WaitQueue *queue, void (*update)(void *, void *),
                                                void *argument);

/* Borrows the active runtime's synchronization domain. */
SynchronizationDomain *synchronization_get_domain(const RuntimeContext *context);

/* The guest thread owner creates one token per thread, calls exit before its
 * execution state is discarded, and destroys it after all calls have returned.
 * Exit can run concurrently with a blocked wait. One wait per token is allowed. */
RuntimeStatus synchronization_thread_create(SynchronizationDomain *domain, SynchronizationThread **out_thread);
RuntimeStatus synchronization_thread_exit(SynchronizationThread *thread);
/* Interrupts waits for termination, or delays only for suspension. Neither abandons owned mutexes. */
RuntimeStatus synchronization_thread_set_stop(SynchronizationThread *thread, bool suspended, bool terminating);
/* Reports whether the thread is currently parked in an interruptible delay. */
RuntimeStatus synchronization_thread_delay_pending(SynchronizationThread *thread, bool *out_pending);
RuntimeStatus synchronization_thread_destroy(SynchronizationThread *thread);
RuntimeStatus synchronization_thread_alert(SynchronizationThread *thread);
RuntimeStatus synchronization_queue_apc(SynchronizationThread *thread, bool kernel, uintptr_t apc);

/* Server payloads use already-resolved, borrowed object references from the
 * bridge. Create and open reply with one owned reference. Names are optional
 * normalized namespace keys on create, mandatory on open, and copied on create. */
typedef struct SynchronizationCreateRequest {
    const char *name;
    union {
        struct { bool manual_reset; bool signaled; } event;
        struct { SynchronizationThread *initial_owner; } mutex;
        struct { uint32_t count; uint32_t maximum; } semaphore;
        struct { bool manual_reset; } timer;
    } initial;
} SynchronizationCreateRequest;

typedef struct SynchronizationCreateReply {
    ServerObject *object;
    bool created;
} SynchronizationCreateReply;

typedef struct SynchronizationOpenRequest {
    const char *name;
} SynchronizationOpenRequest;

RuntimeStatus synchronization_create(SynchronizationDomain *domain, SynchronizationKind kind,
                                     const SynchronizationCreateRequest *request,
                                     SynchronizationCreateReply *out_reply);
RuntimeStatus synchronization_open(SynchronizationDomain *domain, SynchronizationKind kind,
                                   const char *name, ServerObject **out_object);

typedef struct SynchronizationObjectRequest {
    ServerObject *object;
} SynchronizationObjectRequest;

typedef struct SynchronizationEventRequest {
    ServerObject *object;
    SynchronizationEventOperation operation;
} SynchronizationEventRequest;

typedef struct SynchronizationEventState {
    bool manual_reset;
    bool signaled;
} SynchronizationEventState;

/* Changes a borrowed event and reports its previous state. */
RuntimeStatus synchronization_operate_event(const SynchronizationEventRequest *request, bool *out_previous);

typedef struct SynchronizationMutexRequest {
    ServerObject *object;
    SynchronizationThread *thread;
} SynchronizationMutexRequest;

typedef struct SynchronizationMutexState {
    uint32_t recursion;
    bool owned_by_thread;
    bool abandoned;
} SynchronizationMutexState;

typedef struct SynchronizationSemaphoreRequest {
    ServerObject *object;
    uint32_t count;
} SynchronizationSemaphoreRequest;

typedef struct SynchronizationSemaphoreState {
    uint32_t count;
    uint32_t maximum;
} SynchronizationSemaphoreState;

typedef struct SynchronizationTimerRequest {
    ServerObject *object;
    uint64_t delay_nanoseconds;
    uint64_t period_nanoseconds;
} SynchronizationTimerRequest;

typedef struct SynchronizationTimerState {
    bool signaled;
    bool armed;
    uint64_t remaining_nanoseconds;
} SynchronizationTimerState;

/* Set replaces the schedule and clears signaled state. Cancel disarms and
 * clears signaled state. Both report the previous signaled state. */
RuntimeStatus synchronization_set_timer(const SynchronizationTimerRequest *request, bool *out_previous);
RuntimeStatus synchronization_cancel_timer(ServerObject *object, bool *out_previous);
RuntimeStatus synchronization_query_timer(ServerObject *object, SynchronizationTimerState *out_state);

/* Keep the request and its borrowed references live until the call returns.
 * All timeouts are relative nanoseconds or SYNCHRONIZATION_INFINITE. Wait-any
 * takes the lowest ready index. Wait-all consumes nothing until all are ready
 * and rejects duplicate objects. Index is SIZE_MAX when no object was acquired.
 * An optional signal performs signal-and-wait. A zero count is an interruptible
 * sleep. A keyed event selects a separate rendezvous with an opposite operation. */
typedef struct SynchronizationSelectRequest {
    SynchronizationThread *thread;
    ServerObject *const *objects;
    size_t count;
    uint64_t timeout_nanoseconds;
    bool wait_all;
    bool alertable;
    ServerObject *signal;
    ServerObject *keyed_event;
    uintptr_t key;
    bool release_key;
} SynchronizationSelectRequest;

RuntimeStatus synchronization_select(const SynchronizationSelectRequest *request,
                                     SynchronizationWaitResult *out_result);

/* Compare and enqueue atomically against address wakes in the same domain.
 * The caller keeps the naturally aligned 1, 2, 4 or 8 byte address live and
 * accesses it atomically. A mismatch succeeds without blocking. */
RuntimeStatus synchronization_address_wait(SynchronizationThread *thread, const void *address,
                                           const void *expected, size_t size, uint64_t timeout_nanoseconds,
                                           SynchronizationWaitResult *out_result);
RuntimeStatus synchronization_address_wake(SynchronizationDomain *domain, const void *address,
                                           uint32_t maximum_waiters, uint32_t *out_woken);

/* A direct opcode returns BUSY without changing state when it must run via
 * the queued/server path. Event and release replies return previous state. */
typedef struct SynchronizationDirectOps {
    RuntimeStatus (*select)(const SynchronizationSelectRequest *, SynchronizationWaitResult *);
    RuntimeStatus (*event_op)(const SynchronizationEventRequest *, bool *);
    RuntimeStatus (*query_event)(ServerObject *, SynchronizationEventState *);
    RuntimeStatus (*release_mutex)(const SynchronizationMutexRequest *, uint32_t *);
    RuntimeStatus (*query_mutex)(const SynchronizationMutexRequest *, SynchronizationMutexState *);
    RuntimeStatus (*release_semaphore)(const SynchronizationSemaphoreRequest *, uint32_t *);
    RuntimeStatus (*query_semaphore)(ServerObject *, SynchronizationSemaphoreState *);
    RuntimeStatus (*address_wait)(SynchronizationThread *, const void *, const void *, size_t, uint64_t,
                                  SynchronizationWaitResult *);
    RuntimeStatus (*address_wake)(SynchronizationDomain *, const void *, uint32_t, uint32_t *);
} SynchronizationDirectOps;

/* Borrows the static direct table, or returns NULL if the module is inactive.
 * The bridge may cache the table while the runtime is active.
 * HotPath futex wait returns BUSY on timeout and OK on wake or value mismatch. */
const SynchronizationDirectOps *synchronization_get_direct_ops(const RuntimeContext *context);

extern const RuntimeModule synchronization_module;

#ifdef __cplusplus
}
#endif

#endif
