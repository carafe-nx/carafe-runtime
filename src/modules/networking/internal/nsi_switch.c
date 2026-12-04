#include "networking_internal.h"

#ifdef __SWITCH__

#include <errno.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/route.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

enum {
    ROUTE_TABLE_ATTEMPTS = 3,
    ROUTE_HEADER_SIZE = 4,
    ROUTE_VERSION_OFFSET = 2,
    ROUTE_TYPE_OFFSET = 3,
    INTERFACE_ADDRESSES_OFFSET = 4,
    INTERFACE_FLAGS_OFFSET = 8,
    INTERFACE_INDEX_OFFSET = 12,
    INTERFACE_DATA_OFFSET = 16,
    INTERFACE_DATA_TYPE = 0,
    INTERFACE_DATA_LINK_STATE = 4,
    INTERFACE_DATA_SPEED_EXPONENT = 6,
    INTERFACE_DATA_LENGTH = 7,
    INTERFACE_DATA_MTU = 8,
    INTERFACE_DATA_METRIC = 12,
    INTERFACE_DATA_SPEED = 16,
    INTERFACE_DATA_IN_PACKETS = 20,
    INTERFACE_DATA_IN_ERRORS = 24,
    INTERFACE_DATA_OUT_PACKETS = 28,
    INTERFACE_DATA_OUT_ERRORS = 32,
    INTERFACE_DATA_IN_BYTES = 40,
    INTERFACE_DATA_OUT_BYTES = 44,
    INTERFACE_DATA_IN_MULTICAST = 48,
    INTERFACE_DATA_OUT_MULTICAST = 52,
    INTERFACE_DATA_IN_DROPS = 56,
    INTERFACE_MINIMUM_DATA_SIZE = 64,
    FORWARD_HEADER_SIZE = 92,
    FORWARD_INDEX_OFFSET = 4,
    FORWARD_FLAGS_OFFSET = 8,
    FORWARD_ADDRESSES_OFFSET = 12,
    FORWARD_METRIC_OFFSET = 44,
    BSD_ADDRESS_HEADER_SIZE = 2
};

typedef struct RouteTable {
    uint8_t *bytes;
    size_t size;
} RouteTable;

typedef struct NsiRows {
    uint32_t interface_index;
    void *rows;
    size_t capacity;
    size_t count;
} NsiRows;

static RuntimeStatus read_route_table(int table, RouteTable *out_table)
{
    int mib[] = {CTL_NET, PF_ROUTE, 0, AF_INET, table, 0};
    const unsigned int mib_count = sizeof(mib) / sizeof(mib[0]);
    for (unsigned int attempt = 0; attempt < ROUTE_TABLE_ATTEMPTS; ++attempt) {
        size_t capacity = 0;
        if (sysctl(mib, mib_count, NULL, &capacity, NULL, 0)) {
            return network_transport_status(errno, NULL);
        }
        if (!capacity) {
            return RUNTIME_STATUS_OK;
        }
        uint8_t *bytes = malloc(capacity);
        if (!bytes) {
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        }
        size_t size = capacity;
        int error = sysctl(mib, mib_count, bytes, &size, NULL, 0) ? errno : 0;
        if (!error && size <= capacity) {
            *out_table = (RouteTable){.bytes = bytes, .size = size};
            return RUNTIME_STATUS_OK;
        }
        free(bytes);
        if (error != ENOMEM) {
            return error ? network_transport_status(error, NULL) : RUNTIME_STATUS_IO_ERROR;
        }
    }
    return RUNTIME_STATUS_BUSY;
}

static uint16_t read_route_u16(const uint8_t *bytes)
{
    uint16_t value;
    memcpy(&value, bytes, sizeof(value));
    return value;
}

static uint32_t read_route_u32(const uint8_t *bytes)
{
    uint32_t value;
    memcpy(&value, bytes, sizeof(value));
    return value;
}

static size_t route_message_size(const uint8_t *message, size_t remaining)
{
    if (remaining < ROUTE_HEADER_SIZE || message[ROUTE_VERSION_OFFSET] != RTM_VERSION) {
        return 0;
    }
    size_t message_size = read_route_u16(message);
    return message_size >= ROUTE_HEADER_SIZE && message_size <= remaining ? message_size : 0;
}

static bool read_route_addresses(const uint8_t *bytes, size_t length, uint32_t mask, const uint8_t **addresses)
{
    size_t alignment = sizeof(long);
    for (unsigned int index = 0; index < RTAX_MAX; ++index) {
        addresses[index] = NULL;
        if (!(mask & (UINT32_C(1) << index))) {
            continue;
        }
        if (length < BSD_ADDRESS_HEADER_SIZE || bytes[0] == 1) {
            return false;
        }
        size_t occupied = bytes[0] ? (bytes[0] + alignment - 1) & ~(alignment - 1) : alignment;
        if (length < occupied) {
            return false;
        }
        addresses[index] = bytes;
        bytes += occupied;
        length -= occupied;
    }
    return true;
}

