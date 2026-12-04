#include "networking_internal.h"

enum {
    AFD_RESET_STATUS_INDEX = 4,
    AFD_CONNECT_ERROR_STATUS_INDEX = 8,
    AFD_TERMINAL_EVENTS = NETWORK_AFD_HUP | NETWORK_AFD_RESET | NETWORK_AFD_CLOSE,
    AFD_CONNECTION_EVENTS = NETWORK_AFD_CONNECT | NETWORK_AFD_CONNECT_ERROR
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
