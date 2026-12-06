#ifndef CARAFE_UNIX_CALL_ABI_INTERNAL_H
#define CARAFE_UNIX_CALL_ABI_INTERNAL_H

#include "ntstatus.h"
#define WIN32_NO_STATUS
#define WIN32_LEAN_AND_MEAN
#ifndef WINE_UNIX_LIB
#define WINE_UNIX_LIB
#endif
#define USE_WS_PREFIX
#include "wine/unixlib.h"

#include <stddef.h>
#include <stdint.h>

#include "wine_bridge.h"

extern RuntimeContext *wine_bridge_active_runtime(void);
extern GuestProcess *wine_bridge_current_process(void);
extern WineBridgeNtStatus wine_bridge_runtime_to_ntstatus(RuntimeStatus status);

#define ENTRY_COUNT(entries) (sizeof(entries) / sizeof((entries)[0]))
#define GUEST_POINTER(value) ((void *)(uintptr_t)(value))

__attribute__((visibility("hidden")))
NTSTATUS wine_bridge_unix_not_implemented(void *arguments);
__attribute__((visibility("hidden")))
NTSTATUS wine_bridge_unix_not_supported(void *arguments);
__attribute__((visibility("hidden")))
NTSTATUS wine_bridge_unix_success(void *arguments);

#endif
