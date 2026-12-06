#include "settings_chord.h"

enum { SETTINGS_PLUS_REPLAY_NS = 33 * 1000 * 1000 };

uint64_t wine_bridge_filter_menu_chord(SettingsChord *state, uint64_t held, bool captured, uint64_t now_ns)
{
    if (captured) {
        state->plus = SETTINGS_PLUS_IDLE;
    } else if (held & WINDOWING_SWITCH_PLUS) {
        state->plus = SETTINGS_PLUS_HELD;
    } else if (state->plus == SETTINGS_PLUS_HELD) {
        state->plus = SETTINGS_PLUS_REPLAYING;
        state->replay_started_ns = now_ns;
    } else if (state->plus == SETTINGS_PLUS_REPLAYING &&
               now_ns - state->replay_started_ns >= SETTINGS_PLUS_REPLAY_NS) {
        state->plus = SETTINGS_PLUS_IDLE;
    }

    return state->plus == SETTINGS_PLUS_REPLAYING ? held | WINDOWING_SWITCH_PLUS :
                                                   held & ~(uint64_t)WINDOWING_SWITCH_PLUS;
}
