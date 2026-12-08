#ifndef CARAFE_ASYNC_INTERNAL_H
#define CARAFE_ASYNC_INTERNAL_H

#include "async_io.h"

#include <pthread.h>
#include <stdatomic.h>

typedef enum AsyncOperationState {
    ASYNC_OPERATION_WAITING,
    ASYNC_OPERATION_READY,
    ASYNC_OPERATION_RUNNING
} AsyncOperationState;

typedef struct AsyncEndpoint {
    struct AsyncEndpoint *next;
    AsyncEndpointId id;
    uint32_t process_id;
    ServerHandle handle;
    uint32_t directions;
    bool overlapped;
    bool retired;
    atomic_size_t references;
    AsyncEndpointOps operations;
    void *context;
    IoCompletionPort *port;
    uint64_t completion_key;
    uint32_t completion_flags;
} AsyncEndpoint;

typedef struct PendingAsyncOperation {
    struct PendingAsyncOperation *next;
    struct PendingAsyncOperation *delivery_next;
    struct PendingAsyncOperation **delivery_link;
    AsyncOperation operation;
    AsyncOperationState state;
    AsyncResult result;
    bool was_pending;
    bool terminal;
    bool aborted;
    size_t wake_count;
    AsyncEndpoint *endpoint;
    AsyncDeliveryOps delivery;
    void *delivery_context;
    IoCompletionPort *port;
    uint64_t completion_key;
    uint32_t completion_flags;
} PendingAsyncOperation;

typedef struct AsyncCompletionList {
    PendingAsyncOperation *head;
    PendingAsyncOperation **tail;
} AsyncCompletionList;

struct AsyncPoller {
    AsyncQueue *queue;
    AsyncEndpoint *endpoints;
    AsyncEndpointId last_id;
};

struct AsyncQueue {
    pthread_mutex_t lock;
    pthread_cond_t callbacks_done;
    AsyncPoller poller;
    PendingAsyncOperation *head;
    PendingAsyncOperation **tail;
    PendingAsyncOperation *delivering;
    AsyncOperationId last_id;
    atomic_size_t ready_count;
    size_t cleanup_waiters;
    bool closing;
};

AsyncEndpoint *async_find_endpoint(AsyncPoller *poller, uint32_t process_id, ServerHandle handle);
void async_release_endpoint(AsyncEndpoint *endpoint);
void async_finish_operation(AsyncQueue *queue, PendingAsyncOperation **link, AsyncResult result,
                            bool aborted, AsyncCompletionList *completions);
void async_abort_queued_endpoint_operations(AsyncQueue *queue, AsyncEndpoint *endpoint,
                                            AsyncCompletionList *completions);
RuntimeStatus async_deliver_completions(AsyncQueue *queue, AsyncCompletionList *completions);
RuntimeStatus async_deliver_wake(AsyncQueue *queue, PendingAsyncOperation *pending);
bool async_should_post(AsyncResult result, bool was_pending, uint32_t flags);
RuntimeStatus io_completion_port_retain_open(IoCompletionPort *port);
RuntimeStatus async_lookup_completion_port(RuntimeContext *, GuestProcess *, ServerHandle, IoCompletionPort **);
RuntimeStatus async_port_waitable(IoCompletionPort *, SynchronizationDomain *,
    RuntimeStatus (*create)(SynchronizationDomain *, bool, ServerObject **),
    RuntimeStatus (*update)(ServerObject *, bool), ServerObject **);
RuntimeStatus async_create_completion_reservation(IoCompletionPort *, void *domain,
    RuntimeStatus (*create_waitable)(void *domain, IoCompletionReservation *, ServerObject **),
    RuntimeStatus (*notify_waitable)(ServerObject *), IoCompletionReservation **);
bool async_completion_reservation_ready(const IoCompletionReservation *);
void async_publish_completion_reservation(IoCompletionReservation *);
void async_destroy_completion_reservation(IoCompletionReservation *);

#endif
