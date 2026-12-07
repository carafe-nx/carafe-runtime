#ifndef TEST_WINE_BRIDGE_APPLET_H
#define TEST_WINE_BRIDGE_APPLET_H

#include <stddef.h>
#include <stdint.h>

typedef int64_t s64;
typedef int32_t Result;
#define R_SUCCEEDED(result) ((result) == 0)
#define R_FAILED(result) ((result) != 0)

typedef enum AppletHookType {
    AppletHookType_OnFocusState,
    AppletHookType_OnOperationMode,
    AppletHookType_OnExitRequest
} AppletHookType;

typedef struct AppletHookCookie {
    struct AppletHookCookie *next;
    void (*callback)(AppletHookType, void *);
    void *param;
} AppletHookCookie;

typedef enum AppletType { AppletType_None, AppletType_Application } AppletType;
typedef enum AppletLaunchParameterKind { AppletLaunchParameterKind_UserChannel = 1 } AppletLaunchParameterKind;
typedef struct AppletStorage { int active; } AppletStorage;

AppletType appletGetAppletType(void);
Result appletPopLaunchParameter(AppletStorage *storage, AppletLaunchParameterKind kind);
Result appletStorageGetSize(AppletStorage *storage, s64 *size);
Result appletStorageRead(AppletStorage *storage, s64 offset, void *output, size_t size);
void appletStorageClose(AppletStorage *storage);

#endif
