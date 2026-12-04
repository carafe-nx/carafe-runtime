#include "networking_internal.h"

#include <errno.h>
#include <string.h>

enum {
    BSD_FAMILY_IPV6 = 28,
    SOCKADDR_FAMILY_SIZE = 2,
    SOCKADDR_PORT_OFFSET = 2,
    SOCKADDR_IPV4_OFFSET = 4,
    SOCKADDR_FLOW_OFFSET = 4,
    SOCKADDR_IPV6_OFFSET = 8,
    SOCKADDR_SCOPE_OFFSET = 24,
    SOCKADDR_IPV4_BYTES = 4
};

typedef enum SockaddrLayout {
    SOCKADDR_WINDOWS,
    SOCKADDR_BSD
} SockaddrLayout;

bool network_family_valid(uint16_t family)
{
    return family == NETWORK_FAMILY_IPV4 || family == NETWORK_FAMILY_IPV6;
}

bool network_family_filter_valid(uint16_t family)
{
    return family == NETWORK_FAMILY_UNSPECIFIED || network_family_valid(family);
}

static uint32_t load_network_bytes(const uint8_t *bytes, size_t count)
{
    uint32_t value = 0;
    for (size_t index = 0; index < count; ++index) {
        value = (value << 8) | bytes[index];
    }
    return value;
}

static void store_network_bytes(uint8_t *bytes, size_t count, uint32_t value)
{
    while (count) {
        bytes[--count] = (uint8_t)value;
        value >>= 8;
    }
}

