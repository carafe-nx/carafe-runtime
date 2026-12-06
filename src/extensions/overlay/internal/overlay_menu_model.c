#include "overlay_menu_view.h"

#include <string.h>

const MapRow overlay_menu_controller_map[2][5] = {
    {
        { 0, false, { { S_ZL, 0, 0, "" } }, 1 },
        { 1, false, { { S_L, 0, 0, "" } }, 1 },
        { 2, false, { { S_MINUS, 0, 0, "" } }, 1 },
        { 3, true, { { S_LUP, 1, 0, "↑" }, { S_LLEFT, 0, 1, "←" }, { S_STICKL, 1, 1, "" }, { S_LRIGHT, 2, 1, "→" },
              { S_LDOWN, 1, 2, "↓" } }, 5 },
        { 4, true, { { S_UP, 1, 0, "↑" }, { S_LEFT, 0, 1, "←" }, { S_RIGHT, 2, 1, "→" }, { S_DOWN, 1, 2, "↓" } }, 4 },
    },
    {
        { 5, false, { { S_ZR, 0, 0, "" } }, 1 },
        { 6, false, { { S_R, 0, 0, "" } }, 1 },
        { 7, false, { { S_PLUS, 0, 0, "" } }, 1 },
        { 8, true, { { S_X, 1, 0, "X" }, { S_Y, 0, 1, "Y" }, { S_A, 2, 1, "A" }, { S_B, 1, 2, "B" } }, 4 },
        { 9, true, { { S_RUP, 1, 0, "↑" }, { S_RLEFT, 0, 1, "←" }, { S_STICKR, 1, 1, "" }, { S_RRIGHT, 2, 1, "→" },
              { S_RDOWN, 1, 2, "↓" } }, 5 },
    },
};

int overlay_menu_tab_count(const OverlayConsoleMenu *menu) {
    return menu->catalog->section_count + ((menu->failure != CarafeKindNone) ? 1 : 0);
}

const CarafeSection* overlay_menu_tab_section(const OverlayConsoleMenu *menu, int tab) {
    int index = (menu->failure != CarafeKindNone) ? tab - 1 : tab;
    return index >= 0 && index < menu->catalog->section_count ? &menu->catalog->sections[index] : NULL;
}

bool overlay_menu_tab_is_try(const OverlayConsoleMenu *menu, int tab) {
    return (menu->failure != CarafeKindNone) && tab == 0;
}

bool overlay_menu_tab_is_controls(const OverlayConsoleMenu *menu) {
    const CarafeSection* section = overlay_menu_tab_section(menu, menu->tab);
    return section != NULL && strcmp(section->id, "controls") == 0;
}

bool overlay_menu_setting_active(const OverlayConsoleMenu *menu, const CarafeSetting* setting) {
    return setting->supported && overlay_menu_when_holds(menu->catalog, &setting->when, CarafeWhenOn);
}

static bool group_visible(const OverlayConsoleMenu *menu, const CarafeGroup* group) {
    return overlay_menu_when_holds(menu->catalog, &group->when, CarafeWhenShow);
}

int overlay_menu_build_items(const OverlayConsoleMenu *menu, Item* items) {
    int count = 0;
    if (menu->group >= 0) {
        const CarafeGroup* group = &menu->catalog->groups[menu->group];
        if (menu->page >= group->page_count) {
            return 0;
        }
        const CarafePage* page = &group->pages[menu->page];
        for (int i = 0; i < page->row_count && count < MAX_ITEMS; i++) {
            const CarafeSetting* setting = &menu->catalog->settings[page->rows[i].index];
            if (page->rows[i].kind == CarafeRowSetting && overlay_menu_setting_visible(menu->catalog, setting)) {
                items[count++] = (Item){ ItemSetting, page->rows[i].index, 0 };
            }
        }
        return count;
    }
    if (overlay_menu_tab_is_try(menu, menu->tab)) {
        for (int i = 0; i < menu->catalog->suggest_count && count < MAX_ITEMS; i++) {
            const CarafeSuggest* suggest = &menu->catalog->suggests[i];
            if (suggest->kind == menu->failure && overlay_menu_setting_visible(menu->catalog, &menu->catalog->settings[suggest->setting])) {
                items[count++] = (Item){ ItemSuggest, i, suggest->value };
            }
        }
        return count;
    }
    const CarafeSection* section = overlay_menu_tab_section(menu, menu->tab);
    if (section == NULL) {
        return 0;
    }
    if (section->preset_count > 0) {
        items[count++] = (Item){ ItemPreset, 0, 0 };
    }
    for (int i = 0; i < section->row_count && count < MAX_ITEMS; i++) {
        const CarafeRow* row = &section->rows[i];
        if (row->kind == CarafeRowSetting) {
            if (overlay_menu_setting_visible(menu->catalog, &menu->catalog->settings[row->index])) {
                items[count++] = (Item){ ItemSetting, row->index, 0 };
            }
        } else if (group_visible(menu, &menu->catalog->groups[row->index])) {
            items[count++] = (Item){ ItemGroup, row->index, 0 };
        }
    }
    if (strcmp(section->id, "system") == 0 && menu->registry && menu->failure == CarafeKindNone && count < MAX_ITEMS)
        items[count++] = (Item){ItemRegistry, 0, 0};
    if (strcmp(section->id, "system") == 0 && count < MAX_ITEMS) {
        items[count++] = (Item){ ItemReset, 0, 0 };
    }
    return count;
}

int* overlay_menu_focus(OverlayConsoleMenu *menu) {
    return menu->group >= 0 ? &menu->group_focus : &menu->focus;
}

int* overlay_menu_scroll(OverlayConsoleMenu *menu) {
    return menu->group >= 0 ? &menu->group_scroll : &menu->scroll;
}

bool overlay_menu_keyboard_mode(const OverlayConsoleMenu *menu) {
    int index = overlay_menu_catalog_find_key(menu->catalog, CarafeFileKeys, "input-mode");
    if (index < 0) {
        return false;
    }
    const CarafeSetting* setting = &menu->catalog->settings[index];
    return setting->current >= 0 && strcmp(setting->values[setting->current].text, "2") == 0;
}

int overlay_menu_strip_items(const OverlayConsoleMenu *menu, int* indices) {
    int count = 0;
    const CarafeSection* section = overlay_menu_tab_section(menu, menu->tab);
    for (int i = 0; section != NULL && i < section->row_count && count < 4; i++) {
        if (section->rows[i].kind == CarafeRowSetting
            && overlay_menu_setting_visible(menu->catalog, &menu->catalog->settings[section->rows[i].index])) {
            indices[count++] = section->rows[i].index;
        }
    }
    return count;
}

int overlay_menu_column_sources(int column, int* out) {
    int count = 0;
    for (int r = 0; r < 5; r++) {
        for (int c = 0; c < overlay_menu_controller_map[column][r].count; c++) {
            out[count++] = overlay_menu_controller_map[column][r].cells[c].source;
        }
    }
    return count;
}

const CarafeChord* overlay_menu_chord(const OverlayConsoleMenu *menu, int source, bool pad) {
    return pad ? &menu->catalog->pad_current[source] : &menu->catalog->key_current[source];
}

int overlay_menu_picker_count(const OverlayConsoleMenu *menu) {
    return menu->picker_pad ? menu->catalog->pad_count : menu->catalog->key_count;
}

unsigned overlay_menu_picker_code(const OverlayConsoleMenu *menu, int index) {
    return menu->picker_pad ? menu->catalog->pads[index].code : menu->catalog->keys[index].code;
}
