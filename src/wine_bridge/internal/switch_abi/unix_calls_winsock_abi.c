#include "unix_call_abi_internal.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "winerror.h"
#include "winsock2.h"
#include "ws2tcpip.h"

#include "networking.h"

typedef struct WinsockAddressInfoArguments {
    const char *node;
    const char *service;
    const ADDRINFOA *hints;
    ADDRINFOA *information;
    uint32_t *size;
} WinsockAddressInfoArguments;

typedef struct WinsockHostNameArguments {
    char *name;
    uint32_t size;
} WinsockHostNameArguments;

typedef struct WinsockHostNameArguments32 {
    uint32_t name;
    uint32_t size;
} WinsockHostNameArguments32;

typedef struct WinsockHostByNameArguments {
    const char *name;
    void *host;
    uint32_t *size;
} WinsockHostByNameArguments;

typedef struct WinsockHostByNameArguments32 {
    uint32_t name;
    uint32_t host;
    uint32_t size;
} WinsockHostByNameArguments32;

typedef struct WinsockHostByAddressArguments {
    const void *address;
    int32_t length;
    int32_t family;
    void *host;
    uint32_t *size;
} WinsockHostByAddressArguments;

typedef struct WinsockHostByAddressArguments32 {
    uint32_t address;
    int32_t length;
    int32_t family;
    uint32_t host;
    uint32_t size;
} WinsockHostByAddressArguments32;

typedef struct WinsockHostEntry {
    char *name;
    char **aliases;
    int16_t family, length;
    char **addresses;
} WinsockHostEntry;

typedef struct WinsockHostEntry32 {
    uint32_t name, aliases;
    int16_t family, length;
    uint32_t addresses;
} WinsockHostEntry32;

_Static_assert(sizeof(ADDRINFOA) == 48 && sizeof(WinsockAddressInfoArguments) == 40, "Native Winsock address info");
_Static_assert(sizeof(WinsockHostEntry) == 32 && sizeof(WinsockHostEntry32) == 16 &&
               sizeof(WinsockHostByAddressArguments) == 32 && sizeof(WinsockHostByAddressArguments32) == 20,
               "Pinned Winsock host layouts");

enum {
    IPV4_ADDRESS_BYTES = 4,
    WINSOCK_BUFFER_ALIGNMENT = 8,
    WINSOCK_INLINE_ADDRESSES = 8,
    IPV4_OCTET_MAX = UINT8_MAX,
    WINSOCK_AI_PASSIVE = 0x1,
    WINSOCK_AI_CANONNAME = 0x2,
    WINSOCK_AI_NUMERICHOST = 0x4,
    WINSOCK_IPPROTO_TCP = 6
};

static const char local_hostname[] = "wine-nx";
static const uint8_t loopback_address[IPV4_ADDRESS_BYTES] = {127, 0, 0, 1};
static const uint8_t wine_loopback_alias[IPV4_ADDRESS_BYTES] = {127, 12, 34, 56};

typedef struct WinsockAddresses {
    NetworkAddress inline_addresses[WINSOCK_INLINE_ADDRESSES];
    NetworkAddress *addresses;
    size_t count;
} WinsockAddresses;

static NTSTATUS winsock_resolver_error(RuntimeStatus status)
{
    switch (status) {
    case RUNTIME_STATUS_OK: return ERROR_SUCCESS;
    case RUNTIME_STATUS_NOT_FOUND: return WSAHOST_NOT_FOUND;
    case RUNTIME_STATUS_BUSY: return WSATRY_AGAIN;
    case RUNTIME_STATUS_OUT_OF_MEMORY: return ERROR_NOT_ENOUGH_MEMORY;
    case RUNTIME_STATUS_NOT_SUPPORTED: return WSAEAFNOSUPPORT;
    case RUNTIME_STATUS_INVALID_ARGUMENT: return WSAEINVAL;
    default: return WSANO_RECOVERY;
    }
}

static void winsock_free_addresses(WinsockAddresses *result)
{
    if (result->addresses != result->inline_addresses)
        free(result->addresses);
}

