#include "networking_internal.h"

uint8_t network_prefix_length(const uint8_t *mask, size_t size)
{
    uint8_t prefix = 0;
    for (size_t index = 0; index < size; ++index) {
        for (unsigned int bit = 0x80; bit; bit >>= 1) {
            if (!(mask[index] & bit)) {
                return prefix;
            }
            ++prefix;
        }
    }
    return prefix;
}

uint64_t network_interface_luid(const NetworkInterface *interface)
{
    enum { LUID_INDEX_BITS = 24, LUID_INDEX_SHIFT = 24, LUID_TYPE_SHIFT = 48 };
    const uint32_t index_mask = (UINT32_C(1) << LUID_INDEX_BITS) - 1;
    return interface ? ((uint64_t)(interface->type & UINT16_MAX) << LUID_TYPE_SHIFT) |
                       ((uint64_t)(interface->index & index_mask) << LUID_INDEX_SHIFT) : 0;
}

static RuntimeStatus query_status(RuntimeStatus status, const void *rows, size_t capacity, size_t count)
{
    return status == RUNTIME_STATUS_OK && rows && capacity < count ? RUNTIME_STATUS_LIMIT_REACHED : status;
}

RuntimeStatus network_nsi_query(Networking *networking, NetworkNsiTable table, uint16_t family,
                                uint32_t interface_index, void *rows, size_t capacity, size_t *out_count)
{
    if (!networking || table < NETWORK_NSI_INTERFACES || table > NETWORK_NSI_ROUTES ||
        !network_family_filter_valid(family) || (!rows && capacity) || !out_count) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    *out_count = 0;
    if (!networking->backend.nsi_query) {
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
    RuntimeStatus status = networking->backend.nsi_query(networking->backend_context, table, family,
                                                          interface_index, rows, capacity, out_count);
    return query_status(status, rows, capacity, *out_count);
}

RuntimeStatus network_dns_query(Networking *networking, const NetworkDnsQuery *query,
                                NetworkAddress *addresses, size_t capacity, size_t *out_count)
{
    if (!networking || !query || !query->name || !*query->name || !network_family_filter_valid(query->family) ||
        (!addresses && capacity) || !out_count) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    *out_count = 0;
    if (!networking->backend.dns_query) {
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
    RuntimeStatus status = networking->backend.dns_query(networking->backend_context, query, addresses,
                                                          capacity, out_count);
    return query_status(status, addresses, capacity, *out_count);
}

RuntimeStatus network_dns_servers(Networking *networking, uint16_t family, NetworkAddress *addresses,
                                  size_t capacity, size_t *out_count)
{
    if (!networking || !network_family_filter_valid(family) || (!addresses && capacity) || !out_count) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    *out_count = 0;
    if (!networking->backend.dns_servers) {
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
    RuntimeStatus status = networking->backend.dns_servers(networking->backend_context, family, addresses,
                                                            capacity, out_count);
    return query_status(status, addresses, capacity, *out_count);
}
