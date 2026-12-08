#include <poll.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>

#include "test_bridge_net_win_parity.h"
#include "protocol_internal.h"
#include "networking.h"
#include "windowing.h"

#define CHECK(value) do { if (!(value)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #value); abort(); } } while (0)

enum {
    AFD_CREATE = 0x00120320, AFD_INFO = 0x00120368, AFD_LINGER = 0x00120388, AFD_IP_HEADER = 0x001203dc,
    AFD_ERROR = 0x00120378, AFD_GET_V6ONLY = 0x0012045c, AFD_SET_V6ONLY = 0x00120460,
    NSI_ENUM = 0x00121000, NSI_GET = 0x00121004, NSI_PARAMETER = 0x00121008
};

static void ioctl_error(WineBridgeConnection *connection, uint32_t handle, uint32_t code, const void *input,
                        size_t size, void *output, size_t capacity, uint32_t status)
{
    uint32_t request[11] = {code, handle}, fixed[2];
    WineBridgeBytes data = {input, size};
    expect_raw(connection, WIRE_IOCTL, request, 11, &data, 1, fixed, 2, output, capacity, status, 0);
}

static uint32_t create_socket(WineBridgeConnection *connection, uint32_t family)
{
    uint32_t socket = raw_open_file(connection, "\\Device\\Afd\\Endpoint", 0, 0);
    uint32_t create[] = {family, NETWORK_SOCKET_STREAM, 6, 1};
    raw_afd_ioctl(connection, socket, AFD_CREATE, create, sizeof(create), NULL, 0, 0);
    return socket;
}

#ifdef CARAFE_TEST_SOCKET_CREATION
#define STATUS_DEVICE_NOT_READY UINT32_C(0xc00000a3)

static _Thread_local unsigned int socket_creations;

int __real_socket(int domain, int type, int protocol);

int __wrap_socket(int domain, int type, int protocol)
{
    ++socket_creations;
    return __real_socket(domain, type, protocol);
}

static void test_empty_nonblocking_accept(WineBridgeConnection *connection)
{
    enum { AFD_BIND = 0x12003, AFD_LISTEN = 0x1200b, AFD_FIONBIO = 0x120344, AFD_ACCEPT = 0x120324 };
    const uint8_t binding[sizeof(uint32_t) + NETWORK_IPV4_SOCKADDR_SIZE] = {
        0, 0, 0, 0, NETWORK_FAMILY_IPV4, 0, 0, 0, 127, 0, 0, 1
    };
    const uint32_t backlog[] = {0, 1, 0};
    const uint32_t enabled = 1;
    uint32_t accepted = 0;
    uint32_t listener = create_socket(connection, NETWORK_FAMILY_IPV4);
    raw_afd_ioctl(connection, listener, AFD_BIND, binding, sizeof(binding), NULL, 0, 0);
    raw_afd_ioctl(connection, listener, AFD_LISTEN, backlog, sizeof(backlog), NULL, 0, 0);
    raw_afd_ioctl(connection, listener, AFD_FIONBIO, &enabled, sizeof(enabled), NULL, 0, 0);
    unsigned int before = socket_creations;
    ioctl_error(connection, listener, AFD_ACCEPT, NULL, 0, &accepted, sizeof(accepted), STATUS_DEVICE_NOT_READY);
    CHECK(socket_creations == before);
    raw_close(connection, listener);
}
#endif

