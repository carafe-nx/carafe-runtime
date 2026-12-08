#ifndef CARAFE_NETWORKING_H
#define CARAFE_NETWORKING_H

#include <stdbool.h>
#include "server_bus.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Networking Networking;
typedef struct NetworkSocket NetworkAcceptedSocket;
typedef struct AsyncQueue AsyncQueue;
typedef struct SynchronizationDirectOps SynchronizationDirectOps;
typedef uintptr_t NetworkTransport;

enum {
    NETWORK_FAMILY_UNSPECIFIED = 0,
    NETWORK_FAMILY_IPV4 = 2,
    NETWORK_FAMILY_IPV6 = 23,
    NETWORK_SOCKET_STREAM = 1,
    NETWORK_SOCKET_DATAGRAM = 2,
    NETWORK_IPV4_SOCKADDR_SIZE = 16,
    NETWORK_IPV6_SOCKADDR_SIZE = 28
};

typedef struct NetworkAddress {
    uint16_t family;
    uint16_t port;
    uint32_t flow_info;
    uint8_t bytes[16];
    uint32_t scope_id;
} NetworkAddress;

typedef struct NetworkError {
    uint32_t winsock;
    uint32_t ntstatus;
} NetworkError;

/* Translates exact BSD length/family and Win32 family layouts. Ports and flow info are
 * in network order on both sides. A short output returns LIMIT_REACHED and the required size. */
RuntimeStatus network_sockaddr_windows_to_bsd(const void *source, size_t source_size,
                                               void *destination, size_t capacity, size_t *out_size);
RuntimeStatus network_sockaddr_bsd_to_windows(const void *source, size_t source_size,
                                               void *destination, size_t capacity, size_t *out_size);
RuntimeStatus network_sockaddr_decode_windows(const void *source, size_t size, NetworkAddress *out_address);
RuntimeStatus network_sockaddr_encode_windows(const NetworkAddress *address, void *destination,
                                               size_t capacity, size_t *out_size);
NetworkError network_error_from_errno(int error_number);

enum {
    NETWORK_AFD_READ = 1u << 0,
    NETWORK_AFD_OOB = 1u << 1,
    NETWORK_AFD_WRITE = 1u << 2,
    NETWORK_AFD_HUP = 1u << 3,
    NETWORK_AFD_RESET = 1u << 4,
    NETWORK_AFD_CLOSE = 1u << 5,
    NETWORK_AFD_CONNECT = 1u << 6,
    NETWORK_AFD_ACCEPT = 1u << 7,
    NETWORK_AFD_CONNECT_ERROR = 1u << 8,
    NETWORK_AFD_STATUS_COUNT = 13
};

typedef struct NetworkAfdEvents {
    uint64_t generation;
    uint32_t events;
    uint32_t statuses[NETWORK_AFD_STATUS_COUNT];
} NetworkAfdEvents;

typedef struct NetworkSocketKey {
    uint32_t process_id;
    ServerHandle handle;
    uint64_t generation;
} NetworkSocketKey;

typedef struct NetworkSocketParameters {
    uint16_t family;
    uint16_t type;
    int32_t protocol;
    bool ipv6_only;
    bool overlapped;
} NetworkSocketParameters;

typedef enum NetworkSocketCommand {
    NETWORK_SOCKET_BIND,
    NETWORK_SOCKET_CONNECT,
    NETWORK_SOCKET_LISTEN,
    NETWORK_SOCKET_LOCAL_ADDRESS,
    NETWORK_SOCKET_PEER_ADDRESS
} NetworkSocketCommand;

typedef enum NetworkSocketOption {
    NETWORK_SOCKET_REUSE_ADDRESS,
    NETWORK_SOCKET_BROADCAST,
    NETWORK_SOCKET_KEEPALIVE,
    NETWORK_SOCKET_OOBINLINE,
    NETWORK_SOCKET_RECEIVE_BUFFER,
    NETWORK_SOCKET_SEND_BUFFER,
    NETWORK_SOCKET_NO_DELAY,
    NETWORK_SOCKET_LINGER,
    NETWORK_SOCKET_IP_HEADER_INCLUDED,
    NETWORK_SOCKET_SOCKET_ERROR,
    NETWORK_SOCKET_IPV6_ONLY,
    NETWORK_SOCKET_SHUTDOWN
} NetworkSocketOption;