static NTSTATUS winsock_lookup_ipv4(const char *node, uint16_t port, WinsockAddresses *result)
{
    Networking *networking = networking_runtime(wine_bridge_active_runtime());
    if (!networking)
        return WSASYSNOTREADY;
    const NetworkDnsQuery query = {.name = node, .family = NETWORK_FAMILY_IPV4, .port = port};
    result->addresses = result->inline_addresses;
    RuntimeStatus status = network_dns_query(networking, &query, result->addresses,
                                             ENTRY_COUNT(result->inline_addresses), &result->count);
    if (status == RUNTIME_STATUS_LIMIT_REACHED && result->count > ENTRY_COUNT(result->inline_addresses)) {
        if (result->count > UINT32_MAX / sizeof(NetworkAddress))
            return WSAENOBUFS;
        size_t capacity = result->count;
        result->addresses = malloc(capacity * sizeof(*result->addresses));
        if (!result->addresses)
            return ERROR_NOT_ENOUGH_MEMORY;
        status = network_dns_query(networking, &query, result->addresses, capacity, &result->count);
        if (status != RUNTIME_STATUS_OK)
            winsock_free_addresses(result);
    }
    return winsock_resolver_error(status);
}

static bool parse_decimal(const char **cursor, uint32_t maximum, uint32_t *result)
{
    const char *text = *cursor;
    if (*text < '0' || *text > '9')
        return false;
    uint32_t number = 0;
    do {
        uint32_t digit = (uint32_t)(*text++ - '0');
        if (number > (maximum - digit) / 10)
            return false;
        number = number * 10 + digit;
    } while (*text >= '0' && *text <= '9');
    *cursor = text;
    *result = number;
    return true;
}

static bool parse_ipv4(const char *text, uint8_t *address)
{
    for (size_t index = 0; index < IPV4_ADDRESS_BYTES; ++index) {
        uint32_t octet;
        if (!parse_decimal(&text, IPV4_OCTET_MAX, &octet))
            return false;
        address[index] = (uint8_t)octet;
        if (index + 1 == IPV4_ADDRESS_BYTES)
            return *text == '\0';
        if (*text++ != '.')
            return false;
    }
    return false;
}

static NetworkAddress local_ipv4(void)
{
    NetworkUnicast address;
    size_t count;
    Networking *networking = networking_runtime(wine_bridge_active_runtime());
    if (networking) {
        RuntimeStatus status = network_nsi_query(networking, NETWORK_NSI_UNICAST, NETWORK_FAMILY_IPV4, 0,
                                                 &address, 1, &count);
        if ((status == RUNTIME_STATUS_OK || status == RUNTIME_STATUS_LIMIT_REACHED) && count)
            return address.address;
    }
    NetworkAddress fallback = {.family = NETWORK_FAMILY_IPV4};
    memcpy(fallback.bytes, loopback_address, sizeof(loopback_address));
    return fallback;
}

static NTSTATUS pack_address_info(const WinsockAddressInfoArguments *request, const WinsockAddresses *result,
                                  const char *canonical_name)
{
    size_t name_size = canonical_name ? strlen(canonical_name) + 1 : 0;
    size_t name_storage = (name_size + WINSOCK_BUFFER_ALIGNMENT - 1) & ~(size_t)(WINSOCK_BUFFER_ALIGNMENT - 1);
    size_t entry_size = sizeof(ADDRINFOA) + NETWORK_IPV4_SOCKADDR_SIZE;
    if (name_storage > UINT32_MAX || result->count > (UINT32_MAX - name_storage) / entry_size)
        return WSAENOBUFS;
    size_t required = result->count * entry_size + name_storage;
    if (!request->information || *request->size < required) {
        *request->size = (uint32_t)required;
        return ERROR_INSUFFICIENT_BUFFER;
    }

    memset(request->information, 0, required);
    uint8_t *cursor = (void *)request->information;
    for (size_t index = 0; index < result->count; ++index) {
        ADDRINFOA *entry = (void *)cursor;
        entry->ai_family = NETWORK_FAMILY_IPV4;
        entry->ai_socktype = request->hints ? request->hints->ai_socktype : NETWORK_SOCKET_STREAM;
        entry->ai_protocol = request->hints ? request->hints->ai_protocol : WINSOCK_IPPROTO_TCP;
        entry->ai_addr = (void *)(cursor + sizeof(*entry));
        size_t address_size;
        RuntimeStatus status = network_sockaddr_encode_windows(&result->addresses[index], entry->ai_addr,
                                                               NETWORK_IPV4_SOCKADDR_SIZE, &address_size);
        if (status != RUNTIME_STATUS_OK)
            return winsock_resolver_error(status);
        entry->ai_addrlen = address_size;
        cursor += entry_size;
        if (!index && name_size) {
            entry->ai_canonname = (void *)cursor;
            memcpy(cursor, canonical_name, name_size);
            cursor += name_storage;
        }
        if (index + 1 < result->count)
            entry->ai_next = (void *)cursor;
    }
    return ERROR_SUCCESS;
}

