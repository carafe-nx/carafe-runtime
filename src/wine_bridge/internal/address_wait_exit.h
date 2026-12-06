#ifndef CARAFE_WINE_ADDRESS_WAIT_EXIT_H
#define CARAFE_WINE_ADDRESS_WAIT_EXIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WINE_ADDRESS_WAIT_EXIT_MAGIC UINT32_C(0x46555458)

typedef struct WineAddressWaitExit {
    uint32_t magic;
    uint32_t pointer_size;
    uint64_t entry;
    uint64_t lock;
} WineAddressWaitExit;

typedef void (*WineAddressWaitYield)(void);
typedef bool (*WineAddressWaitWritable)(uintptr_t address, size_t length);

bool wine_address_wait_publish(const WineAddressWaitExit *descriptor);
void wine_address_wait_clear(void);
void wine_address_wait_unlink(WineAddressWaitYield yield, WineAddressWaitWritable writable);

#endif
