#include "unix_call_abi_internal.h"

#include <string.h>

#include "windns.h"
#include "winsock2.h"

#include "networking.h"

typedef struct DnsSearchListArguments {
    WCHAR *list;
    DWORD *length;
} DnsSearchListArguments;

typedef struct DnsSearchListArguments32 {
    uint32_t list;
    uint32_t length;
} DnsSearchListArguments32;

typedef struct DnsServerListArguments {
    USHORT family;
    DNS_ADDR_ARRAY *addresses;
    DWORD *length;
} DnsServerListArguments;

typedef struct DnsServerListArguments32 {
    USHORT family;
    uint32_t addresses;
    uint32_t length;
} DnsServerListArguments32;

_Static_assert(offsetof(DnsServerListArguments, addresses) == 8 &&
               sizeof(DnsServerListArguments) == 24 && sizeof(DnsServerListArguments32) == 12,
               "Pinned DNS server list arguments");
_Static_assert(sizeof(DNS_ADDR) == 64 && offsetof(DNS_ADDR_ARRAY, AddrArray) == 32, "Pinned DNS address array");

static NTSTATUS dns_get_search_list(void *arguments)
{
    const DnsSearchListArguments *request = arguments;
    if (!request || !request->length)
        return ERROR_INVALID_PARAMETER;
    DWORD capacity = *request->length;
    *request->length = sizeof(WCHAR);
    if (!request->list)
        return ERROR_SUCCESS;
    if (capacity < sizeof(WCHAR))
        return ERROR_MORE_DATA;
    *request->list = 0;
    return ERROR_SUCCESS;
}

static NTSTATUS dns_get_search_list32(void *arguments)
{
    const DnsSearchListArguments32 *request = arguments;
    if (!request)
        return ERROR_INVALID_PARAMETER;
    DnsSearchListArguments native = {GUEST_POINTER(request->list), GUEST_POINTER(request->length)};
    return dns_get_search_list(&native);
}

static NTSTATUS dns_get_server_list(void *arguments)
{
    const DnsServerListArguments *request = arguments;
    if (!request || !request->length ||
        (request->family != NETWORK_FAMILY_UNSPECIFIED && request->family != NETWORK_FAMILY_IPV4 &&
         request->family != NETWORK_FAMILY_IPV6))
        return ERROR_INVALID_PARAMETER;

    enum { SWITCH_DNS_SERVER_COUNT = 2 };
    NetworkAddress addresses[SWITCH_DNS_SERVER_COUNT];
    size_t count = 0;
    if (request->family != NETWORK_FAMILY_IPV6) {
        Networking *networking = networking_runtime(wine_bridge_active_runtime());
        RuntimeStatus status = network_dns_servers(networking, request->family, addresses, ENTRY_COUNT(addresses),
                                                    &count);
        if (status != RUNTIME_STATUS_OK || count > ENTRY_COUNT(addresses))
            return ERROR_GEN_FAILURE;
    }
    DWORD required = offsetof(DNS_ADDR_ARRAY, AddrArray) + count * sizeof(DNS_ADDR);
    DWORD capacity = *request->length;
    *request->length = required;
    DNS_ADDR_ARRAY *output = request->addresses;
    if (!output)
        return ERROR_SUCCESS;
    if (capacity < required)
        return ERROR_MORE_DATA;
    memset(output, 0, required);
    output->MaxCount = output->AddrCount = (DWORD)count;
    output->Family = request->family;
    DNS_ADDR *entries = (void *)((unsigned char *)output + offsetof(DNS_ADDR_ARRAY, AddrArray));
    for (size_t index = 0; index < count; ++index) {
        size_t length;
        RuntimeStatus status = network_sockaddr_encode_windows(&addresses[index], entries[index].MaxSa,
                                                               sizeof(entries[index].MaxSa), &length);
        if (status != RUNTIME_STATUS_OK)
            return ERROR_GEN_FAILURE;
        entries[index].Data.DnsAddrUserDword[0] = (DWORD)length;
    }
    return ERROR_SUCCESS;
}

static NTSTATUS dns_get_server_list32(void *arguments)
{
    const DnsServerListArguments32 *request = arguments;
    if (!request)
        return ERROR_INVALID_PARAMETER;
    DnsServerListArguments native = {request->family, GUEST_POINTER(request->addresses),
                                     GUEST_POINTER(request->length)};
    return dns_get_server_list(&native);
}

static NTSTATUS dns_set_server_list(void *arguments)
{
    (void)arguments;
    return ERROR_NOT_SUPPORTED;
}

static NTSTATUS dns_query_records(void *arguments)
{
    (void)arguments;
    return DNS_ERROR_RCODE_NOT_IMPLEMENTED;
}

const unixlib_entry_t wine_nx_dnsapi_unix_funcs[] = {
    dns_get_search_list, dns_get_server_list, dns_set_server_list, dns_query_records
};
const unixlib_entry_t wine_nx_dnsapi_wow64_unix_funcs[] = {
    dns_get_search_list32, dns_get_server_list32, dns_set_server_list, dns_query_records
};
const unsigned int wine_nx_dnsapi_wow64_unix_count = ENTRY_COUNT(wine_nx_dnsapi_wow64_unix_funcs);