static void test_socket_options(WineBridgeConnection *connection)
{
    const struct { uint32_t set, get, value; } options[] = {
        {0x00120374, 0x00120370, 1}, {0x00120380, 0x0012037c, 1}, {0x00120390, 0x0012038c, 1},
        {0x00120394, 0x00120398, 8192}, {0x001203ac, 0x001203b0, 8192}, {0x00120474, 0x00120470, 1}
    };
    uint32_t socket = create_socket(connection, NETWORK_FAMILY_IPV4);
    uint32_t info[3] = {0};
    raw_afd_ioctl(connection, socket, AFD_INFO, NULL, 0, info, sizeof(info), sizeof(info));
    CHECK(info[0] == NETWORK_FAMILY_IPV4 && info[1] == NETWORK_SOCKET_STREAM && info[2] == 6);
    for (size_t i = 0; i < sizeof(options) / sizeof(*options); ++i) {
        uint32_t received = 0;
        raw_afd_ioctl(connection, socket, options[i].set, &options[i].value, 4, NULL, 0, 0);
        raw_afd_ioctl(connection, socket, options[i].get, NULL, 0, &received, 4, 4);
        CHECK(options[i].value == 1 ? received == 1 : received >= options[i].value);
    }
    uint32_t linger = 1 | (7u << 16);
    raw_afd_ioctl(connection, socket, AFD_LINGER, &linger, 4, NULL, 0, 0);
    ioctl_error(connection, socket, AFD_LINGER, &linger, 2, NULL, 0, WINE_BRIDGE_STATUS_INVALID_PARAMETER);
    ioctl_error(connection, socket, AFD_IP_HEADER, &linger, 4, NULL, 0, WINE_BRIDGE_STATUS_INVALID_PARAMETER);
    ioctl_error(connection, socket, AFD_GET_V6ONLY, NULL, 0, info, 4, WINE_BRIDGE_STATUS_INVALID_PARAMETER);
    raw_afd_ioctl(connection, socket, AFD_SET_V6ONLY, &linger, 4, NULL, 0, 0);
    raw_afd_ioctl(connection, socket, AFD_ERROR, NULL, 0, info, 4, 4);
    CHECK(!info[0]);

    AsyncResult delivered = {.status = ASYNC_STATUS_PENDING};
    uint64_t iosb = (uintptr_t)&delivered;
    uint32_t send[11] = {0, socket, 0, 0, 0, 123}, reply[4] = {0};
    memcpy(send + 3, &iosb, sizeof(iosb));
    expect_raw(connection, WIRE_SEND_SOCKET, send, 11, NULL, 0, reply, 4, NULL, 0, ASYNC_STATUS_ALERTED, 0);
    CHECK(reply[0]);
    uint32_t direct[] = {reply[0], 17, 0, WINE_BRIDGE_STATUS_SUCCESS, 0};
    expect_raw(connection, WIRE_SET_ASYNC_DIRECT_RESULT, direct, 5, NULL, 0, reply, 2, NULL, 0, 0, 0);
    CHECK(!reply[0] && delivered.status == 0 && delivered.information == 17);
    raw_close(connection, socket);

    socket = create_socket(connection, NETWORK_FAMILY_IPV6);
    raw_afd_ioctl(connection, socket, AFD_GET_V6ONLY, NULL, 0, info, 4, 4);
    CHECK(info[0] == 1);
    const uint32_t enabled = 0;
    raw_afd_ioctl(connection, socket, AFD_SET_V6ONLY, &enabled, 4, NULL, 0, 0);
    raw_afd_ioctl(connection, socket, AFD_GET_V6ONLY, NULL, 0, info, 4, 4);
    CHECK(info[0] == enabled);
    uint8_t binding[4 + NETWORK_IPV6_SOCKADDR_SIZE] = {0};
    binding[4] = NETWORK_FAMILY_IPV6;
    raw_afd_ioctl(connection, socket, 0x00012003, binding, sizeof(binding), NULL, 0, 0);
    ioctl_error(connection, socket, AFD_SET_V6ONLY, &enabled, 4, NULL, 0, WINE_BRIDGE_STATUS_INVALID_PARAMETER);
    raw_close(connection, socket);
}

#ifdef CARAFE_TEST_NSI_ROWS
static bool synthetic_snapshot;

RuntimeStatus __real_network_nsi_query(Networking *, NetworkNsiTable, uint16_t, uint32_t, void *, size_t, size_t *);

