#include "networking_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef __SWITCH__
#include <switch/services/nifm.h>
#include <switch/services/ssl.h>
#include <switch/runtime/devices/socket.h>

static pthread_mutex_t service_lock = PTHREAD_MUTEX_INITIALIZER;
static size_t service_users;
#endif

RuntimeStatus network_backend_initialize(void)
{
#ifdef __SWITCH__
    if (pthread_mutex_lock(&service_lock)) {
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (!service_users) {
        SocketInitConfig configuration = *socketGetDefaultInitConfig();
        configuration.bsd_service_type = BsdServiceType_User;
        if (R_FAILED(socketInitialize(&configuration))) {
            status = RUNTIME_STATUS_IO_ERROR;
        }
    }
    if (status == RUNTIME_STATUS_OK) {
        ++service_users;
    }
    pthread_mutex_unlock(&service_lock);
    return status;
#else
    return RUNTIME_STATUS_OK;
#endif
}

void network_backend_shutdown(void)
{
#ifdef __SWITCH__
    if (pthread_mutex_lock(&service_lock)) {
        return;
    }
    if (service_users && !--service_users) {
        socketExit();
    }
    pthread_mutex_unlock(&service_lock);
#endif
}

typedef union NativeAddress {
    struct sockaddr address;
    struct sockaddr_in ipv4;
#ifndef __SWITCH__
    struct sockaddr_in6 ipv6;
#endif
    struct sockaddr_storage storage;
} NativeAddress;

static const uint8_t ipv4_mapped_prefix[] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};

#ifdef __SWITCH__
static int map_switch_address(const NetworkAddress *source, bool ipv6_only, NetworkAddress *destination)
{
    static const uint8_t unspecified[16];
    static const uint8_t loopback[16] = {[15] = 1};
    *destination = (NetworkAddress){.family = NETWORK_FAMILY_IPV4, .port = source->port};
    if (!memcmp(source->bytes, ipv4_mapped_prefix, sizeof(ipv4_mapped_prefix))) {
        if (ipv6_only) {
            return ENETUNREACH;
        }
        memcpy(destination->bytes, source->bytes + sizeof(ipv4_mapped_prefix), sizeof(struct in_addr));
    } else if (!memcmp(source->bytes, loopback, sizeof(loopback))) {
        uint32_t address = htonl(INADDR_LOOPBACK);
        memcpy(destination->bytes, &address, sizeof(address));
    } else if (memcmp(source->bytes, unspecified, sizeof(unspecified))) {
        return ENETUNREACH;
    }
    return 0;
}
#endif

static int encode_native_address(const NetworkAddress *source, const NetworkSocketParameters *parameters,
                                 NativeAddress *native, socklen_t *out_length)
{
    if (source->family != parameters->family) {
        return EAFNOSUPPORT;
    }
    memset(native, 0, sizeof(*native));
#ifdef __SWITCH__
    NetworkAddress mapped;
    if (source->family == NETWORK_FAMILY_IPV6) {
        int error = map_switch_address(source, parameters->ipv6_only, &mapped);
        if (error) {
            return error;
        }
        source = &mapped;
    }
    native->ipv4.sin_len = sizeof(native->ipv4);
#else
    if (source->family == NETWORK_FAMILY_IPV6) {
        native->ipv6.sin6_family = AF_INET6;
        native->ipv6.sin6_port = htons(source->port);
        native->ipv6.sin6_flowinfo = htonl(source->flow_info);
        native->ipv6.sin6_scope_id = source->scope_id;
        memcpy(&native->ipv6.sin6_addr, source->bytes, sizeof(native->ipv6.sin6_addr));
        *out_length = sizeof(native->ipv6);
        return 0;
    }
#endif
    native->ipv4.sin_family = AF_INET;
    native->ipv4.sin_port = htons(source->port);
    memcpy(&native->ipv4.sin_addr, source->bytes, sizeof(native->ipv4.sin_addr));
    *out_length = sizeof(native->ipv4);
    return 0;
}

