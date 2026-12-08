#ifndef TEST_BRIDGE_NET_WIN_PARITY_H
#define TEST_BRIDGE_NET_WIN_PARITY_H

#include "wine_bridge.h"

void expect_raw(WineBridgeConnection *, uint32_t opcode, const uint32_t *fixed, size_t words,
                const WineBridgeBytes *, size_t count, uint32_t *output, size_t output_words,
                void *data, size_t capacity, WineBridgeNtStatus expected, size_t expected_data);
WineBridgeBytes make_attributes(void *buffer, size_t capacity, uint32_t root, uint32_t flags, const char *name);
void raw_close(WineBridgeConnection *, uint32_t handle);
uint32_t raw_open_file(WineBridgeConnection *, const char *path, uint32_t access, uint32_t options);
void raw_afd_ioctl(WineBridgeConnection *, uint32_t socket, uint32_t code,
                   const void *input, size_t input_size, void *output, size_t output_size, size_t reply_size);
void test_network_parity(WineBridgeConnection *);
void test_socket_shutdown(WineBridgeConnection *, uint32_t client, uint32_t peer);
void test_registry_parity(WineBridgeConnection *, uint32_t root);
void test_window_parity(WineBridgeConnection *, uint32_t window, uint32_t child, uint32_t desktop);

#endif