RuntimeStatus __wrap_network_nsi_query(Networking *networking, NetworkNsiTable table, uint16_t family, uint32_t index,
                                       void *rows, size_t capacity, size_t *count)
{
    if (!synthetic_snapshot)
        return __real_network_nsi_query(networking, table, family, index, rows, capacity, count);
    *count = 1;
    if (!capacity)
        return RUNTIME_STATUS_OK;
    switch (table) {
    case NETWORK_NSI_INTERFACES:
        *(NetworkInterface *)rows = (NetworkInterface){.index = 7, .type = 6, .mtu = 1500, .metric = 5,
            .up = true, .connected = true, .name = "eth0", .speed = 1000000000};
        break;
    case NETWORK_NSI_UNICAST:
        *(NetworkUnicast *)rows = (NetworkUnicast){.interface_index = 7, .prefix_length = 24,
            .address = {.family = NETWORK_FAMILY_IPV4, .bytes = {10, 0, 0, 1}}};
        break;
    case NETWORK_NSI_ROUTES:
        *(NetworkRoute *)rows = (NetworkRoute){.interface_index = 7, .metric = 10, .prefix_length = 24,
            .prefix = {.bytes = {10, 0, 0, 0}}, .next_hop = {.bytes = {10, 0, 0, 1}}};
        break;
    }
    return RUNTIME_STATUS_OK;
}

static void test_nsi_tables(WineBridgeConnection *connection)
{
    const struct { uint32_t module, table, sizes[4], offset, expected; } cases[] = {
        {0xeb004a11, 0, {8, 1092, 216, 600}, 16, 1},
        {0xeb004a00, 10, {16, 28, 8, 8}, 16, 24}, {0xeb004a01, 10, {24, 28, 8, 8}, 0, 0},
        {0xeb004a00, 16, {48, 32, 20, 8}, 12, 10}, {0xeb004a01, 16, {72, 32, 32, 8}, 0, 0},
        {0xeb004a00, 7, {8, 240, 88, 32}, 28, 5}, {0xeb004a01, 7, {8, 240, 88, 32}, 0, 0}
    };
    uint32_t nsi = raw_open_file(connection, "\\Device\\Nsi", 0, 0);
    synthetic_snapshot = true;
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
        uint32_t enumerate[14] = {24, 1, cases[i].module, 0x11d49b1a, 0x50002391, 0xbc597704, 0, 0, cases[i].table};
        memcpy(enumerate + 9, cases[i].sizes, sizeof(cases[i].sizes));
        enumerate[13] = 1;
        uint8_t response[2048], all[2048];
        size_t length = 4;
        for (size_t part = 0; part < 4; ++part)
            length += cases[i].sizes[part];
        ioctl_error(connection, nsi, NSI_ENUM, enumerate, sizeof(enumerate), response, length - 1,
                    WINE_BRIDGE_STATUS_INVALID_PARAMETER);
        raw_afd_ioctl(connection, nsi, NSI_ENUM, enumerate, sizeof(enumerate), response, length, length);
        uint32_t count;
        memcpy(&count, response, 4);
        bool ipv6 = cases[i].module == 0xeb004a01;
        CHECK(count == (ipv6 ? 0u : 1u));
        uint32_t get[32] = {0};
        memcpy(get, enumerate, 7 * sizeof(*get));
        get[7] = cases[i].table;
        memcpy(get + 8, cases[i].sizes, sizeof(cases[i].sizes));
        size_t key_size = cases[i].sizes[0];
        memcpy(get + 12, response + 4, key_size);
        size_t data_size = length - key_size - 4;
        if (ipv6) {
            ioctl_error(connection, nsi, NSI_GET, get, 48 + key_size, all, data_size, UINT32_C(0xc0000034));
            continue;
        }
        raw_afd_ioctl(connection, nsi, NSI_GET, get, 48 + key_size, all, data_size, data_size);
        CHECK(!memcmp(all, response + 4 + key_size, data_size));
        get[9] = 0;
        get[10] = cases[i].offset;
        memcpy(get + 11, response + 4, key_size);
        uint32_t value = 0;
        raw_afd_ioctl(connection, nsi, NSI_PARAMETER, get, 44 + key_size, &value, 4, 4);
        CHECK(value == cases[i].expected);
    }
    synthetic_snapshot = false;
    raw_close(connection, nsi);
}
#endif

