#ifndef CARAFE_THREAD_CREATION_ABI_H
#define CARAFE_THREAD_CREATION_ABI_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct WineThreadCreationRetry {
    uint64_t started;
} WineThreadCreationRetry;

void wine_bridge_set_guest_thread_wait_active(bool active);
void hold_thread_local_pages(void);
int wine_bridge_try_thread_create(pthread_t *thread, const pthread_attr_t *attributes,
                                  void *(*entry)(void *), void *argument, bool *quota_exhausted);
bool wine_bridge_wait_for_thread_slot(WineThreadCreationRetry *retry, bool quota_exhausted);
void wine_bridge_report_thread_wait(const WineThreadCreationRetry *retry, bool placed);

#endif