static RuntimeStatus decode_sockaddr(const uint8_t *bytes, size_t size, SockaddrLayout layout,
                                     NetworkAddress *out_address)
{
    if (!bytes || size < SOCKADDR_FAMILY_SIZE || !out_address) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    uint16_t family = bytes[1];
    if (layout == SOCKADDR_WINDOWS) {
        family = (uint16_t)(bytes[0] | (bytes[1] << 8));
    } else {
        if (bytes[0] > size || bytes[0] < SOCKADDR_FAMILY_SIZE) {
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
        size = bytes[0];
        if (family == NETWORK_FAMILY_IPV6) {
            return RUNTIME_STATUS_NOT_SUPPORTED;
        }
        if (family == BSD_FAMILY_IPV6) {
            family = NETWORK_FAMILY_IPV6;
        }
    }
    if (!network_family_valid(family)) {
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }

    size_t minimum = family == NETWORK_FAMILY_IPV4 ? NETWORK_IPV4_SOCKADDR_SIZE :
                     layout == SOCKADDR_WINDOWS ? SOCKADDR_SCOPE_OFFSET : NETWORK_IPV6_SOCKADDR_SIZE;
    if (size < minimum) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }

    NetworkAddress address = {.family = family, .port = (uint16_t)load_network_bytes(bytes + SOCKADDR_PORT_OFFSET, 2)};
    if (family == NETWORK_FAMILY_IPV4) {
        memcpy(address.bytes, bytes + SOCKADDR_IPV4_OFFSET, SOCKADDR_IPV4_BYTES);
    } else {
        memcpy(address.bytes, bytes + SOCKADDR_IPV6_OFFSET, sizeof(address.bytes));
        address.flow_info = load_network_bytes(bytes + SOCKADDR_FLOW_OFFSET, sizeof(address.flow_info));
        if (size >= NETWORK_IPV6_SOCKADDR_SIZE) {
            for (size_t index = 0; index < sizeof(address.scope_id); ++index) {
                address.scope_id |= (uint32_t)bytes[SOCKADDR_SCOPE_OFFSET + index] << (8 * index);
            }
        }
    }
    *out_address = address;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus encode_sockaddr(const NetworkAddress *address, uint8_t *bytes, size_t capacity,
                                     SockaddrLayout layout, size_t *out_size)
{
    if (!address || !out_size || (!bytes && capacity)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (!network_family_valid(address->family)) {
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
    bool ipv6 = address->family == NETWORK_FAMILY_IPV6;
    size_t size = ipv6 ? NETWORK_IPV6_SOCKADDR_SIZE : NETWORK_IPV4_SOCKADDR_SIZE;
    *out_size = size;
    if (!bytes) {
        return RUNTIME_STATUS_OK;
    }
    if (capacity < size) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    memset(bytes, 0, size);
    if (layout == SOCKADDR_WINDOWS) {
        bytes[0] = (uint8_t)address->family;
    } else {
        bytes[0] = (uint8_t)size;
        bytes[1] = ipv6 ? BSD_FAMILY_IPV6 : NETWORK_FAMILY_IPV4;
    }
    store_network_bytes(bytes + SOCKADDR_PORT_OFFSET, 2, address->port);
    if (ipv6) {
        memcpy(bytes + SOCKADDR_IPV6_OFFSET, address->bytes, sizeof(address->bytes));
        store_network_bytes(bytes + SOCKADDR_FLOW_OFFSET, sizeof(address->flow_info), address->flow_info);
        for (size_t index = 0; index < sizeof(address->scope_id); ++index) {
            bytes[SOCKADDR_SCOPE_OFFSET + index] = (uint8_t)(address->scope_id >> (8 * index));
        }
    } else {
        memcpy(bytes + SOCKADDR_IPV4_OFFSET, address->bytes, SOCKADDR_IPV4_BYTES);
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus network_sockaddr_windows_to_bsd(const void *source, size_t source_size,
                                               void *destination, size_t capacity, size_t *out_size)
{
    NetworkAddress address;
    RuntimeStatus status = decode_sockaddr(source, source_size, SOCKADDR_WINDOWS, &address);
    return status == RUNTIME_STATUS_OK ?
           encode_sockaddr(&address, destination, capacity, SOCKADDR_BSD, out_size) : status;
}

RuntimeStatus network_sockaddr_bsd_to_windows(const void *source, size_t source_size,
                                               void *destination, size_t capacity, size_t *out_size)
{
    NetworkAddress address;
    RuntimeStatus status = decode_sockaddr(source, source_size, SOCKADDR_BSD, &address);
    return status == RUNTIME_STATUS_OK ?
           encode_sockaddr(&address, destination, capacity, SOCKADDR_WINDOWS, out_size) : status;
}

RuntimeStatus network_sockaddr_decode_windows(const void *source, size_t size, NetworkAddress *out_address)
{
    return decode_sockaddr(source, size, SOCKADDR_WINDOWS, out_address);
}

RuntimeStatus network_sockaddr_encode_windows(const NetworkAddress *address, void *destination,
                                               size_t capacity, size_t *out_size)
{
    return encode_sockaddr(address, destination, capacity, SOCKADDR_WINDOWS, out_size);
}

typedef struct NetworkErrorMapping {
    int native_error;
    uint32_t winsock;
    uint32_t ntstatus;
    RuntimeStatus status;
} NetworkErrorMapping;

#define NETWORK_NT_UNSUCCESSFUL UINT32_C(0xc0000001)
#define NETWORK_NT_INVALID_HANDLE UINT32_C(0xc0000008)
#define NETWORK_NT_ACCESS_DENIED UINT32_C(0xc0000022)
#define NETWORK_NT_INVALID_PARAMETER UINT32_C(0xc000000d)
#define NETWORK_NT_TOO_MANY_OPEN_FILES UINT32_C(0xc000011f)
#define NETWORK_NT_DEVICE_NOT_READY UINT32_C(0xc00000a3)
#define NETWORK_NT_ADDRESS_ALREADY_ASSOCIATED UINT32_C(0xc0000238)
#define NETWORK_NT_OBJECT_TYPE_MISMATCH UINT32_C(0xc0000024)
#define NETWORK_NT_BUFFER_OVERFLOW UINT32_C(0x80000005)
#define NETWORK_NT_NOT_SUPPORTED UINT32_C(0xc00000bb)
#define NETWORK_NT_SHARING_VIOLATION UINT32_C(0xc0000043)
#define NETWORK_NT_INVALID_ADDRESS_COMPONENT UINT32_C(0xc0000207)
#define NETWORK_NT_NETWORK_BUSY UINT32_C(0xc00000bf)
#define NETWORK_NT_NETWORK_UNREACHABLE UINT32_C(0xc000023c)
#define NETWORK_NT_CONNECTION_ABORTED UINT32_C(0xc0000241)
#define NETWORK_NT_CONNECTION_RESET UINT32_C(0xc000020d)
#define NETWORK_NT_NO_MEMORY UINT32_C(0xc0000017)
#define NETWORK_NT_CONNECTION_ACTIVE UINT32_C(0xc000023b)
#define NETWORK_NT_INVALID_CONNECTION UINT32_C(0xc0000140)
#define NETWORK_NT_PIPE_DISCONNECTED UINT32_C(0xc00000b0)
#define NETWORK_NT_IO_TIMEOUT UINT32_C(0xc00000b5)
#define NETWORK_NT_CONNECTION_REFUSED UINT32_C(0xc0000236)
#define NETWORK_NT_HOST_UNREACHABLE UINT32_C(0xc000023d)

static const NetworkErrorMapping error_mappings[] = {
    {EINTR, 10004, NETWORK_NT_UNSUCCESSFUL, RUNTIME_STATUS_IO_ERROR},
    {EBADF, 10009, NETWORK_NT_INVALID_HANDLE, RUNTIME_STATUS_NOT_FOUND},
    {EACCES, 10013, NETWORK_NT_ACCESS_DENIED, RUNTIME_STATUS_PERMISSION_DENIED},
    {EPERM, 10013, NETWORK_NT_ACCESS_DENIED, RUNTIME_STATUS_PERMISSION_DENIED},
    {EFAULT, 10014, NETWORK_NT_INVALID_PARAMETER, RUNTIME_STATUS_INVALID_ARGUMENT},
    {EINVAL, 10022, NETWORK_NT_INVALID_PARAMETER, RUNTIME_STATUS_INVALID_ARGUMENT},
    {EMFILE, 10024, NETWORK_NT_TOO_MANY_OPEN_FILES, RUNTIME_STATUS_LIMIT_REACHED},
    {ENFILE, 10024, NETWORK_NT_TOO_MANY_OPEN_FILES, RUNTIME_STATUS_LIMIT_REACHED},
    {EAGAIN, 10035, NETWORK_NT_DEVICE_NOT_READY, RUNTIME_STATUS_BUSY},
    {EWOULDBLOCK, 10035, NETWORK_NT_DEVICE_NOT_READY, RUNTIME_STATUS_BUSY},
    {EINPROGRESS, 10035, NETWORK_NT_DEVICE_NOT_READY, RUNTIME_STATUS_BUSY},
    {EALREADY, 10037, NETWORK_NT_ADDRESS_ALREADY_ASSOCIATED, RUNTIME_STATUS_BUSY},
    {ENOTSOCK, 10038, NETWORK_NT_OBJECT_TYPE_MISMATCH, RUNTIME_STATUS_INVALID_ARGUMENT},
    {EMSGSIZE, 10040, NETWORK_NT_BUFFER_OVERFLOW, RUNTIME_STATUS_LIMIT_REACHED},
    {EPROTOTYPE, 10041, NETWORK_NT_NOT_SUPPORTED, RUNTIME_STATUS_NOT_SUPPORTED},
    {ENOPROTOOPT, 10042, NETWORK_NT_INVALID_PARAMETER, RUNTIME_STATUS_NOT_SUPPORTED},
    {EPROTONOSUPPORT, 10043, NETWORK_NT_NOT_SUPPORTED, RUNTIME_STATUS_NOT_SUPPORTED},
#ifdef ESOCKTNOSUPPORT
    {ESOCKTNOSUPPORT, 10044, NETWORK_NT_NOT_SUPPORTED, RUNTIME_STATUS_NOT_SUPPORTED},
#endif
    {EOPNOTSUPP, 10045, NETWORK_NT_NOT_SUPPORTED, RUNTIME_STATUS_NOT_SUPPORTED},
    {EAFNOSUPPORT, 10047, NETWORK_NT_NOT_SUPPORTED, RUNTIME_STATUS_NOT_SUPPORTED},
    {EADDRINUSE, 10048, NETWORK_NT_SHARING_VIOLATION, RUNTIME_STATUS_ALREADY_EXISTS},
    {EADDRNOTAVAIL, 10049, NETWORK_NT_INVALID_ADDRESS_COMPONENT, RUNTIME_STATUS_NOT_FOUND},
    {ENETDOWN, 10050, NETWORK_NT_NETWORK_BUSY, RUNTIME_STATUS_IO_ERROR},
    {ENETUNREACH, 10051, NETWORK_NT_NETWORK_UNREACHABLE, RUNTIME_STATUS_IO_ERROR},
    {ECONNABORTED, 10053, NETWORK_NT_CONNECTION_ABORTED, RUNTIME_STATUS_IO_ERROR},
    {ECONNRESET, 10054, NETWORK_NT_CONNECTION_RESET, RUNTIME_STATUS_IO_ERROR},
    {EPIPE, 10054, NETWORK_NT_CONNECTION_RESET, RUNTIME_STATUS_IO_ERROR},
    {ENOBUFS, 10055, NETWORK_NT_NO_MEMORY, RUNTIME_STATUS_OUT_OF_MEMORY},
    {ENOMEM, 10055, NETWORK_NT_NO_MEMORY, RUNTIME_STATUS_OUT_OF_MEMORY},
    {EISCONN, 10056, NETWORK_NT_CONNECTION_ACTIVE, RUNTIME_STATUS_ALREADY_EXISTS},
    {ENOTCONN, 10057, NETWORK_NT_INVALID_CONNECTION, RUNTIME_STATUS_IO_ERROR},
#ifdef ESHUTDOWN
    {ESHUTDOWN, 10058, NETWORK_NT_PIPE_DISCONNECTED, RUNTIME_STATUS_IO_ERROR},
#endif
    {ETIMEDOUT, 10060, NETWORK_NT_IO_TIMEOUT, RUNTIME_STATUS_IO_ERROR},
    {ECONNREFUSED, 10061, NETWORK_NT_CONNECTION_REFUSED, RUNTIME_STATUS_IO_ERROR},
    {EHOSTUNREACH, 10065, NETWORK_NT_HOST_UNREACHABLE, RUNTIME_STATUS_IO_ERROR}
};

RuntimeStatus network_transport_status(int error_number, NetworkError *out_error)
{
    NetworkError error = {0};
    RuntimeStatus status = RUNTIME_STATUS_OK;
    if (error_number) {
        error = (NetworkError){10022, NETWORK_NT_UNSUCCESSFUL};
        status = RUNTIME_STATUS_IO_ERROR;
        for (size_t index = 0; index < sizeof(error_mappings) / sizeof(error_mappings[0]); ++index) {
            const NetworkErrorMapping *mapping = &error_mappings[index];
            if (mapping->native_error == error_number) {
                error = (NetworkError){mapping->winsock, mapping->ntstatus};
                status = mapping->status;
                break;
            }
        }
    }
    if (out_error) {
        *out_error = error;
    }
    return status;
}

NetworkError network_error_from_errno(int error_number)
{
    NetworkError error;
    network_transport_status(error_number, &error);
    return error;
}