static NTSTATUS winsock_get_address_info(void *arguments)
{
    const WinsockAddressInfoArguments *request = arguments;
    if (!request || !request->size)
        return WSAEFAULT;
    if (!request->node && !request->service)
        return WSAHOST_NOT_FOUND;
    if (request->hints && request->hints->ai_family != NETWORK_FAMILY_UNSPECIFIED &&
        request->hints->ai_family != NETWORK_FAMILY_IPV4)
        return WSAEAFNOSUPPORT;
    uint32_t port = 0;
    const char *service = request->service;
    if (service && *service && (!parse_decimal(&service, UINT16_MAX, &port) || *service))
        return WSATYPE_NOT_FOUND;

    WinsockAddresses result = {.count = 1};
    result.addresses = result.inline_addresses;
    result.addresses[0] = (NetworkAddress){.family = NETWORK_FAMILY_IPV4, .port = (uint16_t)port};
    int flags = request->hints ? request->hints->ai_flags : 0;
    if (!request->node) {
        if (!(flags & WINSOCK_AI_PASSIVE))
            memcpy(result.addresses[0].bytes, loopback_address, sizeof(loopback_address));
    } else if (!parse_ipv4(request->node, result.addresses[0].bytes)) {
        if (flags & WINSOCK_AI_NUMERICHOST)
            return WSAHOST_NOT_FOUND;
        NTSTATUS status = winsock_lookup_ipv4(request->node, (uint16_t)port, &result);
        if (status != ERROR_SUCCESS)
            return status;
    }
    const char *canonical_name = flags & WINSOCK_AI_CANONNAME ? request->node : NULL;
    NTSTATUS status = pack_address_info(request, &result, canonical_name);
    winsock_free_addresses(&result);
    return status;
}

static NTSTATUS winsock_get_hostname(void *arguments)
{
    const WinsockHostNameArguments *request = arguments;
    if (!request || !request->name)
        return WSAEFAULT;
    if (request->size < sizeof(local_hostname))
        return ERROR_INSUFFICIENT_BUFFER;
    memcpy(request->name, local_hostname, sizeof(local_hostname));
    return ERROR_SUCCESS;
}

static NTSTATUS winsock_get_hostname32(void *arguments)
{
    const WinsockHostNameArguments32 *request = arguments;
    if (!request)
        return WSAEFAULT;
    WinsockHostNameArguments native = {GUEST_POINTER(request->name), request->size};
    return winsock_get_hostname(&native);
}

static bool is_local_hostname(const char *name)
{
    if (!name || !*name)
        return true;
    for (size_t index = 0; index < sizeof(local_hostname); ++index) {
        char character = name[index];
        if (character >= 'A' && character <= 'Z')
            character += 'a' - 'A';
        if (character != local_hostname[index])
            return false;
    }
    return true;
}

static NTSTATUS pack_host_entry(const char *name, const NetworkAddress *addresses, size_t count,
                                void *buffer, uint32_t *size, bool wow64)
{
    size_t entry_size = wow64 ? sizeof(WinsockHostEntry32) : sizeof(WinsockHostEntry);
    size_t pointer_size = wow64 ? sizeof(uint32_t) : sizeof(void *);
    size_t name_size = strlen(name) + 1;
    size_t fixed_size = entry_size + 2 * pointer_size;
    if (name_size > UINT32_MAX - fixed_size ||
        count > (UINT32_MAX - fixed_size - name_size) / (pointer_size + IPV4_ADDRESS_BYTES))
        return WSAENOBUFS;
    size_t required = fixed_size + count * (pointer_size + IPV4_ADDRESS_BYTES) + name_size;
    if (!buffer || *size < required) {
        *size = (uint32_t)required;
        return ERROR_INSUFFICIENT_BUFFER;
    }
    if (wow64 && ((uintptr_t)buffer > UINT32_MAX || required - 1 > UINT32_MAX - (uintptr_t)buffer))
        return WSAEFAULT;
    memset(buffer, 0, required);
    uint8_t *aliases = (uint8_t *)buffer + entry_size;
    uint8_t *pointer_array = aliases + pointer_size;
    uint8_t *data = pointer_array + (count + 1) * pointer_size;
    char *name_slot = (void *)(data + count * IPV4_ADDRESS_BYTES);
    for (size_t index = 0; index < count; ++index) {
        if (wow64)
            ((uint32_t *)pointer_array)[index] = (uint32_t)(uintptr_t)data;
        else
            ((char **)pointer_array)[index] = (void *)data;
        memcpy(data, addresses[index].bytes, IPV4_ADDRESS_BYTES);
        data += IPV4_ADDRESS_BYTES;
    }
    memcpy(name_slot, name, name_size);
    if (wow64) {
        *(WinsockHostEntry32 *)buffer = (WinsockHostEntry32){
            (uint32_t)(uintptr_t)name_slot, (uint32_t)(uintptr_t)aliases, NETWORK_FAMILY_IPV4, IPV4_ADDRESS_BYTES,
            (uint32_t)(uintptr_t)pointer_array
        };
    } else {
        *(WinsockHostEntry *)buffer = (WinsockHostEntry){
            name_slot, (void *)aliases, NETWORK_FAMILY_IPV4, IPV4_ADDRESS_BYTES, (void *)pointer_array
        };
    }
    return ERROR_SUCCESS;
}

