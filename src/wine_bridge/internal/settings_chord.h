#ifndef CARAFE_SETTINGS_CHORD_H
#define CARAFE_SETTINGS_CHORD_H

#include "windowing.h"

#define SETTINGS_MENU_CHORD (WINDOWING_SWITCH_PLUS | WINDOWING_SWITCH_MINUS | WINDOWING_SWITCH_L | WINDOWING_SWITCH_R)

typedef enum SettingsPlusState {
    SETTINGS_PLUS_IDLE,
    SETTINGS_PLUS_HELD,
    SETTINGS_PLUS_REPLAYING
} SettingsPlusState;

typedef struct SettingsChord {
    SettingsPlusState plus;
    uint64_t replay_started_ns;
} SettingsChord;

uint64_t wine_bridge_filter_menu_chord(SettingsChord *, uint64_t held, bool captured, uint64_t now_ns);

#endif