static bool decode_native_address(const struct sockaddr *native, socklen_t length,
                                  uint16_t guest_family, NetworkAddress *address)
{
    if (length < offsetof(struct sockaddr, sa_data)) {
        return false;
    }
    if (native->sa_family == AF_INET && length >= sizeof(struct sockaddr_in)) {
        struct sockaddr_in ipv4;
        memcpy(&ipv4, native, sizeof(ipv4));
        *address = (NetworkAddress){.family = NETWORK_FAMILY_IPV4, .port = ntohs(ipv4.sin_port)};
        if (guest_family == NETWORK_FAMILY_IPV6) {
            address->family = NETWORK_FAMILY_IPV6;
            if (ipv4.sin_addr.s_addr != htonl(INADDR_ANY)) {
                memcpy(address->bytes, ipv4_mapped_prefix, sizeof(ipv4_mapped_prefix));
                memcpy(address->bytes + sizeof(ipv4_mapped_prefix), &ipv4.sin_addr, sizeof(ipv4.sin_addr));
            }
        } else {
            memcpy(address->bytes, &ipv4.sin_addr, sizeof(ipv4.sin_addr));
        }
        return true;
    }
#ifndef __SWITCH__
    if (native->sa_family == AF_INET6 && length >= sizeof(struct sockaddr_in6)) {
        struct sockaddr_in6 ipv6;
        memcpy(&ipv6, native, sizeof(ipv6));
        *address = (NetworkAddress){
            .family = NETWORK_FAMILY_IPV6, .port = ntohs(ipv6.sin6_port),
            .flow_info = ntohl(ipv6.sin6_flowinfo), .scope_id = ipv6.sin6_scope_id
        };
        memcpy(address->bytes, &ipv6.sin6_addr, sizeof(ipv6.sin6_addr));
        return true;
    }
#endif
    return false;
}

static int prepare_socket(int descriptor, NetworkTransport *out_socket)
{
    int flags = fcntl(descriptor, F_GETFL, 0);
    if (flags < 0 || fcntl(descriptor, F_SETFL, flags | O_NONBLOCK) < 0) {
        return errno;
    }
    *out_socket = (NetworkTransport)descriptor;
    return 0;
}

static int close_after_error(int descriptor, int error)
{
    if (close(descriptor) && !error) {
        return errno;
    }
    return error;
}

static int backend_open(void *context, const NetworkSocketParameters *parameters, NetworkTransport *out_socket)
{
    (void)context;
    int family = AF_INET;
#ifndef __SWITCH__
    if (parameters->family == NETWORK_FAMILY_IPV6) {
        family = AF_INET6;
    }
#endif
    int type = parameters->type == NETWORK_SOCKET_STREAM ? SOCK_STREAM : SOCK_DGRAM;
    int descriptor = socket(family, type, parameters->protocol);
    if (descriptor < 0) {
        return errno;
    }
#ifndef __SWITCH__
    if (family == AF_INET6) {
        int ipv6_only = parameters->ipv6_only;
        if (setsockopt(descriptor, IPPROTO_IPV6, IPV6_V6ONLY, &ipv6_only, sizeof(ipv6_only))) {
            return close_after_error(descriptor, errno);
        }
    }
#endif
    int error = prepare_socket(descriptor, out_socket);
    return error ? close_after_error(descriptor, error) : 0;
}

static int backend_close(void *context, NetworkTransport transport)
{
    (void)context;
    return close((int)transport) < 0 ? errno : 0;
}

static int backend_duplicate_descriptor(void *context, NetworkTransport transport, int *out_descriptor)
{
    (void)context;
#ifdef __SWITCH__
    int descriptor = dup((int)transport);
#else
    int descriptor = fcntl((int)transport, F_DUPFD_CLOEXEC, 0);
#endif
    if (descriptor < 0)
        return errno;
    *out_descriptor = descriptor;
    return 0;
}

static int backend_boolean_option(void *context, NetworkTransport transport, NetworkSocketOption option,
                                  bool writing, bool *enabled)
{
    (void)context;
    if (option != NETWORK_SOCKET_REUSE_ADDRESS)
        return ENOPROTOOPT;
    int descriptor = (int)transport;
    int value = writing && *enabled;
    socklen_t size = sizeof(value);
    if (writing)
        return setsockopt(descriptor, SOL_SOCKET, SO_REUSEADDR, &value, size) ? errno : 0;
    if (getsockopt(descriptor, SOL_SOCKET, SO_REUSEADDR, &value, &size))
        return errno;
    *enabled = value != 0;
    return 0;
}