enum { NETWORK_INTERFACE_NAME_SIZE = 64, NETWORK_HARDWARE_ADDRESS_SIZE = 32 };

typedef struct NetworkInterface {
    uint32_t index;
    uint32_t type;
    uint32_t mtu;
    uint32_t metric;
    bool up;
    bool connected;
    char name[NETWORK_INTERFACE_NAME_SIZE];
    uint8_t hardware_address[NETWORK_HARDWARE_ADDRESS_SIZE];
    uint32_t hardware_address_length;
    uint64_t speed;
    uint64_t received_bytes;
    uint64_t sent_bytes;
    uint64_t received_packets;
    uint64_t sent_packets;
    uint64_t received_multicast;
    uint64_t sent_multicast;
    uint64_t receive_errors;
    uint64_t send_errors;
    uint64_t receive_drops;
    uint64_t send_drops;
} NetworkInterface;

typedef struct NetworkUnicast {
    uint32_t interface_index;
    NetworkAddress address;
    uint8_t prefix_length;
} NetworkUnicast;

typedef struct NetworkRoute {
    uint32_t interface_index;
    uint32_t metric;
    NetworkAddress prefix;
    NetworkAddress next_hop;
    uint8_t prefix_length;
    bool loopback;
} NetworkRoute;

typedef enum NetworkNsiTable {
    NETWORK_NSI_INTERFACES,
    NETWORK_NSI_UNICAST,
    NETWORK_NSI_ROUTES
} NetworkNsiTable;

typedef struct NetworkDnsQuery {
    const char *name;
    uint16_t family;
    uint16_t port;
} NetworkDnsQuery;

/* Transport ownership transfers to the table on successful open/accept. Close consumes the transport.
 * Socket callbacks run serially and must not wait for readiness or reenter. Query callbacks may
 * run concurrently. Address port/flow fields use host order.
 * Socket callbacks return native errno, zero on success. Other callbacks return RuntimeStatus.
 * Queries return the row count in out_count, writing no more than capacity elements. */
typedef struct NetworkBackendOps {
    int (*open)(void *context, const NetworkSocketParameters *parameters, NetworkTransport *out_socket);
    int (*close)(void *context, NetworkTransport socket);
    int (*command)(void *context, NetworkTransport socket, const NetworkSocketParameters *parameters,
                   NetworkSocketCommand command, NetworkAddress *address, int backlog);
    int (*accept)(void *context, NetworkTransport socket, const NetworkSocketParameters *parameters,
                  NetworkTransport *out_socket, NetworkAddress *out_peer);
    int (*transfer)(void *context, NetworkTransport socket, const NetworkSocketParameters *parameters,
                    bool sending, void *buffer, size_t size, NetworkAddress *address, size_t *out_size);
    int (*poll)(void *context, NetworkTransport socket, uint32_t interests, bool listening, bool connecting,
                uint32_t *out_events, int *out_socket_error);
    RuntimeStatus (*nsi_query)(void *context, NetworkNsiTable table, uint16_t family,
                               uint32_t interface_index, void *rows, size_t capacity, size_t *out_count);
    RuntimeStatus (*dns_query)(void *context, const NetworkDnsQuery *query,
                               NetworkAddress *addresses, size_t capacity, size_t *out_count);
    RuntimeStatus (*dns_servers)(void *context, uint16_t family,
                                 NetworkAddress *addresses, size_t capacity, size_t *out_count);
    int (*duplicate_descriptor)(void *context, NetworkTransport socket, int *out_descriptor);
    int (*boolean_option)(void *context, NetworkTransport socket, NetworkSocketOption option,
                          bool writing, bool *enabled);
    int (*readable_bytes)(void *context, NetworkTransport socket, uint32_t *out_size);
    int (*integer_option)(void *, NetworkTransport, NetworkSocketOption, bool writing, int *value);
} NetworkBackendOps;

/* Copies backend ops and borrows queue, backend context and optional event ops until destroy.
 * Quiesce callers before destroy and quiesce the exiting PID before remove_process. */
RuntimeStatus networking_create(AsyncQueue *queue, const NetworkBackendOps *operations,
                                void *backend_context, const SynchronizationDirectOps *event_operations,
                                Networking **out_networking);
RuntimeStatus networking_destroy(Networking *networking);
RuntimeStatus networking_remove_process(Networking *networking, uint32_t process_id);