void test_socket_shutdown(WineBridgeConnection *connection, uint32_t client, uint32_t peer)
{
    enum { AFD_SHUTDOWN = 0x00120330 };
    uint32_t metadata[4], cookie;
    expect_raw(connection, WINE_BRIDGE_REQUEST_GET_HANDLE_FD, &peer, 1, NULL, 0, metadata, 4, NULL, 0, 0, 0);
    int descriptor;
    CHECK(wine_bridge_server_receive_fd(connection, &cookie, &descriptor) == RUNTIME_STATUS_OK && cookie == peer);
    const uint32_t send_shutdown = 1;
    raw_afd_ioctl(connection, client, AFD_SHUTDOWN, &send_shutdown, sizeof(send_shutdown), NULL, 0, 0);
    struct pollfd read = {.fd = descriptor, .events = POLLIN};
    CHECK(poll(&read, 1, 1000) == 1);
    uint8_t byte;
    CHECK(recv(descriptor, &byte, sizeof(byte), 0) == 0);
    CHECK(close(descriptor) == 0);
}

void test_network_parity(WineBridgeConnection *connection)
{
    test_socket_options(connection);
#ifdef CARAFE_TEST_SOCKET_CREATION
    test_empty_nonblocking_accept(connection);
#endif
#ifdef CARAFE_TEST_NSI_ROWS
    test_nsi_tables(connection);
#endif
}

void test_registry_parity(WineBridgeConnection *connection, uint32_t root)
{
    uint8_t attributes[80];
    const uint16_t class_name[] = {'T', 'y', 'p', 'e'};
    WineBridgeBytes data[] = {make_attributes(attributes, sizeof(attributes), root, 0, "ClassKey"),
                              {class_name, sizeof(class_name)}};
    const uint32_t create[] = {0x02000000, 1, 0};
    uint32_t key[2], info[10];
    expect_raw(connection, WIRE_CREATE_KEY, create, 3, data, 2, key, 2, NULL, 0, 0, 0);
    const uint32_t describe[] = {key[0], UINT32_MAX, 2};
    uint16_t received[4];
    expect_raw(connection, WIRE_ENUM_KEY, describe, 3, NULL, 0, info, 10, received, sizeof(received), 0, sizeof(received));
    CHECK(!memcmp(received, class_name, sizeof(received)));
    const uint16_t replacement[] = {'N','e','x','t'};
    data[1] = (WineBridgeBytes){replacement, sizeof(replacement)};
    uint32_t reopened[2];
    expect_raw(connection, WIRE_CREATE_KEY, create, 3, data, 2, reopened, 2, NULL, 0, WIRE_STATUS_OBJECT_NAME_EXISTS, 0);
    raw_close(connection, reopened[0]);
    expect_raw(connection, WIRE_ENUM_KEY, describe, 3, NULL, 0, info, 10, received, sizeof(received), 0, sizeof(received));
    CHECK(!memcmp(received, replacement, sizeof(replacement)));
    WineBridgeBytes event_name = make_attributes(attributes, sizeof(attributes), 0, 0, "ParityNotify");
    const uint32_t create_event[] = {0x1f0003, 1, 1};
    uint32_t event[2], state[2];
    expect_raw(connection, WIRE_CREATE_EVENT, create_event, 3, &event_name, 1, event, 2, NULL, 0, 0, 0);
    const uint32_t notify[] = {key[0], event[0], 0, 1, 0};
    expect_raw(connection, WIRE_SET_REGISTRY_NOTIFICATION, notify, 5, NULL, 0, NULL, 0, NULL, 0, ASYNC_STATUS_PENDING, 0);
    expect_raw(connection, WIRE_QUERY_EVENT, event, 1, NULL, 0, state, 2, NULL, 0, 0, 0);
    CHECK(!state[1]);
    const uint16_t new_name[] = {'N','e','w'};
    WineBridgeBytes renamed = {new_name, sizeof(new_name)};
    expect_raw(connection, WIRE_RENAME_KEY, key, 1, &renamed, 1, NULL, 0, NULL, 0, 0, 0);
    expect_raw(connection, WIRE_QUERY_EVENT, event, 1, NULL, 0, state, 2, NULL, 0, 0, 0);
    CHECK(state[1]);
    const uint32_t open[] = {root, 0x02000000, 0};
    uint32_t alias[2];
    expect_raw(connection, WIRE_OPEN_KEY, open, 3, &renamed, 1, alias, 2, NULL, 0, 0, 0);
    expect_raw(connection, WIRE_SET_REGISTRY_NOTIFICATION, notify, 5, NULL, 0, NULL, 0, NULL, 0, ASYNC_STATUS_PENDING, 0);
    raw_close(connection, key[0]);
    expect_raw(connection, WIRE_QUERY_EVENT, event, 1, NULL, 0, state, 2, NULL, 0, 0, 0);
    CHECK(state[1]);
    expect_raw(connection, WIRE_DELETE_KEY, alias, 1, NULL, 0, NULL, 0, NULL, 0, 0, 0);
    raw_close(connection, alias[0]);
    raw_close(connection, event[0]);
}