static int backend_integer_option(void *context, NetworkTransport transport, NetworkSocketOption option,
                                  bool writing, int *value)
{
    (void)context;
    int level = SOL_SOCKET;
    int name;
    int descriptor = (int)transport;
    switch (option) {
    case NETWORK_SOCKET_BROADCAST: name = SO_BROADCAST; break;
    case NETWORK_SOCKET_KEEPALIVE: name = SO_KEEPALIVE; break;
    case NETWORK_SOCKET_OOBINLINE: name = SO_OOBINLINE; break;
    case NETWORK_SOCKET_RECEIVE_BUFFER: name = SO_RCVBUF; break;
    case NETWORK_SOCKET_SEND_BUFFER: name = SO_SNDBUF; break;
    case NETWORK_SOCKET_NO_DELAY: level = IPPROTO_TCP; name = TCP_NODELAY; break;
    case NETWORK_SOCKET_IP_HEADER_INCLUDED: level = IPPROTO_IP; name = IP_HDRINCL; break;
    case NETWORK_SOCKET_SOCKET_ERROR: name = SO_ERROR; break;
    case NETWORK_SOCKET_IPV6_ONLY:
#ifdef __SWITCH__
        return 0;
#else
        level = IPPROTO_IPV6;
        name = IPV6_V6ONLY;
        break;
#endif
    case NETWORK_SOCKET_SHUTDOWN:
        return shutdown(descriptor, *value) ? errno : 0;
    case NETWORK_SOCKET_LINGER: {
        struct linger linger = {.l_onoff = (uint16_t)*value, .l_linger = (uint32_t)*value >> 16};
        return setsockopt(descriptor, SOL_SOCKET, SO_LINGER, &linger, sizeof(linger)) ? errno : 0;
    }
    default: return ENOPROTOOPT;
    }
    socklen_t size = sizeof(*value);
    if (writing)
        return setsockopt(descriptor, level, name, value, size) ? errno : 0;
    if (getsockopt(descriptor, level, name, value, &size))
        return errno;
    if (option == NETWORK_SOCKET_SOCKET_ERROR)
        *value = network_error_from_errno(*value).winsock;
    else if (level == SOL_SOCKET && name != SO_RCVBUF && name != SO_SNDBUF)
        *value = !!*value;
    return 0;
}

static int backend_readable_bytes(void *context, NetworkTransport transport, uint32_t *out_size)
{
    (void)context;
    struct pollfd descriptor = {.fd = (int)transport, .events = POLLIN};
    if (poll(&descriptor, 1, 0) < 0)
        return errno;
    if (descriptor.revents & POLLNVAL)
        return EBADF;
    if (!(descriptor.revents & (POLLIN | POLLERR))) {
        *out_size = 0;
        return 0;
    }
    int available;
    if (ioctl(descriptor.fd, FIONREAD, &available) < 0)
        return errno;
    if (available < 0)
        return EIO;
    *out_size = (uint32_t)available;
    return 0;
}

static int backend_command(void *context, NetworkTransport transport, const NetworkSocketParameters *parameters,
                           NetworkSocketCommand command, NetworkAddress *address, int backlog)
{
    (void)context;
    int descriptor = (int)transport;
    NativeAddress native;
    socklen_t length = sizeof(native);
    int result;
    switch (command) {
    case NETWORK_SOCKET_BIND:
    case NETWORK_SOCKET_CONNECT: {
        int error = encode_native_address(address, parameters, &native, &length);
        if (error) {
            return error;
        }
        result = command == NETWORK_SOCKET_BIND ? bind(descriptor, &native.address, length) :
                 connect(descriptor, &native.address, length);
        break;
    }
    case NETWORK_SOCKET_LOCAL_ADDRESS:
    case NETWORK_SOCKET_PEER_ADDRESS:
        result = command == NETWORK_SOCKET_LOCAL_ADDRESS ? getsockname(descriptor, &native.address, &length) :
                 getpeername(descriptor, &native.address, &length);
        if (!result && !decode_native_address(&native.address, length, parameters->family, address)) {
            return EAFNOSUPPORT;
        }
        break;
    case NETWORK_SOCKET_LISTEN:
        result = listen(descriptor, backlog);
        break;
    default:
        return EINVAL;
    }
    return result < 0 ? errno : 0;
}

static int backend_accept(void *context, NetworkTransport transport, const NetworkSocketParameters *parameters,
                          NetworkTransport *out_socket, NetworkAddress *out_peer)
{
    (void)context;
    NativeAddress native;
    socklen_t length = sizeof(native);
    int accepted = accept((int)transport, out_peer ? &native.address : NULL, out_peer ? &length : NULL);
    if (accepted < 0) {
        return errno;
    }
    if (out_peer && !decode_native_address(&native.address, length, parameters->family, out_peer)) {
        return close_after_error(accepted, EAFNOSUPPORT);
    }
    int error = prepare_socket(accepted, out_socket);
    return error ? close_after_error(accepted, error) : 0;
}

