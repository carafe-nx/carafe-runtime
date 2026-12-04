#ifndef CARAFE_NETWORKING_INTERNAL_H
#define CARAFE_NETWORKING_INTERNAL_H

#include "networking.h"

#include <pthread.h>

#include "async_io.h"
#include "synchronization.h"

enum {
    NETWORK_AFD_ALL_EVENTS = (NETWORK_AFD_CONNECT_ERROR << 1) - 1,
    NETWORK_LOOPBACK_INTERFACE_TYPE = 24
};

typedef struct NetworkSocket {
    struct NetworkSocket *next;
    NetworkSocketKey key;
    NetworkSocketParameters parameters;
    NetworkTransport transport;
    AsyncEndpointId readiness_id;
    ServerObject *event;
    NetworkAfdEvents pending_events;
    uint32_t event_mask;
    uint32_t previous_events;
    uint32_t connection_events;
    uint32_t connection_status;
    size_t in_flight_calls;
    bool transitioning;
    bool connecting;
    bool listening;
    bool signal_pending;
} NetworkSocket;

struct Networking {
    pthread_mutex_t lock;
    AsyncQueue *queue;
    NetworkBackendOps backend;
    void *backend_context;
    const SynchronizationDirectOps *event_operations;
    NetworkSocket *sockets;
    uint64_t last_socket_generation;
};

NetworkSocket *network_find_socket(Networking *networking, NetworkSocketKey key);
RuntimeStatus network_pin_socket(Networking *networking, NetworkSocketKey key, NetworkSocket **out_socket);
RuntimeStatus network_unpin_socket(Networking *networking, NetworkSocket *socket);
RuntimeStatus network_transport_status(int error_number, NetworkError *out_error);
bool network_family_valid(uint16_t family);
bool network_family_filter_valid(uint16_t family);
uint8_t network_prefix_length(const uint8_t *mask, size_t size);

RuntimeStatus network_backend_initialize(void);
void network_backend_shutdown(void);
extern const NetworkBackendOps network_backend_operations;
#ifdef __SWITCH__
RuntimeStatus network_switch_nsi_query(void *context, NetworkNsiTable table, uint16_t family,
                                       uint32_t interface_index, void *rows, size_t capacity, size_t *out_count);
#endif

#endif