/* Handle is assigned by the guest object owner. Keys and transports are never interchangeable.
 * Do not cache native descriptors. Every operation resolves and validates the incarnation.
 * An optional error output receives Win32/NT status for transport errors. */
RuntimeStatus network_socket_open(Networking *networking, uint32_t process_id, ServerHandle handle,
                                  const NetworkSocketParameters *parameters, NetworkSocketKey *out_key,
                                  NetworkError *out_error);
RuntimeStatus network_socket_lookup(Networking *networking, uint32_t process_id, ServerHandle handle,
                                    NetworkSocketKey *out_key);
/* Returns an owned descriptor for this incarnation. Close after use without caching it. */
RuntimeStatus network_socket_export_descriptor(Networking *, NetworkSocketKey, int *out_descriptor,
                                               NetworkError *out_error);
/* Sets the option from enabled or reads its current value into enabled. */
RuntimeStatus network_socket_boolean_option(Networking *, NetworkSocketKey, NetworkSocketOption option,
                                            bool writing, bool *enabled, NetworkError *out_error);
/* Reads or sets a socket option on the specified incarnation. Linger packs two 16-bit fields. */
RuntimeStatus network_socket_integer_option(Networking *, NetworkSocketKey, NetworkSocketOption,
                                            bool writing, int *value, NetworkError *out_error);
/* Returns the pending byte count without consuming data. */
RuntimeStatus network_socket_readable_bytes(Networking *, NetworkSocketKey, uint32_t *out_size,
                                            NetworkError *out_error);
/* Retires the socket and its endpoint. BUSY during async submission or cancellation permits retry. */
RuntimeStatus network_socket_close(Networking *networking, NetworkSocketKey key);
RuntimeStatus network_socket_command(Networking *networking, NetworkSocketKey key,
                                     NetworkSocketCommand command, NetworkAddress *address, int backlog,
                                     NetworkError *out_error);
RuntimeStatus network_socket_accept(Networking *networking, NetworkSocketKey listener, ServerHandle handle,
                                    NetworkSocketKey *out_key, NetworkAddress *out_peer, NetworkError *out_error);
/* Takes one connection from the listener. Install or discard the returned socket before destroying Networking. */
RuntimeStatus network_socket_take_accepted(Networking *, NetworkSocketKey listener,
                                           NetworkAcceptedSocket **out_socket, NetworkError *out_error);
/* Consumes the accepted socket, including on failure, and registers it under handle in the listener's process. */
RuntimeStatus network_socket_install_accepted(NetworkAcceptedSocket *, ServerHandle handle, NetworkSocketKey *out_key);
/* Closes an accepted socket that has not been installed. */
RuntimeStatus network_socket_discard_accepted(NetworkAcceptedSocket *);
/* Accepts onto an unbound socket in the same process, preserving its key and endpoint. */
RuntimeStatus network_socket_accept_into(Networking *, NetworkSocketKey listener, NetworkSocketKey target,
                                         NetworkError *out_error);
RuntimeStatus network_socket_settings(Networking *, NetworkSocketKey, NetworkSocketParameters *out_parameters,
                                       bool *out_nonblocking);
RuntimeStatus network_socket_set_nonblocking(Networking *, NetworkSocketKey, bool nonblocking);
/* Registers a queued async operation as a readiness interest until it completes. */
RuntimeStatus network_socket_track_operation(Networking *, NetworkSocketKey, bool writing, uint64_t operation_id);
/* An optional address is the send destination or the receive source. */
RuntimeStatus network_socket_send(Networking *networking, NetworkSocketKey key,
                                  const void *buffer, size_t size, const NetworkAddress *address,
                                  size_t *out_size, NetworkError *out_error);
RuntimeStatus network_socket_receive(Networking *networking, NetworkSocketKey key,
                                     void *buffer, size_t size, NetworkAddress *address,
                                     size_t *out_size, NetworkError *out_error);

/* A shared reactor supplies requested AFD interests for one nonblocking readiness sample.
 * Current level events are returned, selected edges latch and signal the optional retained
 * event, and READ/WRITE observations feed the socket's shared async endpoint.
 * BUSY can indicate event lock contention. Latched events survive and signaling retries on the next sample. */
