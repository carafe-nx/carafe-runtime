#include "display_relaunch_abi.h"
#include "display_settings_abi.h"

#if CARAFE_ENABLE_OVERLAY
#include <pthread.h>
#include <stdatomic.h>
#include <switch/kernel/svc.h>
#include <switch/kernel/thread.h>
#include <switch/result.h>
#include <switch/services/applet.h>

enum { NATIVE_ERROR_DISABLED, NATIVE_ERROR_STARTING, NATIVE_ERROR_WAITING,
       NATIVE_ERROR_WRITING, NATIVE_ERROR_READY, NATIVE_ERROR_FAILED };

static pthread_t recovery_thread;
static atomic_int recovery_state;
static atomic_uint recovery_handle;
static WineDisplayRelaunch native_fault;

_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "native fault publication must not acquire a lock");

static void wake_recovery_worker(void)
{
    (void)svcSignalToAddress(&recovery_state, SignalType_Signal, 0, 1);
}

static void *relaunch_for_native_failure(void *unused)
{
    (void)unused;
    atomic_store_explicit(&recovery_handle, threadGetCurHandle(), memory_order_relaxed);
    int starting = NATIVE_ERROR_STARTING;
    if (!atomic_compare_exchange_strong_explicit(&recovery_state, &starting, NATIVE_ERROR_WAITING,
                                                 memory_order_release, memory_order_relaxed))
        return NULL;
    for (;;) {
        int state = atomic_load_explicit(&recovery_state, memory_order_acquire);
        if (state == NATIVE_ERROR_DISABLED)
            return NULL;
        if (state == NATIVE_ERROR_READY) {
            if (R_SUCCEEDED(appletRestartProgram(&native_fault, sizeof(native_fault))))
                svcExitProcess();
            atomic_store_explicit(&recovery_state, NATIVE_ERROR_FAILED, memory_order_release);
            (void)svcSignalToAddress(&recovery_state, SignalType_Signal, 0, -1);
            return NULL;
        }
        (void)svcWaitForAddress(&recovery_state, ArbitrationType_WaitIfEqual, state, -1);
    }
}
#endif

RuntimeStatus wine_bridge_native_error_start(void)
{
#if CARAFE_ENABLE_OVERLAY
    if (appletGetAppletType() != AppletType_Application && appletGetAppletType() != AppletType_SystemApplication)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    atomic_store_explicit(&recovery_state, NATIVE_ERROR_STARTING, memory_order_release);
    if (pthread_create(&recovery_thread, NULL, relaunch_for_native_failure, NULL)) {
        atomic_store_explicit(&recovery_state, NATIVE_ERROR_DISABLED, memory_order_release);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    return RUNTIME_STATUS_OK;
#else
    return RUNTIME_STATUS_NOT_SUPPORTED;
#endif
}

void wine_bridge_native_error_stop(void)
{
#if CARAFE_ENABLE_OVERLAY
    int state = atomic_load_explicit(&recovery_state, memory_order_acquire);
    while (state == NATIVE_ERROR_STARTING || state == NATIVE_ERROR_WAITING) {
        if (atomic_compare_exchange_weak_explicit(&recovery_state, &state, NATIVE_ERROR_DISABLED,
                                                   memory_order_acq_rel, memory_order_relaxed)) {
            wake_recovery_worker();
            if (pthread_join(recovery_thread, NULL))
                svcExitProcess();
            return;
        }
    }
#endif
}

void wine_bridge_native_error_report(uint32_t code, uintptr_t pc)
{
#if CARAFE_ENABLE_OVERLAY
    int waiting = NATIVE_ERROR_WAITING;
    if (atomic_load_explicit(&recovery_handle, memory_order_acquire) == threadGetCurHandle())
        return;
    if (atomic_compare_exchange_strong_explicit(&recovery_state, &waiting, NATIVE_ERROR_WRITING,
                                                 memory_order_acq_rel, memory_order_relaxed)) {
        native_fault = (WineDisplayRelaunch){.magic = WINE_DISPLAY_RELAUNCH_MAGIC,
            .kind = WINE_DISPLAY_RELAUNCH_NATIVE_FAULT, .code = code,
            .elapsed_seconds = wine_bridge_display_elapsed_seconds(), .pc = pc};
        atomic_store_explicit(&recovery_state, NATIVE_ERROR_READY, memory_order_release);
        (void)svcSignalToAddress(&recovery_state, SignalType_Signal, 0, -1);
    }
    for (;;) {
        int state = atomic_load_explicit(&recovery_state, memory_order_acquire);
        if (state != NATIVE_ERROR_WRITING && state != NATIVE_ERROR_READY)
            return;
        (void)svcWaitForAddress(&recovery_state, ArbitrationType_WaitIfEqual, state, -1);
    }
#else
    (void)code;
    (void)pc;
#endif
}