void test_window_parity(WineBridgeConnection *connection, uint32_t window, uint32_t child, uint32_t desktop)
{
    uint32_t zero = 0, result[4] = {0};
    uint32_t owner[] = {child, window, 0};
    expect_raw(connection, WIRE_SET_WINDOW_OWNER, owner, 3, NULL, 0, result, 2, NULL, 0, 0, 0);
    CHECK(result[0] == window);
    owner[1] = 0;
    expect_raw(connection, WIRE_SET_WINDOW_OWNER, owner, 3, NULL, 0, result, 2, NULL, 0, 0, 0);
    CHECK(!result[0] && result[1] == window);
    uint32_t zorder[] = {child, 0, 0, 500, 300};
    expect_raw(connection, WIRE_UPDATE_WINDOW_ZORDER, zorder, 5, NULL, 0, NULL, 0, NULL, 0, 0, 0);
    zorder[0] = 0;
    expect_raw(connection, WIRE_UPDATE_WINDOW_ZORDER, zorder, 5, NULL, 0, NULL, 0, NULL, 0,
               WINE_BRIDGE_STATUS_INVALID_HANDLE, 0);
    uint32_t property[] = {child, 93, 1, 0, 0};
    const uint16_t name[] = {'P','r','o','p'};
    WineBridgeBytes text = {name, sizeof(name)};
    expect_raw(connection, WIRE_SET_WINDOW_PROPERTY, property, 5, &text, 1, NULL, 0, NULL, 0, 0, 0);
    WindowingPropertyData record;
    expect_raw(connection, WIRE_GET_WINDOW_PROPERTIES, &child, 1, NULL, 0, result, 2, NULL, 0, 0, 0);
    CHECK(result[0] >= 1);
    expect_raw(connection, WIRE_GET_WINDOW_PROPERTIES, &child, 1, NULL, 0, result, 2,
               &record, sizeof(record), 0, sizeof(record));
    CHECK(record.atom && record.string && record.data == (UINT64_C(1) << 32) + 93);
    uint16_t atom_name[4];
    expect_raw(connection, WIRE_GET_ATOM_INFORMATION, &record.atom, 1, NULL, 0, result, 4, atom_name,
               sizeof(atom_name), 0, sizeof(atom_name));
    CHECK(!memcmp(atom_name, name, sizeof(name)));
    uint32_t remove[] = {child, record.atom, 0};
    expect_raw(connection, WIRE_REMOVE_WINDOW_PROPERTY, remove, 3, NULL, 0, result, 2, NULL, 0, 0, 0);
    expect_raw(connection, WIRE_ENUM_WINSTATION, &zero, 1, NULL, 0, result, 2, NULL, 0, 0, 0);
    CHECK(!result[0] && !result[1]);
    uint32_t open[] = {0, 1, 0}, original[2], selected[2];
    expect_raw(connection, WIRE_OPEN_INPUT_DESKTOP, open, 3, NULL, 0, original, 2, NULL, 0, 0, 0);
    expect_raw(connection, WIRE_SET_INPUT_DESKTOP, &desktop, 1, NULL, 0, NULL, 0, NULL, 0, 0, 0);
    expect_raw(connection, WIRE_OPEN_INPUT_DESKTOP, open, 3, NULL, 0, selected, 2, NULL, 0, 0, 0);
    CHECK(selected[0] && selected[0] != desktop);
    expect_raw(connection, WIRE_SET_INPUT_DESKTOP, original, 1, NULL, 0, NULL, 0, NULL, 0, 0, 0);
    raw_close(connection, original[0]);
    raw_close(connection, selected[0]);

    uint32_t viewer[] = {child, 0, 0};
    expect_raw(connection, WIRE_SET_CLIPBOARD_VIEWER, viewer, 3, NULL, 0, result, 2, NULL, 0, 0, 0);
    CHECK(!result[0] && result[1] == window);
    expect_raw(connection, WIRE_GET_CLIPBOARD_INFO, &zero, 1, NULL, 0, result, 4, NULL, 0, 0, 0);
    CHECK(result[2] == child);
    expect_raw(connection, WIRE_ADD_CLIPBOARD_LISTENER, &child, 1, NULL, 0, NULL, 0, NULL, 0, 0, 0);
    expect_raw(connection, WIRE_ADD_CLIPBOARD_LISTENER, &child, 1, NULL, 0, NULL, 0, NULL, 0,
               WINE_BRIDGE_STATUS_INVALID_PARAMETER, 0);
    expect_raw(connection, WIRE_OPEN_CLIPBOARD, &window, 1, NULL, 0, result, 2, NULL, 0, 0, 0);
    uint32_t format;
    expect_raw(connection, WIRE_GET_CLIPBOARD_FORMATS, &zero, 1, NULL, 0, result, 2, &format, 4, 0, 4);
    CHECK(format == 1 && result[0] == 1);
    expect_raw(connection, WIRE_ENUM_CLIPBOARD_FORMATS, &zero, 1, NULL, 0, result, 2, NULL, 0, 0, 0);
    CHECK(result[0] == format);
    expect_raw(connection, WIRE_ENUM_CLIPBOARD_FORMATS, &format, 1, NULL, 0, result, 2, NULL, 0, 0, 0);
    CHECK(!result[0]);
    enum { DELAYED_FORMAT = 0xc234, WM_CLIPBOARDUPDATE = 0x031d };
    uint32_t delayed[] = {DELAYED_FORMAT, 0, 0};
    expect_raw(connection, WIRE_SET_CLIPBOARD_DATA, delayed, 3, NULL, 0, result, 2, NULL, 0, 0, 0);
    expect_raw(connection, WIRE_CLOSE_CLIPBOARD, &zero, 1, NULL, 0, result, 2, NULL, 0, 0, 0);
    CHECK(result[0] == child && result[1] == window);
    uint32_t read[] = {1, child, WM_CLIPBOARDUPDATE, WM_CLIPBOARDUPDATE, 0, 0, 0, 0, 0}, message[12];
    expect_raw(connection, WIRE_GET_MESSAGE, read, 9, NULL, 0, message, 12, NULL, 0, 0, 0);
    CHECK(message[0] == child && message[1] == WM_CLIPBOARDUPDATE);
    expect_raw(connection, WIRE_RELEASE_CLIPBOARD, &window, 1, NULL, 0, result, 2, NULL, 0, 0, 0);
    CHECK(result[0] == child && !result[1]);
    expect_raw(connection, WIRE_GET_MESSAGE, read, 9, NULL, 0, message, 12, NULL, 0, 0, 0);
    CHECK(message[0] == child && message[1] == WM_CLIPBOARDUPDATE);
    expect_raw(connection, WIRE_GET_CLIPBOARD_FORMATS, delayed, 1, NULL, 0, result, 2, NULL, 0, 0, 0);
    CHECK(result[0] == 0);
    expect_raw(connection, WIRE_REMOVE_CLIPBOARD_LISTENER, &child, 1, NULL, 0, NULL, 0, NULL, 0, 0, 0);
    viewer[0] = 0;
    viewer[1] = child;
    expect_raw(connection, WIRE_SET_CLIPBOARD_VIEWER, viewer, 3, NULL, 0, result, 2, NULL, 0, 0, 0);
    CHECK(result[0] == child && !result[1]);
}