static int backend_transfer(void *context, NetworkTransport transport, const NetworkSocketParameters *parameters,
                            bool sending, void *buffer, size_t size, NetworkAddress *address, size_t *out_size)
{
    (void)context;
    int descriptor = (int)transport;
    NativeAddress native;
    socklen_t length = sizeof(native);
    ssize_t transferred;
    if (sending && address) {
        int error = encode_native_address(address, parameters, &native, &length);
        if (error) {
            return error;
        }
        transferred = sendto(descriptor, buffer, size, MSG_NOSIGNAL, &native.address, length);
    } else if (sending) {
        transferred = send(descriptor, buffer, size, MSG_NOSIGNAL);
    } else if (address) {
        transferred = recvfrom(descriptor, buffer, size, 0, &native.address, &length);
        if (transferred >= 0 && !decode_native_address(&native.address, length, parameters->family, address)) {
            if (parameters->type != NETWORK_SOCKET_STREAM) {
                return EAFNOSUPPORT;
            }
            length = sizeof(native);
            if (getpeername(descriptor, &native.address, &length)) {
                return errno;
            }
            if (!decode_native_address(&native.address, length, parameters->family, address)) {
                return EAFNOSUPPORT;
            }
        }
    } else {
        transferred = recv(descriptor, buffer, size, 0);
    }
    if (transferred < 0) {
        return errno;
    }
    *out_size = (size_t)transferred;
    return 0;
}

static short native_poll_interests(uint32_t interests, bool connecting)
{
    short events = 0;
    if (interests & (NETWORK_AFD_READ | NETWORK_AFD_ACCEPT)) {
        events |= POLLIN;
    }
    if (connecting || (interests & NETWORK_AFD_WRITE)) {
        events |= POLLOUT;
    }
    if (interests & NETWORK_AFD_OOB) {
        events |= POLLPRI;
    }
#ifdef POLLRDHUP
    events |= POLLRDHUP;
#endif
    return events;
}

static int observe_connection(int descriptor, short ready, uint32_t *events, int *socket_error)
{
#ifdef __SWITCH__
    NativeAddress peer;
    socklen_t address_length = sizeof(peer);
    if (!getpeername(descriptor, &peer.address, &address_length)) {
        *events |= NETWORK_AFD_CONNECT | NETWORK_AFD_WRITE;
        return 0;
    }
    if (errno != ENOTCONN) {
        return errno;
    }
#endif
    if (ready & (POLLOUT | POLLERR | POLLHUP)) {
        socklen_t length = sizeof(*socket_error);
        if (getsockopt(descriptor, SOL_SOCKET, SO_ERROR, socket_error, &length)) {
            return errno;
        }
        if (*socket_error) {
            *events |= NETWORK_AFD_CONNECT_ERROR;
        }
#ifndef __SWITCH__
        else if (ready & POLLOUT) {
            *events |= NETWORK_AFD_CONNECT;
        }
#endif
    }
    return 0;
}

static int backend_poll(void *context, NetworkTransport transport, uint32_t interests, bool listening, bool connecting,
                        uint32_t *out_events, int *out_socket_error)
{
    (void)context;
    struct pollfd descriptor = {.fd = (int)transport, .events = native_poll_interests(interests, connecting)};
    if (poll(&descriptor, 1, 0) < 0) {
        return errno;
    }
    short ready = descriptor.revents;
    uint32_t events = 0;
    if (ready & POLLNVAL) {
        *out_events = NETWORK_AFD_CLOSE;
        *out_socket_error = 0;
        return 0;
    }
    int socket_error = 0;
    if (connecting) {
        int error = observe_connection(descriptor.fd, ready, &events, &socket_error);
        if (error) {
            return error;
        }
    } else if (ready & POLLERR) {
        socklen_t length = sizeof(socket_error);
        if (getsockopt(descriptor.fd, SOL_SOCKET, SO_ERROR, &socket_error, &length)) {
            return errno;
        }
        events |= NETWORK_AFD_RESET;
        if (!socket_error) {
            socket_error = ECONNRESET;
        }
    }
    if (ready & POLLIN) {
        events |= listening ? NETWORK_AFD_ACCEPT : NETWORK_AFD_READ;
    }
    if ((ready & POLLOUT) && !listening && (!connecting || (events & NETWORK_AFD_CONNECT))) {
        events |= NETWORK_AFD_WRITE;
    }
    if (ready & POLLPRI) {
        events |= NETWORK_AFD_OOB;
    }
    short hangup = POLLHUP;
#ifdef POLLRDHUP
    hangup |= POLLRDHUP;
#endif
    if ((ready & hangup) && !connecting) {
        events |= NETWORK_AFD_HUP;
    }
    *out_events = events;
    *out_socket_error = socket_error;
    return 0;
}

