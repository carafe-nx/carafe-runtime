#include "networking_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

enum {
    AFD_RESET_STATUS_INDEX = 4,
    AFD_CONNECT_ERROR_STATUS_INDEX = 8,
    AFD_TERMINAL_EVENTS = NETWORK_AFD_HUP | NETWORK_AFD_RESET | NETWORK_AFD_CLOSE,
    AFD_CONNECTION_EVENTS = NETWORK_AFD_CONNECT | NETWORK_AFD_CONNECT_ERROR,
    AFD_READINESS_BATCH = 32,
    AFD_READINESS_INTERVAL_NS = 10000000,
    AFD_NANOSECONDS_PER_SECOND = 1000000000
};

static RuntimeStatus update_event(Networking *networking, ServerObject *event, SynchronizationEventOperation operation)
{
    if (!event) {
        return RUNTIME_STATUS_OK;
    }
    SynchronizationEventRequest request = {.object = event, .operation = operation};
    bool previous;
    return networking->event_operations->event_op(&request, &previous);
}

RuntimeStatus network_socket_select_events(Networking *networking, NetworkSocketKey key, uint32_t mask,
                                           ServerObject *event)
{
    if (!networking || (mask & ~NETWORK_AFD_ALL_EVENTS) || (!mask && event)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (event) {
        if (!networking->event_operations) {
            return RUNTIME_STATUS_NOT_SUPPORTED;
        }
        SynchronizationEventState state;
        RuntimeStatus status = networking->event_operations->query_event(event, &state);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
        status = server_object_retain(event);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
    }
    if (pthread_mutex_lock(&networking->lock)) {
        server_object_release(event);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    NetworkSocket *socket = network_find_socket(networking, key);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (socket) {
        status = socket->pending_events.generation == UINT64_MAX ? RUNTIME_STATUS_LIMIT_REACHED :
                 update_event(networking, event, SYNCHRONIZATION_RESET_EVENT);
        if (status == RUNTIME_STATUS_OK) {
            ServerObject *previous = socket->event;
            socket->event = event;
            socket->event_mask = mask;
            socket->nonblocking = socket->nonblocking || mask != 0;
            socket->previous_events = 0;
            socket->signal_pending = false;
            socket->pending_events = (NetworkAfdEvents){.generation = socket->pending_events.generation + 1};
            event = previous;
        }
    }
    pthread_mutex_unlock(&networking->lock);
    server_object_release(event);
    return status;
}

typedef struct NetworkReadinessSample {
    NetworkSocketKey key;
    uint32_t interests;
    bool accepting;
    bool connecting;
} NetworkReadinessSample;

static bool socket_operation_pending(Networking *networking, uint32_t process_id, atomic_uint_fast64_t *last)
{
    uint_fast64_t id = atomic_load_explicit(last, memory_order_relaxed);
    if (!id)
        return false;
    AsyncResult result;
    RuntimeStatus status = async_queue_get_result(networking->queue, process_id, id, &result);
    if (status == RUNTIME_STATUS_NOT_FOUND) {
        atomic_compare_exchange_strong_explicit(last, &id, 0, memory_order_relaxed, memory_order_relaxed);
        return false;
    }
    return true;
}

static size_t collect_readiness(Networking *networking, uint64_t before,
                                NetworkReadinessSample samples[AFD_READINESS_BATCH])
{
    size_t count = 0;
    for (NetworkSocket *socket = networking->sockets; socket && count < AFD_READINESS_BATCH; socket = socket->next) {
        if (socket->transitioning || (before && socket->key.generation >= before))
            continue;
        uint32_t interests = socket->event_mask | (socket->connecting ? NETWORK_AFD_CONNECT : 0);
        if (socket_operation_pending(networking, socket->key.process_id, &socket->last_read_operation))
            interests |= NETWORK_AFD_READ | NETWORK_AFD_ACCEPT;
        if (socket_operation_pending(networking, socket->key.process_id, &socket->last_write_operation))
            interests |= NETWORK_AFD_WRITE;
        bool accepting = socket->accepts && socket->accepts->operation_id;
        bool connecting = socket->connect && socket->connect->operation_id;
        if (interests || accepting || connecting)
            samples[count++] = (NetworkReadinessSample){socket->key, interests, accepting, connecting};
    }
    return count;
}

static void wait_for_readiness_sample(Networking *networking)
{
    if (!networking->sockets) {
        if (pthread_cond_wait(&networking->readiness_changed, &networking->lock))
            abort();
        return;
    }
    struct timespec deadline;
    if (clock_gettime(CLOCK_REALTIME, &deadline))
        abort();
    deadline.tv_nsec += AFD_READINESS_INTERVAL_NS;
    if (deadline.tv_nsec >= AFD_NANOSECONDS_PER_SECOND) {
        ++deadline.tv_sec;
        deadline.tv_nsec -= AFD_NANOSECONDS_PER_SECOND;
    }
    int status = pthread_cond_timedwait(&networking->readiness_changed, &networking->lock, &deadline);
    if (status && status != ETIMEDOUT)
        abort();
}

static void *run_socket_readiness(void *context)
{
    Networking *networking = context;
    uint64_t before = 0;
    NetworkReadinessSample samples[AFD_READINESS_BATCH];
    if (pthread_mutex_lock(&networking->lock))
        abort();
    while (!networking->readiness_stopping) {
        size_t count = collect_readiness(networking, before, samples);
        pthread_mutex_unlock(&networking->lock);
        for (size_t index = 0; index < count; ++index) {
            if (samples[index].accepting)
                network_progress_accept(networking, samples[index].key);
            if (samples[index].connecting)
                network_progress_connect(networking, samples[index].key);
            if (!samples[index].interests)
                continue;
            NetworkAfdEvents events;
            RuntimeStatus status = network_socket_poll(networking, samples[index].key, samples[index].interests,
                                                       &events, NULL);
            if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND && status != RUNTIME_STATUS_BUSY)
                fprintf(stderr, "network readiness sample failed (%s)\n", runtime_status_to_string(status));
        }
        if (pthread_mutex_lock(&networking->lock))
            abort();
        if (count < AFD_READINESS_BATCH && !networking->readiness_stopping)
            wait_for_readiness_sample(networking);
        before = count == AFD_READINESS_BATCH ? samples[count - 1].key.generation : 0;
    }
    pthread_mutex_unlock(&networking->lock);
    return NULL;
}

RuntimeStatus network_start_readiness(Networking *networking)
{
    if (pthread_create(&networking->readiness_thread, NULL, run_socket_readiness, networking))
        return RUNTIME_STATUS_INTERNAL_ERROR;
    networking->readiness_started = true;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus network_socket_take_events(Networking *networking, NetworkSocketKey key,
                                         NetworkAfdEvents *out_events)
{
    if (!networking || !out_events) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (pthread_mutex_lock(&networking->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    NetworkSocket *socket = network_find_socket(networking, key);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (socket) {
        status = update_event(networking, socket->event, SYNCHRONIZATION_RESET_EVENT);
        if (status == RUNTIME_STATUS_OK) {
            *out_events = socket->pending_events;
            socket->pending_events = (NetworkAfdEvents){.generation = out_events->generation};
            socket->signal_pending = false;
        }
    }
    pthread_mutex_unlock(&networking->lock);
    return status;
}

static void record_connection_result(NetworkSocket *socket, uint32_t *events, uint32_t error_status)
{
    if (socket->connecting && (*events & AFD_CONNECTION_EVENTS)) {
        socket->connecting = false;
        socket->connection_events = *events & AFD_CONNECTION_EVENTS;
        socket->connection_status = error_status;
    }
    *events |= socket->connection_events;
}

static RuntimeStatus latch_events(Networking *networking, NetworkSocket *socket, const NetworkAfdEvents *sample)
{
    uint32_t observed = sample->events & socket->event_mask;
    uint32_t new_events = observed & ~socket->previous_events & ~socket->pending_events.events;
    if (new_events) {
        if (socket->pending_events.generation == UINT64_MAX) {
            return RUNTIME_STATUS_LIMIT_REACHED;
        }
        for (size_t index = 0; index < NETWORK_AFD_STATUS_COUNT; ++index) {
            if (new_events & (UINT32_C(1) << index)) {
                socket->pending_events.statuses[index] = sample->statuses[index];
            }
        }
        socket->pending_events.events |= new_events;
        ++socket->pending_events.generation;
        socket->signal_pending = socket->event != NULL;
    }
    socket->previous_events = observed;
    if (socket->signal_pending) {
        RuntimeStatus status = update_event(networking, socket->event, SYNCHRONIZATION_SET_EVENT);
        socket->signal_pending = status != RUNTIME_STATUS_OK;
        return status;
    }
    return RUNTIME_STATUS_OK;
}

static uint32_t readiness_directions(uint32_t events, uint32_t interests)
{
    if (events & (AFD_TERMINAL_EVENTS | NETWORK_AFD_CONNECT_ERROR)) {
        return ASYNC_READ | ASYNC_WRITE;
    }
    uint32_t directions = 0;
    if ((events & (NETWORK_AFD_READ | NETWORK_AFD_ACCEPT)) &&
        (interests & (NETWORK_AFD_READ | NETWORK_AFD_ACCEPT))) {
        directions |= ASYNC_READ;
    }
    if ((events & NETWORK_AFD_WRITE) && (interests & NETWORK_AFD_WRITE)) {
        directions |= ASYNC_WRITE;
    }
    return directions;
}

RuntimeStatus network_socket_poll(Networking *networking, NetworkSocketKey key, uint32_t interests,
                                  NetworkAfdEvents *out_events, NetworkError *out_error)
{
    if (!networking || !out_events || (interests & ~NETWORK_AFD_ALL_EVENTS)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    network_transport_status(0, out_error);
    if (pthread_mutex_lock(&networking->lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    NetworkSocket *socket = network_find_socket(networking, key);
    if (!socket) {
        pthread_mutex_unlock(&networking->lock);
        return RUNTIME_STATUS_NOT_FOUND;
    }
    uint32_t sampled_interests = interests | socket->event_mask;
    if (socket->listening && (sampled_interests & NETWORK_AFD_READ)) {
        sampled_interests |= NETWORK_AFD_ACCEPT;
    }
    NetworkAfdEvents sample = {0};
    int socket_error = 0;
    int error = networking->backend.poll(networking->backend_context, socket->transport, sampled_interests,
                                          socket->listening, socket->connecting, &sample.events, &socket_error);
    RuntimeStatus status = network_transport_status(error, out_error);
    uint32_t directions = 0;
    AsyncEndpointId readiness_id = socket->readiness_id;
    if (status == RUNTIME_STATUS_OK) {
        uint32_t error_status = network_error_from_errno(socket_error).ntstatus;
        record_connection_result(socket, &sample.events, error_status);
        sample.statuses[AFD_RESET_STATUS_INDEX] = error_status;
        sample.statuses[AFD_CONNECT_ERROR_STATUS_INDEX] = socket->connection_status;
        status = latch_events(networking, socket, &sample);
        directions = readiness_directions(sample.events, sampled_interests);
        out_events->generation = socket->pending_events.generation;
        uint32_t visible = interests | AFD_TERMINAL_EVENTS;
        if (interests & NETWORK_AFD_CONNECT) {
            visible |= NETWORK_AFD_CONNECT_ERROR;
        }
        out_events->events = sample.events & visible;
        for (size_t index = 0; index < NETWORK_AFD_STATUS_COUNT; ++index) {
            out_events->statuses[index] = out_events->events & (UINT32_C(1) << index) ? sample.statuses[index] : 0;
        }
    }
    pthread_mutex_unlock(&networking->lock);
    if (directions) {
        RuntimeStatus notify_status = async_poller_notify(async_queue_poller(networking->queue), readiness_id, directions);
        if (status == RUNTIME_STATUS_OK) {
            status = notify_status;
        }
    }
    return status;
}
