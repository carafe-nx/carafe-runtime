#ifndef TEST_FILE_SYSTEM_APPLET_H
#define TEST_FILE_SYSTEM_APPLET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int32_t Result;
#define R_SUCCEEDED(result) ((result) == 0)
#define R_FAILED(result) ((result) != 0)

typedef struct Event {
    bool active;
} Event;

typedef enum AppletHookType {
    AppletHookType_OnFocusState,
    AppletHookType_OnOperationMode,
    AppletHookType_OnExitRequest
} AppletHookType;

typedef enum AppletFocusState {
    AppletFocusState_InFocus,
    AppletFocusState_OutOfFocus
} AppletFocusState;

typedef struct AppletHookCookie {
    void (*callback)(AppletHookType, void *);
    void *context;
} AppletHookCookie;

Event *appletGetMessageEvent(void);
bool eventActive(Event *);
Result eventWait(Event *, uint64_t timeout);
bool appletMainLoop(void);
void appletHook(AppletHookCookie *, void (*callback)(AppletHookType, void *), void *);
void appletUnhook(AppletHookCookie *);
AppletFocusState appletGetFocusState(void);
Result appletLockExit(void);
Result appletUnlockExit(void);
Result appletRestartProgram(const void *, size_t);

#endif