static RuntimeStatus resolver_status(int error)
{
    switch (error) {
    case 0: return RUNTIME_STATUS_OK;
    case EAI_NONAME: return RUNTIME_STATUS_NOT_FOUND;
    case EAI_AGAIN: return RUNTIME_STATUS_BUSY;
    case EAI_MEMORY: return RUNTIME_STATUS_OUT_OF_MEMORY;
    case EAI_FAMILY: return RUNTIME_STATUS_NOT_SUPPORTED;
    case EAI_SYSTEM: return network_transport_status(errno, NULL);
    default: return RUNTIME_STATUS_IO_ERROR;
    }
}

static RuntimeStatus backend_dns_query(void *context, const NetworkDnsQuery *query,
                                       NetworkAddress *addresses, size_t capacity, size_t *out_count)
{
    (void)context;
    int family = AF_INET;
#ifdef __SWITCH__
    if (query->family == NETWORK_FAMILY_IPV6) {
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
#else
    if (query->family == NETWORK_FAMILY_IPV6) {
        family = AF_INET6;
    } else if (query->family == NETWORK_FAMILY_UNSPECIFIED) {
        family = AF_UNSPEC;
    }
#endif
    struct addrinfo hints = {.ai_family = family, .ai_socktype = SOCK_STREAM};
    struct addrinfo *results = NULL;
    RuntimeStatus status = resolver_status(getaddrinfo(query->name, NULL, &hints, &results));
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    for (struct addrinfo *result = results; result; result = result->ai_next) {
        NetworkAddress address;
        if (decode_native_address(result->ai_addr, result->ai_addrlen, query->family, &address)) {
            address.port = query->port;
            if (*out_count < capacity) {
                addresses[*out_count] = address;
            }
            ++*out_count;
        }
    }
    if (results) {
        freeaddrinfo(results);
    }
    return *out_count ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_FOUND;
}

#ifdef __SWITCH__
static RuntimeStatus backend_dns_servers(void *context, uint16_t family, NetworkAddress *addresses,
                                         size_t capacity, size_t *out_count)
{
    (void)context;
    if (family == NETWORK_FAMILY_IPV6) {
        return RUNTIME_STATUS_OK;
    }
    if (R_FAILED(nifmInitialize(NifmServiceType_User))) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    enum { NIFM_NOT_CONNECTED = 0xd46ed };
    NifmInternetConnectionType connection_type;
    NifmInternetConnectionStatus connection_status;
    uint32_t signal_strength;
    Result result = nifmGetInternetConnectionStatus(&connection_type, &signal_strength, &connection_status);
    if (result == NIFM_NOT_CONNECTED) {
        result = 0;
    } else if (R_SUCCEEDED(result) && connection_status == NifmInternetConnectionStatus_Connected) {
        uint32_t current_address, subnet_mask, gateway, primary, secondary;
        result = nifmGetCurrentIpConfigInfo(&current_address, &subnet_mask, &gateway, &primary, &secondary);
        if (R_SUCCEEDED(result)) {
            uint32_t servers[] = {primary, primary == secondary ? 0 : secondary};
            for (size_t index = 0; index < sizeof(servers) / sizeof(servers[0]); ++index) {
                if (!servers[index]) {
                    continue;
                }
                if (*out_count < capacity) {
                    addresses[*out_count] = (NetworkAddress){.family = NETWORK_FAMILY_IPV4};
                    memcpy(addresses[*out_count].bytes, &servers[index], sizeof(servers[index]));
                }
                ++*out_count;
            }
        }
    }
    nifmExit();
    return R_SUCCEEDED(result) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_IO_ERROR;
}
#endif

const NetworkBackendOps network_backend_operations = {
    .duplicate_descriptor = backend_duplicate_descriptor,
    .boolean_option = backend_boolean_option,
    .integer_option = backend_integer_option,
    .readable_bytes = backend_readable_bytes,
    .open = backend_open,
    .close = backend_close,
    .command = backend_command,
    .accept = backend_accept,
    .transfer = backend_transfer,
    .poll = backend_poll,
    .dns_query = backend_dns_query,
#ifdef __SWITCH__
    .nsi_query = network_switch_nsi_query,
    .dns_servers = backend_dns_servers,
#endif
};
