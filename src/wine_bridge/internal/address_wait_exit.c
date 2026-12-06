#include <stddef.h>

#include "address_wait_exit.h"

enum { WINE_ADDRESS_WAIT_LOCK_HELD = -1 };

static _Thread_local WineAddressWaitExit pending_wait;

_Static_assert(sizeof(WineAddressWaitExit) == 24 && offsetof(WineAddressWaitExit, entry) == 8,
               "PE address wait exit descriptor");

bool wine_address_wait_publish(const WineAddressWaitExit *descriptor)
{
    uint32_t width = descriptor->pointer_size;
    uint64_t address_limit = width == sizeof(uint32_t) ? UINT32_MAX : UINTPTR_MAX;
    if (descriptor->magic != WINE_ADDRESS_WAIT_EXIT_MAGIC ||
        (width != sizeof(uint32_t) && width != sizeof(uint64_t)) ||
        !descriptor->entry || descriptor->entry > address_limit - 3 * width || descriptor->entry % width ||
        !descriptor->lock || descriptor->lock > address_limit - sizeof(int32_t) ||
        descriptor->lock % _Alignof(int32_t))
        return false;
    pending_wait = *descriptor;
    return true;
}

void wine_address_wait_clear(void)
{
    pending_wait = (WineAddressWaitExit){0};
}

static uintptr_t load_link(uintptr_t address, uint32_t width)
{
    return width == sizeof(uint32_t) ? *(uint32_t *)address : (uintptr_t)*(uint64_t *)address;
}

static void store_link(uintptr_t address, uint32_t width, uintptr_t link)
{
    if (width == sizeof(uint32_t))
        *(uint32_t *)address = (uint32_t)link;
    else
        *(uint64_t *)address = link;
}

void wine_address_wait_unlink(WineAddressWaitYield yield, WineAddressWaitWritable writable)
{
    WineAddressWaitExit wait = pending_wait;
    wine_address_wait_clear();
    if (!wait.entry || (writable && (!writable(wait.entry, 3 * wait.pointer_size) ||
                                     !writable(wait.lock, sizeof(int32_t)))))
        return;
    int32_t *lock = (int32_t *)(uintptr_t)wait.lock;
    int32_t unlocked = 0;
    while (!__atomic_compare_exchange_n(lock, &unlocked, WINE_ADDRESS_WAIT_LOCK_HELD, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        unlocked = 0;
        yield();
    }
    uintptr_t entry = wait.entry;
    uint32_t width = wait.pointer_size;
    if (load_link(entry + 2 * width, width)) {
        uintptr_t next = load_link(entry, width);
        uintptr_t previous = load_link(entry + width, width);
        if (next && previous && next <= UINTPTR_MAX - 2 * width && previous <= UINTPTR_MAX - width &&
            !(next % width) && !(previous % width) &&
            (!writable || (writable(next + width, width) && writable(previous, width))) &&
            load_link(next + width, width) == entry && load_link(previous, width) == entry) {
            store_link(next + width, width, previous);
            store_link(previous, width, next);
            store_link(entry + 2 * width, width, 0);
        }
    }
    __atomic_store_n(lock, 0, __ATOMIC_RELEASE);
}