static NTSTATUS winsock_host_by_name(const char *name, void *host, uint32_t *size, bool wow64)
{
    if (!size)
        return WSAEFAULT;
    if (is_local_hostname(name)) {
        NetworkAddress address = local_ipv4();
        return pack_host_entry(local_hostname, &address, 1, host, size, wow64);
    }
    WinsockAddresses result;
    NTSTATUS status = winsock_lookup_ipv4(name, 0, &result);
    if (status == ERROR_SUCCESS) {
        status = pack_host_entry(name, result.addresses, result.count, host, size, wow64);
        winsock_free_addresses(&result);
    }
    return status;
}

static NTSTATUS winsock_get_host_by_name(void *arguments)
{
    const WinsockHostByNameArguments *request = arguments;
    return request ? winsock_host_by_name(request->name, request->host, request->size, false) : WSAEFAULT;
}

static NTSTATUS winsock_get_host_by_name32(void *arguments)
{
    const WinsockHostByNameArguments32 *request = arguments;
    return request ? winsock_host_by_name(GUEST_POINTER(request->name), GUEST_POINTER(request->host),
                                          GUEST_POINTER(request->size), true) : WSAEFAULT;
}

static NTSTATUS winsock_host_by_address(const WinsockHostByAddressArguments *request, bool wow64)
{
    if (!request || !request->address || !request->size || request->length < IPV4_ADDRESS_BYTES)
        return WSAEFAULT;
    if (request->family != NETWORK_FAMILY_IPV4)
        return WSAEAFNOSUPPORT;
    NetworkAddress address = local_ipv4();
    if (!memcmp(request->address, loopback_address, IPV4_ADDRESS_BYTES) ||
        !memcmp(request->address, wine_loopback_alias, IPV4_ADDRESS_BYTES))
        memcpy(address.bytes, loopback_address, IPV4_ADDRESS_BYTES);
    else if (memcmp(request->address, address.bytes, IPV4_ADDRESS_BYTES))
        return WSANO_RECOVERY;
    return pack_host_entry(local_hostname, &address, 1, request->host, request->size, wow64);
}

static NTSTATUS winsock_get_host_by_address(void *arguments)
{
    return winsock_host_by_address(arguments, false);
}

static NTSTATUS winsock_get_host_by_address32(void *arguments)
{
    const WinsockHostByAddressArguments32 *request = arguments;
    if (!request)
        return WSAEFAULT;
    WinsockHostByAddressArguments native = {GUEST_POINTER(request->address), request->length, request->family,
                                           GUEST_POINTER(request->host), GUEST_POINTER(request->size)};
    return winsock_host_by_address(&native, true);
}

const unixlib_entry_t wine_nx_ws2_32_unix_funcs[] = {
    winsock_get_address_info, winsock_get_host_by_address, winsock_get_host_by_name,
    winsock_get_hostname, wine_bridge_unix_not_implemented
};

const unixlib_entry_t wine_nx_ws2_32_wow64_unix_funcs[5] = {
    wine_bridge_unix_not_implemented, winsock_get_host_by_address32, winsock_get_host_by_name32,
    winsock_get_hostname32, wine_bridge_unix_not_implemented
};
const unsigned int wine_nx_ws2_32_wow64_unix_count = ENTRY_COUNT(wine_nx_ws2_32_wow64_unix_funcs);