static void copy_ipv4(uint8_t *destination, const uint8_t *source)
{
    size_t offset = offsetof(struct sockaddr_in, sin_addr);
    if (source && source[0] > offset) {
        size_t length = source[0] - offset;
        memcpy(destination, source + offset, length < sizeof(struct in_addr) ? length : sizeof(struct in_addr));
    }
}

static uint8_t route_prefix_length(const uint8_t *mask)
{
    uint8_t bytes[sizeof(struct in_addr)] = {0};
    copy_ipv4(bytes, mask);
    return network_prefix_length(bytes, sizeof(bytes));
}

static bool interface_matches(const NsiRows *output, uint32_t interface_index)
{
    return !output->interface_index || output->interface_index == interface_index;
}

static RuntimeStatus append_interface(const uint8_t *message, size_t length, NsiRows *output)
{
    if (length < INTERFACE_DATA_OFFSET + INTERFACE_MINIMUM_DATA_SIZE) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    uint32_t index = read_route_u16(message + INTERFACE_INDEX_OFFSET);
    if (!interface_matches(output, index)) {
        return RUNTIME_STATUS_OK;
    }
    const uint8_t *data = message + INTERFACE_DATA_OFFSET;
    size_t header_size = INTERFACE_DATA_OFFSET + data[INTERFACE_DATA_LENGTH];
    const uint8_t *addresses[RTAX_MAX];
    if (header_size < INTERFACE_DATA_OFFSET + INTERFACE_MINIMUM_DATA_SIZE || header_size > length ||
        !read_route_addresses(message + header_size, length - header_size,
                              read_route_u32(message + INTERFACE_ADDRESSES_OFFSET), addresses)) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    const uint8_t *link = addresses[RTAX_IFP];
    size_t link_header_size = offsetof(struct sockaddr_dl, sdl_data);
    if (!link || link[0] < link_header_size || link[1] != AF_LINK) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    size_t name_length = link[offsetof(struct sockaddr_dl, sdl_nlen)];
    size_t hardware_length = link[offsetof(struct sockaddr_dl, sdl_alen)];
    if (link_header_size + name_length + hardware_length > link[0] ||
        name_length >= NETWORK_INTERFACE_NAME_SIZE || hardware_length > NETWORK_HARDWARE_ADDRESS_SIZE) {
        return RUNTIME_STATUS_IO_ERROR;
    }

    NetworkInterface row = {
        .index = index,
        .type = data[INTERFACE_DATA_TYPE],
        .mtu = read_route_u32(data + INTERFACE_DATA_MTU),
        .metric = read_route_u32(data + INTERFACE_DATA_METRIC),
        .up = (read_route_u32(message + INTERFACE_FLAGS_OFFSET) & IFF_UP) != 0,
        .hardware_address_length = (uint32_t)hardware_length,
        .speed = read_route_u32(data + INTERFACE_DATA_SPEED),
        .received_bytes = read_route_u32(data + INTERFACE_DATA_IN_BYTES),
        .sent_bytes = read_route_u32(data + INTERFACE_DATA_OUT_BYTES),
        .received_packets = read_route_u32(data + INTERFACE_DATA_IN_PACKETS),
        .sent_packets = read_route_u32(data + INTERFACE_DATA_OUT_PACKETS),
        .received_multicast = read_route_u32(data + INTERFACE_DATA_IN_MULTICAST),
        .sent_multicast = read_route_u32(data + INTERFACE_DATA_OUT_MULTICAST),
        .receive_errors = read_route_u32(data + INTERFACE_DATA_IN_ERRORS),
        .send_errors = read_route_u32(data + INTERFACE_DATA_OUT_ERRORS),
        .receive_drops = read_route_u32(data + INTERFACE_DATA_IN_DROPS)
    };
    row.connected = row.up && data[INTERFACE_DATA_LINK_STATE] != LINK_STATE_DOWN;
    for (unsigned int power = 0; row.speed && power < data[INTERFACE_DATA_SPEED_EXPONENT]; ++power) {
        if (row.speed > UINT64_MAX / 10) {
            return RUNTIME_STATUS_IO_ERROR;
        }
        row.speed *= 10;
    }
    if (output->count < output->capacity) {
        memcpy(row.name, link + link_header_size, name_length);
        memcpy(row.hardware_address, link + link_header_size + name_length, hardware_length);
        ((NetworkInterface *)output->rows)[output->count] = row;
    }
    ++output->count;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus append_unicast(const uint8_t *message, size_t length, NsiRows *output)
{
    struct ifa_msghdr header;
    if (length < sizeof(header)) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    memcpy(&header, message, sizeof(header));
    if (!interface_matches(output, header.ifam_index)) {
        return RUNTIME_STATUS_OK;
    }
    const uint8_t *addresses[RTAX_MAX];
    if (!read_route_addresses(message + sizeof(header), length - sizeof(header), header.ifam_addrs, addresses)) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    const uint8_t *address = addresses[RTAX_IFA];
    if (!address || address[1] != AF_INET) {
        return RUNTIME_STATUS_OK;
    }
    if (address[0] < sizeof(struct sockaddr_in)) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    if (output->count < output->capacity) {
        NetworkUnicast row = {
            .interface_index = header.ifam_index, .address.family = NETWORK_FAMILY_IPV4,
            .prefix_length = route_prefix_length(addresses[RTAX_NETMASK])
        };
        copy_ipv4(row.address.bytes, address);
        ((NetworkUnicast *)output->rows)[output->count] = row;
    }
    ++output->count;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus query_interfaces(const RouteTable *table, NetworkNsiTable kind, NsiRows *output)
{
    for (size_t offset = 0; offset < table->size;) {
        const uint8_t *message = table->bytes + offset;
        size_t length = route_message_size(message, table->size - offset);
        if (!length) {
            return RUNTIME_STATUS_IO_ERROR;
        }
        RuntimeStatus status = RUNTIME_STATUS_OK;
        if (message[ROUTE_TYPE_OFFSET] == RTM_IFINFO && kind == NETWORK_NSI_INTERFACES) {
            status = append_interface(message, length, output);
        } else if (message[ROUTE_TYPE_OFFSET] == RTM_NEWADDR && kind == NETWORK_NSI_UNICAST) {
            status = append_unicast(message, length, output);
        }
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
        offset += length;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus append_forward(const uint8_t *message, size_t length, const RouteTable *interfaces, NsiRows *output)
{
    if (length < FORWARD_HEADER_SIZE) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    uint32_t index = read_route_u16(message + FORWARD_INDEX_OFFSET);
    uint32_t flags = read_route_u32(message + FORWARD_FLAGS_OFFSET);
    if (!index || !interface_matches(output, index) || !(flags & RTF_UP) ||
        (flags & (RTF_REJECT | RTF_BLACKHOLE | RTF_LLDATA))) {
        return RUNTIME_STATUS_OK;
    }
    const uint8_t *addresses[RTAX_MAX];
    if (!read_route_addresses(message + FORWARD_HEADER_SIZE, length - FORWARD_HEADER_SIZE,
                              read_route_u32(message + FORWARD_ADDRESSES_OFFSET), addresses)) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    if (!addresses[RTAX_DST] || addresses[RTAX_DST][1] != AF_INET) {
        return RUNTIME_STATUS_OK;
    }
    NetworkInterface interface;
    NsiRows matching = {.interface_index = index, .rows = &interface, .capacity = 1};
    RuntimeStatus status = query_interfaces(interfaces, NETWORK_NSI_INTERFACES, &matching);
    if (status != RUNTIME_STATUS_OK || !matching.count) {
        return status;
    }
    if (output->count < output->capacity) {
        NetworkRoute row = {
            .interface_index = index, .metric = read_route_u32(message + FORWARD_METRIC_OFFSET),
            .prefix.family = NETWORK_FAMILY_IPV4, .next_hop.family = NETWORK_FAMILY_IPV4,
            .prefix_length = flags & RTF_HOST ? sizeof(struct in_addr) * 8 : route_prefix_length(addresses[RTAX_NETMASK]),
            .loopback = interface.type == NETWORK_LOOPBACK_INTERFACE_TYPE
        };
        copy_ipv4(row.prefix.bytes, addresses[RTAX_DST]);
        if (addresses[RTAX_GATEWAY] && addresses[RTAX_GATEWAY][1] == AF_INET) {
            copy_ipv4(row.next_hop.bytes, addresses[RTAX_GATEWAY]);
        }
        ((NetworkRoute *)output->rows)[output->count] = row;
    }
    ++output->count;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus query_routes(const RouteTable *interfaces, NsiRows *output)
{
    RouteTable routes = {0};
    RuntimeStatus status = read_route_table(NET_RT_DUMP, &routes);
    for (size_t offset = 0; status == RUNTIME_STATUS_OK && offset < routes.size;) {
        const uint8_t *message = routes.bytes + offset;
        size_t length = route_message_size(message, routes.size - offset);
        if (!length) {
            status = RUNTIME_STATUS_IO_ERROR;
            break;
        }
        status = append_forward(message, length, interfaces, output);
        offset += length;
    }
    free(routes.bytes);
    return status;
}

RuntimeStatus network_switch_nsi_query(void *context, NetworkNsiTable table, uint16_t family,
                                       uint32_t interface_index, void *rows, size_t capacity, size_t *out_count)
{
    (void)context;
    if (family == NETWORK_FAMILY_IPV6) {
        return RUNTIME_STATUS_OK;
    }
    RouteTable interfaces = {0};
    RuntimeStatus status = read_route_table(NET_RT_IFLIST, &interfaces);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    NsiRows output = {.interface_index = interface_index, .rows = rows, .capacity = capacity};
    status = table == NETWORK_NSI_ROUTES ? query_routes(&interfaces, &output) :
             query_interfaces(&interfaces, table, &output);
    free(interfaces.bytes);
    if (status == RUNTIME_STATUS_OK) {
        *out_count = output.count;
    }
    return status;
}

#endif
