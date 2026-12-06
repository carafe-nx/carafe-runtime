#ifndef CARAFE_SYNCHRONIZATION_INTERNAL_H
#define CARAFE_SYNCHRONIZATION_INTERNAL_H

#include <stdatomic.h>
#include "platform.h"
#include "synchronization.h"

enum {
    SYNCHRONIZATION_WAITABLE_OBJECT = 0x53594e43,
    SYNCHRONIZATION_CUSTOM = SYNCHRONIZATION_TIMER + 1,
    SYNCHRONIZATION_ADDRESS_BUCKETS = 64,
    SYNCHRONIZATION_NANOSECONDS_PER_SECOND = 1000000000
};

typedef struct SyncSleep SyncSleep;
typedef struct WaitLink WaitLink;
typedef struct Rendezvous Rendezvous;
typedef struct PendingApc PendingApc;

typedef struct ApcQueue {
    PendingApc *first;
    PendingApc *last;
} ApcQueue;

struct SynchronizationDomain {
    SyncPlatformLock lock;
    atomic_size_t references;
    const RuntimeContext *context;
    SynchronizationDomain *next;
    WaitQueue *named_objects;
    Rendezvous *address_buckets[SYNCHRONIZATION_ADDRESS_BUCKETS];
};

struct SynchronizationThread {
    SynchronizationDomain *domain;
    WaitQueue *owned_mutexes;
    SyncSleep *sleep;
    ApcQueue kernel_apcs;
    ApcQueue user_apcs;
    bool alerted;
    bool exited;
    bool suspended;
    bool terminating;
};

typedef struct MutexState {
    SynchronizationThread *owner;
    WaitQueue *previous_owned;
    WaitQueue *next_owned;
    uint32_t recursion;
    bool abandoned;
} MutexState;

typedef struct TimerState {
    uint64_t deadline;
    uint64_t period;
    bool manual_reset;
    bool signaled;
} TimerState;

struct WaitQueue {
    SynchronizationDomain *domain;
    size_t references;
    int kind;
    const WaitableOps *operations;
    void *state;
    WaitLink *first;
    WaitLink *last;
    WaitQueue *next_named;
    union {
        SynchronizationEventState event;
        MutexState mutex;
        SynchronizationSemaphoreState semaphore;
        TimerState timer;
        Rendezvous *keyed_waiters;
    } value;
    char name[];
};

struct SyncSleep {
    SynchronizationThread *thread;
    SyncPlatformCondition condition;
    SynchronizationWaitResult result;
    void (*detach)(SyncSleep *);
    uint64_t deadline;
    bool alertable;
    bool interruptible;
    bool is_delay;
    bool completed;
    bool blocked;
};

struct Rendezvous {
    SyncSleep sleep;
    Rendezvous **list;
    Rendezvous *next;
    uintptr_t key;
    bool release;
};

RuntimeStatus sync_lock(SynchronizationDomain *domain, bool direct);
void sync_unlock(SynchronizationDomain *domain);
void sync_domain_retain(SynchronizationDomain *domain);
void sync_domain_release(SynchronizationDomain *domain);
WaitQueue *sync_typed_queue(ServerObject *object, int kind);

uint64_t sync_now(void);
uint64_t sync_deadline(uint64_t now, uint64_t delay);
RuntimeStatus sync_sleep_initialize(SyncSleep *sleep);
RuntimeStatus sync_sleep_locked(SyncSleep *sleep, uint64_t (*recheck)(SyncSleep *),
                               SynchronizationWaitResult *out_result);
bool sync_interrupt_locked(SyncSleep *sleep);
void sync_complete_locked(SyncSleep *sleep, SynchronizationWaitReason reason, size_t index, uintptr_t apc);
void sync_notify_locked(WaitQueue *queue, uint64_t now);
void sync_recheck_locked(WaitQueue *queue);

void sync_rendezvous_append(Rendezvous **list, Rendezvous *waiter);
void sync_rendezvous_detach(SyncSleep *sleep);
RuntimeStatus sync_keyed_select(const SynchronizationSelectRequest *request,
                               SynchronizationWaitResult *out_result);
RuntimeStatus sync_select(const SynchronizationSelectRequest *request, SynchronizationWaitResult *out_result,
                          bool direct);

extern const WaitableOps sync_event_operations;
extern const WaitableOps sync_mutex_operations;
extern const WaitableOps sync_semaphore_operations;
extern const WaitableOps sync_timer_operations;

RuntimeStatus sync_event_op(const SynchronizationEventRequest *request, bool *out_previous, bool direct);
RuntimeStatus sync_query_event(ServerObject *object, SynchronizationEventState *out_state, bool direct);
void sync_set_event_locked(WaitQueue *queue);

void sync_acquire_mutex_locked(WaitQueue *queue, SynchronizationThread *thread);
void sync_unlink_mutex_locked(WaitQueue *queue);
void sync_abandon_mutexes_locked(SynchronizationThread *thread);
RuntimeStatus sync_release_mutex_locked(WaitQueue *queue, SynchronizationThread *thread, uint32_t *out_previous);
RuntimeStatus sync_release_mutex(const SynchronizationMutexRequest *request, uint32_t *out_previous, bool direct);
RuntimeStatus sync_query_mutex(const SynchronizationMutexRequest *request, SynchronizationMutexState *out_state,
                               bool direct);

RuntimeStatus sync_release_semaphore_locked(WaitQueue *queue, uint32_t count, uint32_t *out_previous);
RuntimeStatus sync_release_semaphore(const SynchronizationSemaphoreRequest *request, uint32_t *out_previous,
                                     bool direct);
RuntimeStatus sync_query_semaphore(ServerObject *object, SynchronizationSemaphoreState *out_state, bool direct);

void sync_refresh_timer_locked(WaitQueue *queue, uint64_t now);
RuntimeStatus sync_futex_wait(RuntimeContext *context, const uint32_t *address, uint32_t expected_value,
                              uint64_t timeout_nanoseconds);
RuntimeStatus sync_futex_wake(RuntimeContext *context, const uint32_t *address, uint32_t maximum_waiters);

#endif