RuntimeStatus network_socket_poll(Networking *networking, NetworkSocketKey key, uint32_t interests,
                                  NetworkAfdEvents *out_events, NetworkError *out_error);
/* Replaces selection and discards old events. A NULL event still permits enumeration. */
RuntimeStatus network_socket_select_events(Networking *networking, NetworkSocketKey key, uint32_t mask,
                                           ServerObject *event);
/* Takes latched events and resets the selected synchronization event for this incarnation. */
RuntimeStatus network_socket_take_events(Networking *networking, NetworkSocketKey key,
                                         NetworkAfdEvents *out_events);
/* Cancels only socket work for this live incarnation. Zero IOSB or thread ID is a wildcard. */
RuntimeStatus network_socket_cancel(Networking *networking, NetworkSocketKey key,
                                    uint64_t iosb, uint32_t thread_id, size_t *out_count);

/* NSI row types follow table order above. Zero index or unspecified family is a wildcard.
 * Use a NULL buffer and zero capacity to size a query. Short buffers return LIMIT_REACHED. */
RuntimeStatus network_nsi_query(Networking *networking, NetworkNsiTable table, uint16_t family,
                                uint32_t interface_index, void *rows, size_t capacity, size_t *out_count);
uint64_t network_interface_luid(const NetworkInterface *interface);
/* Returns host addresses or configured resolvers in caller-owned buffers. */
RuntimeStatus network_dns_query(Networking *networking, const NetworkDnsQuery *query,
                                NetworkAddress *addresses, size_t capacity, size_t *out_count);
RuntimeStatus network_dns_servers(Networking *networking, uint16_t family, NetworkAddress *addresses,
                                  size_t capacity, size_t *out_count);

enum { NETWORK_OPCODE_RECEIVE = 55, NETWORK_OPCODE_SEND = 56, NETWORK_OPCODE_GET_EVENTS = 57 };
#define NETWORK_SOCKET_ASYNC_DEFER UINT32_MAX
#define NETWORK_SOCKET_ASYNC_ACCEPT (UINT32_MAX - 1u)
#define NETWORK_SOCKET_ASYNC_CONNECT (UINT32_MAX - 2u)

typedef struct NetworkDeferredAccept {
    NetworkSocketKey target;
    uint32_t thread_id, receive_size, local_size;
    uint64_t user;
} NetworkDeferredAccept;

typedef struct NetworkAcceptOutput {
    NetworkAddress local, peer;
    uint32_t status, receive_size, local_size;
    size_t received;
} NetworkAcceptOutput;

/* A staged AcceptEx keeps both socket generations and is attached to a queued operation. */
RuntimeStatus network_socket_stage_accept(Networking *, NetworkSocketKey listener, const NetworkDeferredAccept *);
RuntimeStatus network_socket_attach_accept(Networking *, NetworkSocketKey listener, const NetworkDeferredAccept *,
                                            uint64_t operation_id);
RuntimeStatus network_socket_accept_result(Networking *, NetworkSocketKey listener, uint64_t operation_id,
                                            void *buffer, size_t capacity, NetworkAcceptOutput *);
/* A ConnectEx job keeps its initial data until the stream becomes connected and writable. */
RuntimeStatus network_socket_stage_connect(Networking *, NetworkSocketKey, uint32_t thread_id, uint64_t user,
                                            const void *data, size_t size);
RuntimeStatus network_socket_attach_connect(Networking *, NetworkSocketKey, uint64_t user, uint64_t operation_id);
RuntimeStatus network_socket_connect_result(Networking *, NetworkSocketKey, uint64_t operation_id, uint32_t *out_status);

/* RECEIVE and SEND accept AsyncRegistration from async_io and return the submission and
 * socket incarnation for direct I/O. GET_EVENTS accepts a ServerHandle and returns NetworkAfdEvents. */
typedef struct NetworkSocketIoReply {
    NetworkSocketKey key;
    uint64_t operation_id;
    uint64_t information;
    uint32_t status;
} NetworkSocketIoReply;

extern const RuntimeModule networking_module;

/* The process provider binds identity before dispatch and quiesces I/O before exit.
 * The runtime owns the returned networking instance until shutdown. */
RuntimeStatus networking_bind_process(RuntimeContext *context, GuestProcess *process, uint32_t process_id);
Networking *networking_runtime(RuntimeContext *context);

#ifdef __cplusplus
}
#endif

#endif
