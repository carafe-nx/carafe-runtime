#ifndef CARAFE_SYNCHRONIZATION_PLATFORM_H
#define CARAFE_SYNCHRONIZATION_PLATFORM_H

#include <stdbool.h>
#include <stdlib.h>

#ifdef __SWITCH__
#include <switch.h>

typedef Mutex SyncPlatformLock;
typedef CondVar SyncPlatformCondition;

#define SYNC_PLATFORM_LOCK_INITIALIZER 0

static inline bool sync_platform_initialize_lock(SyncPlatformLock *lock)
{
    mutexInit(lock);
    return true;
}

static inline bool sync_platform_lock(SyncPlatformLock *lock)
{
    mutexLock(lock);
    return true;
}

static inline bool sync_platform_try_lock(SyncPlatformLock *lock)
{
    return mutexTryLock(lock);
}

static inline bool sync_platform_unlock(SyncPlatformLock *lock)
{
    mutexUnlock(lock);
    return true;
}

static inline void sync_platform_destroy_lock(SyncPlatformLock *lock)
{
    (void)lock;
}

#else
#include <errno.h>
#include <pthread.h>

typedef pthread_mutex_t SyncPlatformLock;
typedef pthread_cond_t SyncPlatformCondition;

#define SYNC_PLATFORM_LOCK_INITIALIZER PTHREAD_MUTEX_INITIALIZER

static inline bool sync_platform_initialize_lock(SyncPlatformLock *lock)
{
    return pthread_mutex_init(lock, NULL) == 0;
}

static inline bool sync_platform_lock(SyncPlatformLock *lock)
{
    return pthread_mutex_lock(lock) == 0;
}

static inline bool sync_platform_try_lock(SyncPlatformLock *lock)
{
    int error = pthread_mutex_trylock(lock);
    if (error != 0 && error != EBUSY) {
        abort();
    }
    return error == 0;
}

static inline bool sync_platform_unlock(SyncPlatformLock *lock)
{
    return pthread_mutex_unlock(lock) == 0;
}

static inline void sync_platform_destroy_lock(SyncPlatformLock *lock)
{
    if (pthread_mutex_destroy(lock) != 0) {
        abort();
    }
}

#endif

#endif
