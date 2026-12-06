#ifndef CARAFE_THREAD_CREATION_ABI_H
#define CARAFE_THREAD_CREATION_ABI_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct WineThreadCreationRetry {
    uint64_t started;
    uint64_t last_reported;
} WineThreadCreationRetry;

int wine_bridge_try_thread_create(pthread_t *thread, const pthread_attr_t *attributes,
                                  void *(*entry)(void *), void *argument);
int carafe_wine_create_guest_worker(pthread_t *thread, const pthread_attr_t *attributes,
                                    void *(*entry)(void *), void *argument);
bool wine_bridge_wait_for_thread_slot(WineThreadCreationRetry *retry, int error);

#endif
