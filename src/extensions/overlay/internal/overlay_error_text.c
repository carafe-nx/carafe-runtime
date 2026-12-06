#include "overlay_error_text.h"
#include "overlay_ui.h"

#include "overlay_error_locales_primary.inc"
#include "overlay_error_locales_secondary.inc"

const OverlayErrorStrings *overlay_error_strings(const char *language)
{
    static const OverlayErrorStrings *const strings[] = {
        &STRINGS_RU, &STRINGS_EN, &STRINGS_ZH_HANS, &STRINGS_JA, &STRINGS_KO, &STRINGS_ZH_HANT,
        &STRINGS_FR, &STRINGS_FR_CA, &STRINGS_DE, &STRINGS_IT, &STRINGS_ES, &STRINGS_ES_419,
        &STRINGS_NL, &STRINGS_PT, &STRINGS_PT_BR,
    };
    return strings[overlay_ui_language_index(language)];
}

const char *overlay_error_log_label(const char *language)
{
    static const char *const labels[] = {
        "Журнал", "Log", "日志", "ログ", "로그", "記錄", "Journal", "Journal", "Protokoll",
        "Registro", "Registro", "Registro", "Logboek", "Registo", "Registro",
    };
    return labels[overlay_ui_language_index(language)];
}
