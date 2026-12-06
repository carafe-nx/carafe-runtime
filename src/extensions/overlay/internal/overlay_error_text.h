#ifndef CARAFE_OVERLAY_ERROR_TEXT_H
#define CARAFE_OVERLAY_ERROR_TEXT_H

typedef enum {
    KindCrash,
    KindThreads,
    KindMemory,
    KindSetup,
    KindSystem,
    KindCount,
} OverlayErrorKind;

typedef struct {
    const char* title;
    const char* body;
    const char* hint;
} OverlayErrorKindText;

typedef struct {
    const char* fallback_title;
    const char* closed;
    const char* restart;
    const char* exit;
    const char* code;
    const char* module;
    const char* missing;
    const char* played;
    const char* settings;
    const char* revert;
    const char* keep;
    const char* recommended;
    const char* trial_chip;
    const char* again;
    OverlayErrorKindText kinds[KindCount];
    OverlayErrorKindText trial;
} OverlayErrorStrings;

const OverlayErrorStrings *overlay_error_strings(const char *language);
const char *overlay_error_log_label(const char *language);

#endif
