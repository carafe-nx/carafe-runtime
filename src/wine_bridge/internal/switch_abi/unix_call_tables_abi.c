#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#define WIN32_LEAN_AND_MEAN
#ifndef WINE_UNIX_LIB
#define WINE_UNIX_LIB
#endif
#define USE_WS_PREFIX
#include "wine/unixlib.h"
#include "windns.h"
#include "winerror.h"
#include "winsock2.h"
#include "ws2tcpip.h"
#include "xinput.h"
#include "mmreg.h"
#include "mmsystem.h"
#include "mmddk.h"
#include "mferror.h"

#include "audio.h"
#include "networking.h"
#include "translation.h"
#include "windowing.h"
#include "display_settings_abi.h"
#include "wine_bridge.h"

extern RuntimeContext *wine_bridge_active_runtime(void);
extern GuestProcess *wine_bridge_current_process(void);
extern WineBridgeNtStatus wine_bridge_runtime_to_ntstatus(RuntimeStatus status);

#define ENTRY_COUNT(entries) (sizeof(entries) / sizeof((entries)[0]))
#define GUEST_POINTER(value) ((void *)(uintptr_t)(value))

static NTSTATUS unix_not_implemented(void *arguments)
{
    (void)arguments;
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS unix_not_supported(void *arguments)
{
    (void)arguments;
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS unix_success(void *arguments)
{
    (void)arguments;
    return STATUS_SUCCESS;
}

#define FEX_ENTRY(name, slot) \
    static NTSTATUS name(void *arguments) \
    { \
        return translation_fex_unix_table[slot](arguments); \
    }

FEX_ENTRY(fex_stats_area, TRANSLATION_FEX_STATS_AREA)
FEX_ENTRY(fex_stats_delete, TRANSLATION_FEX_STATS_DELETE)
FEX_ENTRY(fex_query, TRANSLATION_FEX_QUERY)
FEX_ENTRY(fex_allocate, TRANSLATION_FEX_ALLOCATE)
FEX_ENTRY(fex_release, TRANSLATION_FEX_RELEASE)
FEX_ENTRY(fex_flush, TRANSLATION_FEX_FLUSH)
FEX_ENTRY(fex_attach_thread, TRANSLATION_FEX_ATTACH_THREAD)
FEX_ENTRY(fex_heap_allocate, TRANSLATION_FEX_HEAP_ALLOCATE)
FEX_ENTRY(fex_heap_reallocate, TRANSLATION_FEX_HEAP_REALLOCATE)
FEX_ENTRY(fex_heap_free, TRANSLATION_FEX_HEAP_FREE)
FEX_ENTRY(fex_protect_code, TRANSLATION_FEX_PROTECT_CODE)
FEX_ENTRY(fex_allocate_engine_view, TRANSLATION_FEX_ALLOCATE_ENGINE_VIEW)

#undef FEX_ENTRY

const unixlib_entry_t wine_nx_fex_unix_funcs[] = {
    unix_not_supported, unix_not_supported, unix_not_supported, unix_not_supported,
    fex_stats_area, fex_stats_delete, unix_not_supported,
    fex_query, fex_allocate, fex_release, fex_flush, fex_attach_thread,
    fex_heap_allocate, fex_heap_reallocate, fex_heap_free, fex_protect_code, fex_allocate_engine_view
};

_Static_assert(TRANSLATION_FEX_ABI_VERSION == 3 && TRANSLATION_FEX_ALLOCATE_ENGINE_VIEW == 16 &&
               ENTRY_COUNT(wine_nx_fex_unix_funcs) == 17, "Pinned FEX v3 slot layout");
_Static_assert(sizeof(TranslationFexEngineView) == 32 && offsetof(TranslationFexEngineView, wide) == 24,
               "Pinned FEX engine view arguments");

typedef struct XInputStateArguments {
    DWORD index;
    DWORD connected;
    XINPUT_STATE state;
} XInputStateArguments;

typedef struct XInputVibrationArguments {
    DWORD index;
    DWORD connected;
    XINPUT_VIBRATION vibration;
} XInputVibrationArguments;

_Static_assert(sizeof(XInputStateArguments) == 24 && offsetof(XInputStateArguments, state) == 8,
               "Native and WoW64 XInput state");
_Static_assert(sizeof(XInputVibrationArguments) == 12, "Native and WoW64 XInput vibration");

static RuntimeStatus read_gamepad(DWORD index, WindowingGamepad *gamepad)
{
    RuntimeContext *runtime = wine_bridge_active_runtime();
    if (!runtime)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    if (index == 0) {
        RuntimeStatus status = windowing_poll_switch_pad(runtime);
        if (status != RUNTIME_STATUS_OK)
            return status;
        wine_bridge_display_settings_poll(runtime);
    }
    return windowing_get_gamepad(runtime, index, gamepad);
}

static NTSTATUS xinput_get_state(void *arguments)
{
    XInputStateArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->connected = FALSE;
    WindowingGamepad gamepad;
    RuntimeStatus status = read_gamepad(request->index, &gamepad);
    if (status == RUNTIME_STATUS_OK && gamepad.connected) {
        request->connected = TRUE;
        request->state = (XINPUT_STATE){
            .dwPacketNumber = gamepad.packet,
            .Gamepad = { gamepad.buttons, gamepad.left_trigger, gamepad.right_trigger,
                         gamepad.left_x, gamepad.left_y, gamepad.right_x, gamepad.right_y }
        };
    }
    return (NTSTATUS)wine_bridge_runtime_to_ntstatus(status);
}

static NTSTATUS xinput_set_state(void *arguments)
{
    XInputVibrationArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    WindowingGamepad gamepad;
    RuntimeStatus status = read_gamepad(request->index, &gamepad);
    request->connected = status == RUNTIME_STATUS_OK && gamepad.connected;
    return (NTSTATUS)wine_bridge_runtime_to_ntstatus(status);
}

const unixlib_entry_t wine_nx_xinput_unix_funcs[] = { xinput_get_state, xinput_set_state };
const unixlib_entry_t wine_nx_xinput_wow64_unix_funcs[] = { xinput_get_state, xinput_set_state };
const unsigned int wine_nx_xinput_unix_count = ENTRY_COUNT(wine_nx_xinput_unix_funcs);
const unsigned int wine_nx_xinput_wow64_unix_count = ENTRY_COUNT(wine_nx_xinput_wow64_unix_funcs);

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
    winsock_get_hostname, unix_not_implemented
};

const unixlib_entry_t wine_nx_ws2_32_wow64_unix_funcs[5] = {
    unix_not_implemented, winsock_get_host_by_address32, winsock_get_host_by_name32,
    winsock_get_hostname32, unix_not_implemented
};
const unsigned int wine_nx_ws2_32_wow64_unix_count = ENTRY_COUNT(wine_nx_ws2_32_wow64_unix_funcs);

enum {
    AUDIO_RENDER_FLOW = 0,
    AUDIO_SHARED_MODE = 0,
    AUDIO_REFERENCE_UNITS_PER_SECOND = 10000000,
    AUDIO_MIN_BUFFER_PERIODS = 2 * AUDIO_OUTPUT_PERIOD_COUNT,
    AUDIO_MIX_CHANNELS = 2,
    AUDIO_MIX_BITS = 32,
    AUDIO_BUFFER_SILENT = 2,
    AUDIO_EVENT_CALLBACK = 0x00040000,
    AUDIO_RATE_ADJUST = 0x00100000,
    AUDIO_DRIVER_UNAVAILABLE = 0,
    AUDIO_DRIVER_PREFERRED = 3,
    AUDIO_SLOT_COUNT = 37
};

#define AUDIO_CLIENT_ERROR(code) ((HRESULT)(UINT32_C(0x88890000) | (code)))
#define AUDIO_WRONG_ENDPOINT AUDIO_CLIENT_ERROR(0x03)
#define AUDIO_DEVICE_INVALIDATED AUDIO_CLIENT_ERROR(0x04)
#define AUDIO_NOT_STOPPED AUDIO_CLIENT_ERROR(0x05)
#define AUDIO_BUFFER_TOO_LARGE AUDIO_CLIENT_ERROR(0x06)
#define AUDIO_OUT_OF_ORDER AUDIO_CLIENT_ERROR(0x07)
#define AUDIO_UNSUPPORTED_FORMAT AUDIO_CLIENT_ERROR(0x08)
#define AUDIO_INVALID_SIZE AUDIO_CLIENT_ERROR(0x09)
#define AUDIO_BUFFER_PENDING AUDIO_CLIENT_ERROR(0x0b)
#define AUDIO_EXCLUSIVE_NOT_ALLOWED AUDIO_CLIENT_ERROR(0x0e)
#define AUDIO_EVENT_NOT_EXPECTED AUDIO_CLIENT_ERROR(0x11)
#define AUDIO_EVENT_NOT_SET AUDIO_CLIENT_ERROR(0x14)

typedef uint64_t WineAudioStream;

typedef struct WineAudioBuffer {
    MemoryView view;
    GuestProcess *owner;
    AudioStreamHandle stream;
    uint32_t flags;
    uint32_t reserved_frames;
    BYTE samples[];
} WineAudioBuffer;

typedef struct AudioEndpoint {
    uint32_t name, device;
} AudioEndpoint;

typedef struct AudioEndpointArguments {
    uint32_t flow;
    AudioEndpoint *endpoints;
    uint32_t size;
    HRESULT result;
    uint32_t count, default_index;
} AudioEndpointArguments;

typedef struct AudioEndpointArguments32 {
    uint32_t flow, endpoints, size;
    HRESULT result;
    uint32_t count, default_index;
} AudioEndpointArguments32;

typedef struct AudioCreateArguments {
    const WCHAR *name;
    const char *device;
    uint32_t flow, share, flags;
    int64_t duration, period;
    const WAVEFORMATEX *format;
    HRESULT result;
    uint32_t *channels;
    WineAudioStream *stream;
} AudioCreateArguments;

typedef struct AudioCreateArguments32 {
    uint32_t name, device, flow, share, flags;
    int64_t duration, period;
    uint32_t format;
    HRESULT result;
    uint32_t channels, stream;
} AudioCreateArguments32;

typedef struct AudioStreamArguments {
    WineAudioStream stream;
    HRESULT result;
} AudioStreamArguments;

typedef struct AudioRenderArguments {
    WineAudioStream stream;
    uint32_t frames;
    HRESULT result;
    BYTE **data;
} AudioRenderArguments;

typedef struct AudioRenderArguments32 {
    WineAudioStream stream;
    uint32_t frames;
    HRESULT result;
    uint32_t data;
} AudioRenderArguments32;

typedef struct AudioReleaseRenderArguments {
    WineAudioStream stream;
    uint32_t frames, flags;
    HRESULT result;
} AudioReleaseRenderArguments;

typedef struct AudioCaptureArguments {
    WineAudioStream stream;
    HRESULT result;
    BYTE **data;
    uint32_t *frames, *flags;
    uint64_t *device_position, *counter;
} AudioCaptureArguments;

typedef struct AudioCaptureArguments32 {
    WineAudioStream stream;
    HRESULT result;
    uint32_t data, frames, flags, device_position, counter;
} AudioCaptureArguments32;

typedef struct AudioReleaseCaptureArguments {
    WineAudioStream stream;
    uint32_t frames;
    HRESULT result;
} AudioReleaseCaptureArguments;

typedef struct AudioFormatArguments {
    const char *device;
    uint32_t flow, share;
    const WAVEFORMATEX *format;
    HRESULT result;
} AudioFormatArguments;

typedef struct AudioFormatArguments32 {
    uint32_t device, flow, share, format;
    HRESULT result;
} AudioFormatArguments32;

typedef struct AudioMixFormatArguments {
    const char *device;
    uint32_t flow;
    WAVEFORMATEXTENSIBLE *format;
    HRESULT result;
} AudioMixFormatArguments;

typedef struct AudioMixFormatArguments32 {
    uint32_t device, flow, format;
    HRESULT result;
} AudioMixFormatArguments32;

typedef struct AudioPeriodArguments {
    const char *device;
    uint32_t flow;
    HRESULT result;
    int64_t *default_period, *minimum_period;
} AudioPeriodArguments;

typedef struct AudioPeriodArguments32 {
    uint32_t device, flow;
    HRESULT result;
    uint32_t default_period, minimum_period;
} AudioPeriodArguments32;

typedef struct AudioQueryArguments {
    WineAudioStream stream;
    HRESULT result;
    void *value;
} AudioQueryArguments;

typedef struct AudioQueryArguments32 {
    WineAudioStream stream;
    HRESULT result;
    uint32_t value;
} AudioQueryArguments32;

typedef struct AudioPositionArguments {
    WineAudioStream stream;
    BOOL device;
    HRESULT result;
    uint64_t *position, *counter;
} AudioPositionArguments;

typedef struct AudioPositionArguments32 {
    WineAudioStream stream;
    BOOL device;
    HRESULT result;
    uint32_t position, counter;
} AudioPositionArguments32;

typedef struct AudioEventArguments {
    WineAudioStream stream;
    HANDLE event;
    HRESULT result;
} AudioEventArguments;

typedef struct AudioEventArguments32 {
    WineAudioStream stream;
    uint32_t event;
    HRESULT result;
} AudioEventArguments32;

typedef struct AudioTestConnectArguments {
    const WCHAR *name;
    uint32_t priority;
} AudioTestConnectArguments;

typedef struct AudioTestConnectArguments32 {
    uint32_t name, priority;
} AudioTestConnectArguments32;

typedef struct AudioPropertyArguments {
    const char *device;
    uint32_t flow;
    const GUID *guid;
    const void *property;
    HRESULT result;
    void *value, *buffer;
    uint32_t *size;
} AudioPropertyArguments;

typedef struct AudioPropertyArguments32 {
    uint32_t device, flow, guid, property;
    HRESULT result;
    uint32_t value, buffer, size;
} AudioPropertyArguments32;

_Static_assert(sizeof(WAVEFORMATEX) == 18 && sizeof(WAVEFORMATEXTENSIBLE) == 40, "Wine wave format layout");
_Static_assert(offsetof(AudioCreateArguments, channels) == 64 && sizeof(AudioCreateArguments) == 80 &&
               offsetof(AudioCreateArguments32, duration) == 24 && sizeof(AudioCreateArguments32) == 56,
               "Pinned Wine stream creation layouts");
_Static_assert(offsetof(AudioRenderArguments, data) == 16 && offsetof(AudioRenderArguments32, data) == 16 &&
               offsetof(AudioCaptureArguments, data) == 16 && offsetof(AudioCaptureArguments32, data) == 12 &&
               offsetof(AudioQueryArguments, value) == 16 && offsetof(AudioQueryArguments32, value) == 12 &&
               offsetof(AudioEventArguments, result) == 16 && offsetof(AudioEventArguments32, result) == 12,
               "Pinned Wine audio pointer and result offsets");

static const GUID pcm_subformat = {1, 0, 0x10, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
static const GUID float_subformat = {3, 0, 0x10, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};

static HRESULT audio_client_status(RuntimeStatus status)
{
    switch (status) {
    case RUNTIME_STATUS_OK: return S_OK;
    case RUNTIME_STATUS_INVALID_ARGUMENT: return E_INVALIDARG;
    case RUNTIME_STATUS_OUT_OF_MEMORY: return E_OUTOFMEMORY;
    case RUNTIME_STATUS_LIMIT_REACHED: return AUDIO_BUFFER_TOO_LARGE;
    case RUNTIME_STATUS_BUSY:
    case RUNTIME_STATUS_ALREADY_EXISTS: return AUDIO_NOT_STOPPED;
    default: return AUDIO_DEVICE_INVALIDATED;
    }
}

static AudioSampleFormat audio_sample_format(unsigned int tag, unsigned int bits)
{
    if (tag == WAVE_FORMAT_IEEE_FLOAT)
        return bits == AUDIO_MIX_BITS ? AUDIO_SAMPLE_F32 : 0;
    if (tag != WAVE_FORMAT_PCM)
        return 0;
    switch (bits) {
    case 8: return AUDIO_SAMPLE_U8;
    case 16: return AUDIO_SAMPLE_S16;
    case 24: return AUDIO_SAMPLE_S24;
    case 32: return AUDIO_SAMPLE_S32;
    default: return 0;
    }
}

static bool decode_audio_format(const WAVEFORMATEX *wave, AudioFormat *format)
{
    if (!wave || !wave->nChannels || wave->nChannels > AUDIO_MAX_CHANNELS ||
        !wave->nSamplesPerSec || wave->nSamplesPerSec > AUDIO_MAX_SAMPLE_RATE)
        return false;
    unsigned int tag = wave->wFormatTag;
    uint32_t mask = 0;
    if (tag == WAVE_FORMAT_EXTENSIBLE) {
        if (wave->cbSize < sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))
            return false;
        const WAVEFORMATEXTENSIBLE *extended = (const void *)wave;
        if (!memcmp(&extended->SubFormat, &pcm_subformat, sizeof(GUID)))
            tag = WAVE_FORMAT_PCM;
        else if (!memcmp(&extended->SubFormat, &float_subformat, sizeof(GUID)))
            tag = WAVE_FORMAT_IEEE_FLOAT;
        mask = extended->dwChannelMask;
    }
    AudioSampleFormat sample_format = audio_sample_format(tag, wave->wBitsPerSample);
    if (!sample_format || wave->nBlockAlign != wave->nChannels * (wave->wBitsPerSample / CHAR_BIT) ||
        wave->nAvgBytesPerSec != wave->nSamplesPerSec * wave->nBlockAlign)
        return false;
    *format = (AudioFormat){wave->nSamplesPerSec, wave->nChannels, sample_format, mask};
    return audio_validate_format(format) == RUNTIME_STATUS_OK;
}

static NTSTATUS audio_endpoints(void *arguments)
{
    AudioEndpointArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    static const WCHAR name[] = {'N','i','n','t','e','n','d','o',' ','S','w','i','t','c','h',0};
    static const char device[] = "audout";
    const uint32_t required = sizeof(AudioEndpoint) + sizeof(name) + sizeof(device);
    request->default_index = 0;
    request->count = request->flow == AUDIO_RENDER_FLOW;
    if (!request->count) {
        request->size = 0;
        request->result = S_OK;
        return STATUS_SUCCESS;
    }
    if (!request->endpoints || request->size < required) {
        request->result = HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    } else {
        *request->endpoints = (AudioEndpoint){sizeof(AudioEndpoint), sizeof(AudioEndpoint) + sizeof(name)};
        BYTE *output = (void *)request->endpoints;
        memcpy(output + request->endpoints->name, name, sizeof(name));
        memcpy(output + request->endpoints->device, device, sizeof(device));
        request->result = S_OK;
    }
    request->size = required;
    return STATUS_SUCCESS;
}

static NTSTATUS audio_endpoints32(void *arguments)
{
    AudioEndpointArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    AudioEndpointArguments native = {.flow = request->flow, .endpoints = GUEST_POINTER(request->endpoints),
                                     .size = request->size};
    NTSTATUS status = audio_endpoints(&native);
    request->size = native.size;
    request->result = native.result;
    request->count = native.count;
    request->default_index = native.default_index;
    return status;
}

static HRESULT audio_open_stream(AudioCreateArguments *request)
{
    if (!request->channels || !request->stream)
        return E_INVALIDARG;
    *request->stream = 0;
    AudioFormat format;
    if (request->flow != AUDIO_RENDER_FLOW || !decode_audio_format(request->format, &format))
        return AUDIO_UNSUPPORTED_FORMAT;
    if (request->share != AUDIO_SHARED_MODE)
        return AUDIO_EXCLUSIVE_NOT_ALLOWED;
    if (request->flags & AUDIO_RATE_ADJUST || request->duration < 0 ||
        request->duration > AUDIO_MAX_BUFFER_SECONDS * AUDIO_REFERENCE_UNITS_PER_SECOND)
        return E_INVALIDARG;

    RuntimeContext *runtime = wine_bridge_active_runtime();
    GuestProcess *owner = wine_bridge_current_process();
    if (!runtime)
        return AUDIO_DEVICE_INVALIDATED;
    uint64_t frames = ((uint64_t)request->duration * format.sample_rate + AUDIO_REFERENCE_UNITS_PER_SECOND - 1) /
                      AUDIO_REFERENCE_UNITS_PER_SECOND;
    uint32_t minimum = (AUDIO_MIN_BUFFER_PERIODS * AUDIO_OUTPUT_PERIOD_FRAMES * format.sample_rate +
                        AUDIO_OUTPUT_RATE - 1) / AUDIO_OUTPUT_RATE;
    if (frames < minimum)
        frames = minimum;
    AudioStreamConfig config = {.format = format, .source_capacity_frames = (uint32_t)frames};
    MemoryAllocationRequest allocation = {
        .placement = {.flags = MEMORY_PLACEMENT_WOW64, .address_limit = MEMORY_WIDE_BASE},
        .size = sizeof(WineAudioBuffer) + frames * request->format->nBlockAlign,
        .protection = MEMORY_PROTECTION_READ | MEMORY_PROTECTION_WRITE
    };
    AudioStreamHandle stream;
    RuntimeStatus status = audio_stream_open(runtime, owner, &config, &stream);
    if (status != RUNTIME_STATUS_OK)
        return audio_client_status(status);
    MemoryView view;
    status = wine_bridge_mmap(runtime, owner, &allocation, &view);
    if (status != RUNTIME_STATUS_OK) {
        RuntimeStatus close_status = audio_stream_close(runtime, stream);
        return audio_client_status(close_status == RUNTIME_STATUS_OK ? status : close_status);
    }
    WineAudioBuffer *buffer = GUEST_POINTER(view.address);
    *buffer = (WineAudioBuffer){.view = view, .owner = owner, .stream = stream, .flags = request->flags};
    *request->stream = view.address;
    *request->channels = format.channels;
    return S_OK;
}

static NTSTATUS audio_create(void *arguments)
{
    AudioCreateArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_open_stream(request);
    return STATUS_SUCCESS;
}

static NTSTATUS audio_create32(void *arguments)
{
    AudioCreateArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    AudioCreateArguments native = {
        .flow = request->flow, .share = request->share, .flags = request->flags,
        .duration = request->duration, .format = GUEST_POINTER(request->format),
        .channels = GUEST_POINTER(request->channels), .stream = GUEST_POINTER(request->stream)
    };
    request->result = audio_open_stream(&native);
    return STATUS_SUCCESS;
}

static WineAudioBuffer *audio_buffer(WineAudioStream stream)
{
    WineAudioBuffer *buffer = GUEST_POINTER(stream);
    return buffer && buffer->owner == wine_bridge_current_process() ? buffer : NULL;
}

static RuntimeStatus audio_refresh_state(RuntimeContext *runtime, const WineAudioBuffer *buffer,
                                         AudioStreamState *state)
{
    RuntimeStatus status = audio_pump(runtime);
    if (status == RUNTIME_STATUS_OK)
        status = audio_stream_get_state(runtime, buffer->stream, state);
    return status;
}

static NTSTATUS audio_release(void *arguments)
{
    AudioStreamArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    WineAudioBuffer *buffer = audio_buffer(request->stream);
    request->result = AUDIO_DEVICE_INVALIDATED;
    if (runtime && buffer) {
        RuntimeStatus close_status = buffer->stream ? audio_stream_close(runtime, buffer->stream) : RUNTIME_STATUS_OK;
        buffer->stream = AUDIO_STREAM_INVALID;
        RuntimeStatus unmap_status = wine_bridge_munmap(runtime, buffer->owner, buffer->view);
        request->result = audio_client_status(unmap_status == RUNTIME_STATUS_OK ? close_status : unmap_status);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS audio_start(void *arguments)
{
    AudioStreamArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    WineAudioBuffer *buffer = audio_buffer(request->stream);
    RuntimeContext *runtime = wine_bridge_active_runtime();
    request->result = AUDIO_DEVICE_INVALIDATED;
    if (runtime && buffer) {
        if (buffer->flags & AUDIO_EVENT_CALLBACK)
            request->result = AUDIO_EVENT_NOT_SET;
        else {
            RuntimeStatus status = audio_stream_start(runtime, buffer->stream);
            if (status == RUNTIME_STATUS_OK) {
                status = audio_pump(runtime);
                if (status != RUNTIME_STATUS_OK) {
                    RuntimeStatus stop_status = audio_stream_stop(runtime, buffer->stream);
                    if (stop_status != RUNTIME_STATUS_OK)
                        status = stop_status;
                }
            }
            request->result = audio_client_status(status);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS audio_stop(void *arguments)
{
    AudioStreamArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    WineAudioBuffer *buffer = audio_buffer(request->stream);
    RuntimeContext *runtime = wine_bridge_active_runtime();
    request->result = AUDIO_DEVICE_INVALIDATED;
    if (runtime && buffer) {
        AudioStreamState state;
        RuntimeStatus status = audio_stream_get_state(runtime, buffer->stream, &state);
        if (status == RUNTIME_STATUS_OK && state.running)
            status = audio_stream_stop(runtime, buffer->stream);
        request->result = status == RUNTIME_STATUS_OK && !state.running ? S_FALSE : audio_client_status(status);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS audio_reset(void *arguments)
{
    AudioStreamArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    WineAudioBuffer *buffer = audio_buffer(request->stream);
    RuntimeContext *runtime = wine_bridge_active_runtime();
    request->result = AUDIO_DEVICE_INVALIDATED;
    if (runtime && buffer)
        request->result = buffer->reserved_frames ? AUDIO_BUFFER_PENDING :
                          audio_client_status(audio_stream_reset(runtime, buffer->stream));
    return STATUS_SUCCESS;
}

static HRESULT audio_reserve_samples(WineAudioStream stream, uint32_t frames, BYTE **samples)
{
    if (!samples)
        return E_INVALIDARG;
    *samples = NULL;
    WineAudioBuffer *buffer = audio_buffer(stream);
    RuntimeContext *runtime = wine_bridge_active_runtime();
    if (!runtime || !buffer)
        return AUDIO_DEVICE_INVALIDATED;
    if (buffer->reserved_frames)
        return AUDIO_OUT_OF_ORDER;
    AudioStreamState state;
    RuntimeStatus status = audio_refresh_state(runtime, buffer, &state);
    if (status != RUNTIME_STATUS_OK)
        return audio_client_status(status);
    if (frames > state.source_available_frames)
        return AUDIO_BUFFER_TOO_LARGE;
    buffer->reserved_frames = frames;
    *samples = frames ? buffer->samples : NULL;
    return S_OK;
}

static NTSTATUS audio_get_render_buffer(void *arguments)
{
    AudioRenderArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_reserve_samples(request->stream, request->frames, request->data);
    return STATUS_SUCCESS;
}

static NTSTATUS audio_get_render_buffer32(void *arguments)
{
    AudioRenderArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    BYTE *data = NULL;
    uint32_t *output = GUEST_POINTER(request->data);
    request->result = output ? audio_reserve_samples(request->stream, request->frames, &data) : E_INVALIDARG;
    if (output)
        *output = (uint32_t)(uintptr_t)data;
    return STATUS_SUCCESS;
}

static HRESULT audio_submit_samples(const AudioReleaseRenderArguments *request)
{
    WineAudioBuffer *buffer = audio_buffer(request->stream);
    RuntimeContext *runtime = wine_bridge_active_runtime();
    if (!runtime || !buffer)
        return AUDIO_DEVICE_INVALIDATED;
    if (request->flags & ~AUDIO_BUFFER_SILENT)
        return E_INVALIDARG;
    if (request->frames && !buffer->reserved_frames)
        return AUDIO_OUT_OF_ORDER;
    if (request->frames > buffer->reserved_frames)
        return AUDIO_INVALID_SIZE;
    if (request->frames) {
        const BYTE *samples = request->flags & AUDIO_BUFFER_SILENT ? NULL : buffer->samples;
        RuntimeStatus status = audio_stream_write(runtime, buffer->stream, samples, request->frames);
        if (status != RUNTIME_STATUS_OK)
            return audio_client_status(status);
    }
    buffer->reserved_frames = 0;
    return audio_client_status(audio_pump(runtime));
}

static NTSTATUS audio_release_render_buffer(void *arguments)
{
    AudioReleaseRenderArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_submit_samples(request);
    return STATUS_SUCCESS;
}

static NTSTATUS audio_get_capture_buffer(void *arguments)
{
    AudioCaptureArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = AUDIO_WRONG_ENDPOINT;
    return STATUS_SUCCESS;
}

static NTSTATUS audio_get_capture_buffer32(void *arguments)
{
    AudioCaptureArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = AUDIO_WRONG_ENDPOINT;
    if (request->data)
        *(uint32_t *)GUEST_POINTER(request->data) = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS audio_release_capture_buffer(void *arguments)
{
    AudioReleaseCaptureArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = AUDIO_WRONG_ENDPOINT;
    return STATUS_SUCCESS;
}

static HRESULT audio_client_format(uint32_t flow, uint32_t share, const WAVEFORMATEX *wave)
{
    AudioFormat format;
    if (share != AUDIO_SHARED_MODE)
        return AUDIO_EXCLUSIVE_NOT_ALLOWED;
    return flow == AUDIO_RENDER_FLOW && decode_audio_format(wave, &format) ? S_OK : AUDIO_UNSUPPORTED_FORMAT;
}

static NTSTATUS audio_is_format_supported(void *arguments)
{
    AudioFormatArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_client_format(request->flow, request->share, request->format);
    return STATUS_SUCCESS;
}

static NTSTATUS audio_is_format_supported32(void *arguments)
{
    AudioFormatArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_client_format(request->flow, request->share, GUEST_POINTER(request->format));
    return STATUS_SUCCESS;
}

static HRESULT audio_mix_format(uint32_t flow, WAVEFORMATEXTENSIBLE *format)
{
    if (!format)
        return E_INVALIDARG;
    enum { MIX_FRAME_BYTES = AUDIO_MIX_CHANNELS * AUDIO_MIX_BITS / CHAR_BIT };
    *format = (WAVEFORMATEXTENSIBLE){
        .Format = {
            .wFormatTag = WAVE_FORMAT_EXTENSIBLE,
            .nChannels = AUDIO_MIX_CHANNELS,
            .nSamplesPerSec = AUDIO_OUTPUT_RATE,
            .nAvgBytesPerSec = AUDIO_OUTPUT_RATE * MIX_FRAME_BYTES,
            .nBlockAlign = MIX_FRAME_BYTES,
            .wBitsPerSample = AUDIO_MIX_BITS,
            .cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)
        },
        .Samples.wValidBitsPerSample = AUDIO_MIX_BITS,
        .dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT,
        .SubFormat = float_subformat
    };
    return flow == AUDIO_RENDER_FLOW ? S_OK : AUDIO_UNSUPPORTED_FORMAT;
}

static NTSTATUS audio_get_mix_format(void *arguments)
{
    AudioMixFormatArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_mix_format(request->flow, request->format);
    return STATUS_SUCCESS;
}

static NTSTATUS audio_get_mix_format32(void *arguments)
{
    AudioMixFormatArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_mix_format(request->flow, GUEST_POINTER(request->format));
    return STATUS_SUCCESS;
}

static int64_t audio_period(void)
{
    return (int64_t)AUDIO_OUTPUT_PERIOD_FRAMES * AUDIO_REFERENCE_UNITS_PER_SECOND / AUDIO_OUTPUT_RATE;
}

static HRESULT audio_device_period(int64_t *default_period, int64_t *minimum_period)
{
    if (default_period)
        *default_period = audio_period();
    if (minimum_period)
        *minimum_period = audio_period();
    return S_OK;
}

static NTSTATUS audio_get_device_period(void *arguments)
{
    AudioPeriodArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_device_period(request->default_period, request->minimum_period);
    return STATUS_SUCCESS;
}

static NTSTATUS audio_get_device_period32(void *arguments)
{
    AudioPeriodArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_device_period(GUEST_POINTER(request->default_period), GUEST_POINTER(request->minimum_period));
    return STATUS_SUCCESS;
}

typedef enum AudioQuery {
    AUDIO_QUERY_BUFFER_SIZE,
    AUDIO_QUERY_LATENCY,
    AUDIO_QUERY_PADDING,
    AUDIO_QUERY_PACKET_SIZE,
    AUDIO_QUERY_FREQUENCY
} AudioQuery;

static HRESULT audio_query_value(WineAudioStream stream, void *value, AudioQuery query)
{
    if (!value)
        return E_INVALIDARG;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    const WineAudioBuffer *buffer = audio_buffer(stream);
    if (!runtime || !buffer)
        return AUDIO_DEVICE_INVALIDATED;
    AudioStreamState state;
    RuntimeStatus status = audio_refresh_state(runtime, buffer, &state);
    if (status != RUNTIME_STATUS_OK)
        return audio_client_status(status);
    switch (query) {
    case AUDIO_QUERY_BUFFER_SIZE:
        *(uint32_t *)value = state.source_capacity_frames;
        break;
    case AUDIO_QUERY_LATENCY:
        *(int64_t *)value = AUDIO_OUTPUT_PERIOD_COUNT * audio_period();
        break;
    case AUDIO_QUERY_PADDING:
        *(uint32_t *)value = state.source_pending_frames;
        break;
    case AUDIO_QUERY_PACKET_SIZE:
        *(uint32_t *)value = 0;
        break;
    case AUDIO_QUERY_FREQUENCY:
        *(uint64_t *)value = AUDIO_OUTPUT_RATE * sizeof(AudioOutputFrame);
        break;
    }
    return S_OK;
}

#define AUDIO_QUERY_ENTRY(name, query) \
    static NTSTATUS name(void *arguments) \
    { \
        AudioQueryArguments *request = arguments; \
        if (!request) \
            return STATUS_INVALID_PARAMETER; \
        request->result = audio_query_value(request->stream, request->value, query); \
        return STATUS_SUCCESS; \
    } \
    static NTSTATUS name##32(void *arguments) \
    { \
        AudioQueryArguments32 *request = arguments; \
        if (!request) \
            return STATUS_INVALID_PARAMETER; \
        request->result = audio_query_value(request->stream, GUEST_POINTER(request->value), query); \
        return STATUS_SUCCESS; \
    }

AUDIO_QUERY_ENTRY(audio_get_buffer_size, AUDIO_QUERY_BUFFER_SIZE)
AUDIO_QUERY_ENTRY(audio_get_latency, AUDIO_QUERY_LATENCY)
AUDIO_QUERY_ENTRY(audio_get_padding, AUDIO_QUERY_PADDING)
AUDIO_QUERY_ENTRY(audio_get_packet_size, AUDIO_QUERY_PACKET_SIZE)
AUDIO_QUERY_ENTRY(audio_get_frequency, AUDIO_QUERY_FREQUENCY)

#undef AUDIO_QUERY_ENTRY

static HRESULT audio_position(WineAudioStream stream, BOOL device, uint64_t *position, uint64_t *counter)
{
    if (device)
        return E_NOTIMPL;
    if (!position)
        return E_INVALIDARG;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    const WineAudioBuffer *buffer = audio_buffer(stream);
    if (!runtime || !buffer)
        return AUDIO_DEVICE_INVALIDATED;
    AudioStreamState state;
    RuntimeStatus status = audio_refresh_state(runtime, buffer, &state);
    if (status != RUNTIME_STATUS_OK)
        return audio_client_status(status);
    if (counter) {
        LARGE_INTEGER now;
        if (NtQueryPerformanceCounter(&now, NULL) != STATUS_SUCCESS)
            return E_FAIL;
        *counter = now.QuadPart;
    }
    *position = state.output_played_frames * sizeof(AudioOutputFrame);
    return S_OK;
}

static NTSTATUS audio_get_position(void *arguments)
{
    AudioPositionArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_position(request->stream, request->device, request->position, request->counter);
    return STATUS_SUCCESS;
}

static NTSTATUS audio_get_position32(void *arguments)
{
    AudioPositionArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_position(request->stream, request->device, GUEST_POINTER(request->position),
                                     GUEST_POINTER(request->counter));
    return STATUS_SUCCESS;
}

static HRESULT audio_event_unavailable(WineAudioStream stream)
{
    const WineAudioBuffer *buffer = audio_buffer(stream);
    if (!buffer)
        return AUDIO_DEVICE_INVALIDATED;
    return buffer->flags & AUDIO_EVENT_CALLBACK ? E_NOTIMPL : AUDIO_EVENT_NOT_EXPECTED;
}

static NTSTATUS audio_set_event(void *arguments)
{
    AudioEventArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_event_unavailable(request->stream);
    return STATUS_SUCCESS;
}

static NTSTATUS audio_set_event32(void *arguments)
{
    AudioEventArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = audio_event_unavailable(request->stream);
    return STATUS_SUCCESS;
}

static uint32_t audio_priority(void)
{
    return wine_bridge_active_runtime() ? AUDIO_DRIVER_PREFERRED : AUDIO_DRIVER_UNAVAILABLE;
}

static NTSTATUS audio_test_connect(void *arguments)
{
    AudioTestConnectArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->priority = audio_priority();
    return STATUS_SUCCESS;
}

static NTSTATUS audio_test_connect32(void *arguments)
{
    AudioTestConnectArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->priority = audio_priority();
    return STATUS_SUCCESS;
}

static NTSTATUS audio_is_started(void *arguments)
{
    AudioStreamArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    RuntimeContext *runtime = wine_bridge_active_runtime();
    const WineAudioBuffer *buffer = audio_buffer(request->stream);
    request->result = AUDIO_DEVICE_INVALIDATED;
    if (runtime && buffer) {
        AudioStreamState state;
        RuntimeStatus status = audio_stream_get_state(runtime, buffer->stream, &state);
        request->result = status == RUNTIME_STATUS_OK && !state.running ? S_FALSE : audio_client_status(status);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS audio_get_property(void *arguments)
{
    AudioPropertyArguments *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = E_NOTIMPL;
    return STATUS_SUCCESS;
}

static NTSTATUS audio_get_property32(void *arguments)
{
    AudioPropertyArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    request->result = E_NOTIMPL;
    return STATUS_SUCCESS;
}

typedef struct MidiMessageArguments {
    UINT device, message;
    UINT_PTR user, parameter_one, parameter_two;
    UINT *error;
    BOOL *notify;
} MidiMessageArguments;

typedef struct MidiMessageArguments32 {
    uint32_t device, message, user, parameter_one, parameter_two, error, notify;
} MidiMessageArguments32;

typedef struct AuxMessageArguments {
    UINT device, message;
    UINT_PTR user, parameter_one, parameter_two;
    UINT *error;
} AuxMessageArguments;

typedef struct AuxMessageArguments32 {
    uint32_t device, message, user, parameter_one, parameter_two, error;
} AuxMessageArguments32;

typedef struct MidiWaitArguments {
    BOOL *quit, *notify;
} MidiWaitArguments;

typedef struct MidiWaitArguments32 {
    uint32_t quit, notify;
} MidiWaitArguments32;

static NTSTATUS midi_get_driver(void *arguments)
{
    if (!arguments)
        return STATUS_INVALID_PARAMETER;
    *(WCHAR *)arguments = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS midi_initialize(UINT *error)
{
    if (!error)
        return STATUS_INVALID_PARAMETER;
    *error = MMSYSERR_NOERROR;
    return STATUS_SUCCESS;
}

static NTSTATUS midi_init(void *arguments)
{
    return arguments ? midi_initialize(*(UINT **)arguments) : STATUS_INVALID_PARAMETER;
}

static NTSTATUS midi_init32(void *arguments)
{
    return arguments ? midi_initialize(GUEST_POINTER(*(const uint32_t *)arguments)) : STATUS_INVALID_PARAMETER;
}

static NTSTATUS midi_message(UINT message, UINT supported_message, UINT *error, BOOL *notify)
{
    if (!error)
        return STATUS_INVALID_PARAMETER;
    *error = message == supported_message ? MMSYSERR_NOERROR : MMSYSERR_BADDEVICEID;
    if (notify)
        *notify = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS midi_out_message(void *arguments)
{
    const MidiMessageArguments *request = arguments;
    return request ? midi_message(request->message, MODM_GETNUMDEVS, request->error, request->notify) :
                     STATUS_INVALID_PARAMETER;
}

static NTSTATUS midi_in_message(void *arguments)
{
    const MidiMessageArguments *request = arguments;
    return request ? midi_message(request->message, MIDM_GETNUMDEVS, request->error, request->notify) :
                     STATUS_INVALID_PARAMETER;
}

static NTSTATUS midi_message32(void *arguments)
{
    const MidiMessageArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    const UINT supported_message = request->message == MIDM_GETNUMDEVS ? MIDM_GETNUMDEVS : MODM_GETNUMDEVS;
    return midi_message(request->message, supported_message,
                        GUEST_POINTER(request->error), GUEST_POINTER(request->notify));
}

static NTSTATUS midi_end_wait(BOOL *quit, BOOL *notify)
{
    if (!quit)
        return STATUS_INVALID_PARAMETER;
    *quit = TRUE;
    if (notify)
        *notify = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS midi_wait(void *arguments)
{
    const MidiWaitArguments *request = arguments;
    return request ? midi_end_wait(request->quit, request->notify) : STATUS_INVALID_PARAMETER;
}

static NTSTATUS midi_wait32(void *arguments)
{
    const MidiWaitArguments32 *request = arguments;
    return request ? midi_end_wait(GUEST_POINTER(request->quit), GUEST_POINTER(request->notify)) :
                     STATUS_INVALID_PARAMETER;
}

static NTSTATUS aux_message_result(UINT message, UINT *error)
{
    if (!error)
        return STATUS_INVALID_PARAMETER;
    *error = message == AUXDM_GETNUMDEVS || message == DRVM_INIT || message == DRVM_EXIT ?
             MMSYSERR_NOERROR : MMSYSERR_BADDEVICEID;
    return STATUS_SUCCESS;
}

static NTSTATUS aux_message(void *arguments)
{
    const AuxMessageArguments *request = arguments;
    return request ? aux_message_result(request->message, request->error) : STATUS_INVALID_PARAMETER;
}

static NTSTATUS aux_message32(void *arguments)
{
    const AuxMessageArguments32 *request = arguments;
    return request ? aux_message_result(request->message, GUEST_POINTER(request->error)) : STATUS_INVALID_PARAMETER;
}

const unixlib_entry_t wine_nx_audio_unix_funcs[] = {
    unix_success, unix_not_implemented, unix_success, unix_success, audio_endpoints,
    audio_create, audio_release, audio_start, audio_stop, audio_reset,
    audio_get_render_buffer, audio_release_render_buffer, audio_get_capture_buffer, audio_release_capture_buffer,
    audio_is_format_supported, unix_not_implemented, audio_get_mix_format, audio_get_device_period,
    audio_get_buffer_size, audio_get_latency, audio_get_padding, audio_get_packet_size, audio_get_frequency,
    audio_get_position, unix_not_implemented, audio_set_event, unix_not_implemented,
    audio_test_connect, audio_is_started, audio_get_property,
    midi_get_driver, midi_init, unix_success, midi_out_message, midi_in_message, midi_wait, aux_message
};

const unixlib_entry_t wine_nx_audio_wow64_unix_funcs[] = {
    unix_success, unix_not_implemented, unix_success, unix_success, audio_endpoints32,
    audio_create32, audio_release, audio_start, audio_stop, audio_reset,
    audio_get_render_buffer32, audio_release_render_buffer, audio_get_capture_buffer32, audio_release_capture_buffer,
    audio_is_format_supported32, unix_not_implemented, audio_get_mix_format32, audio_get_device_period32,
    audio_get_buffer_size32, audio_get_latency32, audio_get_padding32, audio_get_packet_size32, audio_get_frequency32,
    audio_get_position32, unix_not_implemented, audio_set_event32, unix_not_implemented,
    audio_test_connect32, audio_is_started, audio_get_property32,
    midi_get_driver, midi_init32, unix_success, midi_message32, midi_message32, midi_wait32, aux_message32
};

_Static_assert(ENTRY_COUNT(wine_nx_audio_unix_funcs) == AUDIO_SLOT_COUNT &&
               ENTRY_COUNT(wine_nx_audio_wow64_unix_funcs) == AUDIO_SLOT_COUNT, "Pinned Wine audio slot count");
const unsigned int wine_nx_audio_unix_count = ENTRY_COUNT(wine_nx_audio_unix_funcs);
const unsigned int wine_nx_audio_wow64_unix_count = ENTRY_COUNT(wine_nx_audio_wow64_unix_funcs);

typedef struct WmaCreateArguments {
    uint64_t input, output, handle;
    uint32_t input_size, output_size;
} WmaCreateArguments;

_Static_assert(offsetof(WmaCreateArguments, handle) == 16 && sizeof(WmaCreateArguments) == 32,
               "Native and WoW64 WMA creation layout");

static NTSTATUS wma_create_unavailable(void *arguments)
{
    WmaCreateArguments *request = arguments;
    if (!request)
        return E_INVALIDARG;
    request->handle = 0;
    return MF_E_TOPO_CODEC_NOT_FOUND;
}

enum {
    MEDIA_SLOT_COUNT = 37,
    WINEDMO_SLOT_COUNT = 9,
    WMA_SLOT_COUNT = 6
};

static NTSTATUS media_create_unavailable(void *arguments)
{
    if (!arguments)
        return STATUS_INVALID_PARAMETER;
    *(uint64_t *)arguments = 0;
    return STATUS_NOT_IMPLEMENTED;
}

#define MEDIA_UNIX_ENTRIES \
    unix_success, \
    unix_not_supported, unix_not_supported, unix_not_supported, unix_not_supported, \
    unix_not_supported, unix_not_supported, unix_not_supported, unix_not_supported, \
    unix_not_supported, unix_not_supported, unix_not_supported, unix_not_supported, \
    unix_not_supported, unix_not_supported, unix_not_supported, unix_not_supported, \
    unix_not_supported, unix_not_supported, unix_not_supported, \
    media_create_unavailable, unix_not_implemented, unix_not_implemented, unix_not_implemented, \
    unix_not_implemented, unix_not_implemented, unix_not_implemented, unix_not_implemented, \
    unix_not_implemented, unix_success, \
    unix_not_supported, unix_not_supported, unix_not_supported, unix_not_supported, \
    unix_not_supported, unix_not_supported, unix_not_supported

const unixlib_entry_t wine_nx_media_unix_funcs[] = { MEDIA_UNIX_ENTRIES };
const unixlib_entry_t wine_nx_media_wow64_unix_funcs[] = { MEDIA_UNIX_ENTRIES };

#undef MEDIA_UNIX_ENTRIES

#define WINEDMO_UNIX_ENTRIES \
    unix_not_implemented, unix_not_implemented, unix_not_implemented, \
    unix_not_implemented, unix_not_implemented, unix_not_implemented, \
    unix_not_implemented, unix_not_implemented, unix_not_implemented

const unixlib_entry_t wine_nx_winedmo_unix_funcs[] = { WINEDMO_UNIX_ENTRIES };
const unixlib_entry_t wine_nx_winedmo_wow64_unix_funcs[] = { WINEDMO_UNIX_ENTRIES };

#undef WINEDMO_UNIX_ENTRIES

const unixlib_entry_t wine_nx_wma_unix_funcs[] = {
    wma_create_unavailable, unix_not_implemented, unix_not_implemented,
    unix_not_implemented, unix_not_implemented, unix_not_implemented
};

_Static_assert(ENTRY_COUNT(wine_nx_media_unix_funcs) == MEDIA_SLOT_COUNT &&
               ENTRY_COUNT(wine_nx_media_wow64_unix_funcs) == MEDIA_SLOT_COUNT, "Pinned WineGStreamer slots");
_Static_assert(ENTRY_COUNT(wine_nx_winedmo_unix_funcs) == WINEDMO_SLOT_COUNT &&
               ENTRY_COUNT(wine_nx_winedmo_wow64_unix_funcs) == WINEDMO_SLOT_COUNT, "Pinned WineDMO slots");
_Static_assert(ENTRY_COUNT(wine_nx_wma_unix_funcs) == WMA_SLOT_COUNT, "Pinned WMA slots");
const unsigned int wine_nx_media_unix_count = ENTRY_COUNT(wine_nx_media_unix_funcs);
const unsigned int wine_nx_winedmo_unix_count = ENTRY_COUNT(wine_nx_winedmo_unix_funcs);
const unsigned int wine_nx_wma_unix_count = ENTRY_COUNT(wine_nx_wma_unix_funcs);
