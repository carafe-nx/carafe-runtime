#ifndef CARAFE_ASYNC_INTERNAL_H
#define CARAFE_ASYNC_INTERNAL_H

#include "async_io.h"

#include <pthread.h>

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
    size_t operation_count;
    AsyncEndpointOps operations;
    void *context;
    IoCompletionPort *port;
    uint64_t completion_key;
    uint32_t completion_flags;
} AsyncEndpoint;

typedef struct PendingAsyncOperation {
    struct PendingAsyncOperation *next;
    AsyncOperation operation;
    AsyncOperationState state;
    AsyncResult result;
    bool was_pending;
    AsyncEndpoint *endpoint;
    const AsyncDeliveryOps *delivery;
    void *delivery_context;
    IoCompletionPort *port;
    uint64_t completion_key;
    uint32_t completion_flags;
} PendingAsyncOperation;

struct AsyncPoller {
    AsyncQueue *queue;
    AsyncEndpoint *endpoints;
    AsyncEndpointId last_id;
};

struct AsyncQueue {
    pthread_mutex_t lock;
    AsyncPoller poller;
    PendingAsyncOperation *head;
    PendingAsyncOperation **tail;
    AsyncOperationId last_id;
};

AsyncEndpoint *async_find_endpoint(AsyncPoller *poller, uint32_t process_id, ServerHandle handle);
void async_retire_endpoint(AsyncEndpoint *endpoint);
void async_release_endpoint_operation(AsyncEndpoint *endpoint);
RuntimeStatus async_finish_operation(AsyncQueue *queue, PendingAsyncOperation **link, AsyncResult result);
RuntimeStatus async_abort_queued_endpoint_operations(AsyncQueue *queue, AsyncEndpoint *endpoint);
bool async_should_post(AsyncResult result, bool was_pending, uint32_t flags);
RuntimeStatus io_completion_port_retain_open(IoCompletionPort *port);

#endif
