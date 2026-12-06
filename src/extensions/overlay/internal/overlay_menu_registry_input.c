#include "overlay_menu_view.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const char* const KEYS_DEC[] = { "1", "2", "3", "4", "5", "←", "6", "7", "8", "9", "0", "CLR" };
static const char* const KEYS_HEX[] = { "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "A", "B", "C", "D", "E",
    "F", "←", "CLR" };
static const char* const KEYS_TEXT[] = { "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "q", "w", "e", "r", "t",
    "y", "u", "i", "o", "p", "a", "s", "d", "f", "g", "h", "j", "k", "l", "_", "z", "x", "c", "v", "b", "n", "m", ".",
    "-", "\\", "Aa", "SPACE", ":", "/", "←", "CLR" };

bool overlay_registry_edit_on_type(const OverlayConsoleMenu *menu) {
    return menu->edit_new && menu->edit_field == 1;
}

static bool edit_number_grid(const OverlayConsoleMenu *menu) {
    return !(menu->edit_new && menu->edit_field == 0) && overlay_registry_number(menu->edit_type);
}

int overlay_registry_edit_keys(const OverlayConsoleMenu *menu, const char* const** keys, int* columns) {
    if (edit_number_grid(menu)) {
        *keys = menu->edit_hex ? KEYS_HEX : KEYS_DEC;
        *columns = 6;
        return menu->edit_hex ? (int)(sizeof(KEYS_HEX) / sizeof(*KEYS_HEX)) : (int)(sizeof(KEYS_DEC) / sizeof(*KEYS_DEC));
    }
    *keys = KEYS_TEXT;
    *columns = 10;
    return (int)(sizeof(KEYS_TEXT) / sizeof(*KEYS_TEXT));
}

static char* edit_target(OverlayConsoleMenu *menu) {
    return menu->edit_new && menu->edit_field == 0 ? menu->edit_name : menu->edit_text;
}

static void edit_erase(OverlayConsoleMenu *menu) {
    char* target = edit_target(menu);
    size_t length = strlen(target);
    while (length > 0 && (target[length - 1] & 0xC0) == 0x80) {
        length--;
    }
    if (length > 0) {
        length--;
    }
    target[length] = '\0';
}

static void edit_toggle_base(OverlayConsoleMenu *menu) {
    if (!overlay_registry_number(menu->edit_type) || (menu->edit_new && menu->edit_field != 2)) {
        return;
    }
    unsigned long long value = menu->edit_text[0] != '\0' ? strtoull(menu->edit_text, NULL, menu->edit_hex ? 16 : 10) : 0;
    menu->edit_hex = !menu->edit_hex;
    if (menu->edit_text[0] != '\0') {
        snprintf(menu->edit_text, sizeof(menu->edit_text), menu->edit_hex ? "%llX" : "%llu", value);
    }
    menu->edit_key = 0;
}

static void edit_press(OverlayConsoleMenu *menu, int index) {
    const char* const* keys;
    int columns;
    int count = overlay_registry_edit_keys(menu, &keys, &columns);
    if (index < 0 || index >= count) {
        return;
    }
    menu->edit_key = index;
    menu->edit_error = NULL;
    const char* key = keys[index];
    char* target = edit_target(menu);
    size_t length = strlen(target);
    if (strcmp(key, "←") == 0) {
        edit_erase(menu);
        return;
    }
    if (strcmp(key, "CLR") == 0) {
        target[0] = '\0';
        return;
    }
    if (strcmp(key, "Aa") == 0) {
        menu->edit_shift = !menu->edit_shift;
        return;
    }
    const char* add = strcmp(key, "SPACE") == 0 ? " " : key;
    char upper[2] = { 0, 0 };
    if (menu->edit_shift && add[0] >= 'a' && add[0] <= 'z' && add[1] == '\0') {
        upper[0] = (char)(add[0] - 'a' + 'A');
        add = upper;
    }
    size_t limit = edit_number_grid(menu) ? (menu->edit_hex ? (menu->edit_type == REGISTRY_REG_DWORD ? 8 : 16) : 20) : REG_TEXT_MAX;
    if (length + strlen(add) <= limit && length + strlen(add) < CARAFE_REG_NAME) {
        snprintf(target + length, CARAFE_REG_NAME - length, "%s", add);
    }
}

static void edit_set_type(OverlayConsoleMenu *menu, uint32_t type) {
    if (menu->edit_type != type) {
        menu->edit_type = type;
        menu->edit_text[0] = '\0';
        menu->edit_hex = false;
    }
}

static void open_editor(OverlayConsoleMenu *menu, const CarafeRegEntry *entry)
{
    menu->edit = true;
    menu->edit_new = !entry;
    menu->edit_field = entry ? 2 : 0;
    menu->edit_key = 0;
    menu->edit_error = NULL;
    menu->edit_hex = menu->edit_shift = false;
    menu->edit_type = entry ? entry->type : REGISTRY_REG_DWORD;
    snprintf(menu->edit_name, sizeof(menu->edit_name), "%s", entry ? entry->name : "");
    menu->edit_text[0] = '\0';
    if (entry)
        overlay_registry_format(entry->type, entry->data, entry->size, menu->edit_text, sizeof(menu->edit_text));
}

static RuntimeStatus commit_editor(OverlayConsoleMenu *menu)
{
    const RegStrings *strings = overlay_menu_registry_strings(menu);
    if (menu->edit_new && !*menu->edit_name) {
        menu->edit_error = strings->name_needed;
        return RUNTIME_STATUS_OK;
    }
    if (menu->edit_new) {
        for (int index = 0; index < menu->reg_count; ++index)
            if (!menu->reg_entries[index].key && strcasecmp(menu->edit_name, menu->reg_entries[index].name) == 0)
                return RUNTIME_STATUS_ALREADY_EXISTS;
    }
    uint8_t bytes[CARAFE_REG_DATA];
    size_t size;
    if (overlay_registry_number(menu->edit_type)) {
        char *end;
        errno = 0;
        unsigned long long value = strtoull(menu->edit_text, &end, menu->edit_hex ? 16 : 10);
        if (errno || *end || (menu->edit_type == REGISTRY_REG_DWORD && value > UINT32_MAX)) {
            menu->edit_error = strings->too_big;
            return RUNTIME_STATUS_OK;
        }
        size = menu->edit_type == REGISTRY_REG_DWORD ? 4 : 8;
        for (size_t index = 0; index < size; ++index)
            bytes[index] = (uint8_t)(value >> (index * 8));
    } else {
        size = overlay_registry_string_bytes(menu->edit_text, bytes, sizeof(bytes));
        if (!size)
            return RUNTIME_STATUS_LIMIT_REACHED;
    }
    RuntimeStatus status = overlay_registry_stage(menu, menu->edit_name, menu->edit_type, bytes, size, false);
    if (status == RUNTIME_STATUS_OK)
        menu->edit = false;
    return status;
}

static RuntimeStatus editor_input(OverlayConsoleMenu *menu, OverlayMenuCommand command)
{
    const char *const *labels;
    int columns;
    int count = overlay_registry_edit_keys(menu, &labels, &columns);
    int focus = menu->edit_key;
    switch (command) {
    case OVERLAY_MENU_CANCEL: menu->edit = false; break;
    case OVERLAY_MENU_RESTART_COMMAND: return commit_editor(menu);
    case OVERLAY_MENU_EDIT_COMMAND: edit_erase(menu); break;
    case OVERLAY_MENU_RESET: edit_toggle_base(menu); break;
    case OVERLAY_MENU_PREVIOUS_TAB:
    case OVERLAY_MENU_NEXT_TAB:
        if (menu->edit_new) {
            menu->edit_field = (menu->edit_field + (command == OVERLAY_MENU_NEXT_TAB ? 1 : 2)) % 3;
            menu->edit_key = 0;
        }
        return RUNTIME_STATUS_OK;
    case OVERLAY_MENU_CONFIRM:
        if (overlay_registry_edit_on_type(menu))
            edit_set_type(menu, overlay_registry_number(menu->edit_type) ? REGISTRY_REG_SZ : REGISTRY_REG_DWORD);
        else
            edit_press(menu, focus);
        break;
    case OVERLAY_MENU_PREVIOUS_VALUE: focus -= 1; break;
    case OVERLAY_MENU_NEXT_VALUE: focus += 1; break;
    case OVERLAY_MENU_UP: focus -= columns; break;
    case OVERLAY_MENU_DOWN: focus += columns; break;
    default: break;
    }
    if (focus >= 0 && focus < count)
        menu->edit_key = focus;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus overlay_registry_input(OverlayConsoleMenu *menu, OverlayMenuCommand command)
{
    if (menu->edit)
        return editor_input(menu, command);
    if (command == OVERLAY_MENU_CANCEL)
        return overlay_registry_ascend(menu);
    int count = menu->reg_hive < 0 ? 2 : menu->reg_count;
    if (menu->reg_focus >= count)
        menu->reg_focus = count > 0 ? count - 1 : 0;
    if (count && command == OVERLAY_MENU_UP)
        menu->reg_focus = (menu->reg_focus + count - 1) % count;
    if (count && command == OVERLAY_MENU_DOWN)
        menu->reg_focus = (menu->reg_focus + 1) % count;
    bool armed = menu->reg_armed;
    menu->reg_armed = false;
    if (menu->reg_hive < 0)
        return command == OVERLAY_MENU_CONFIRM ? overlay_registry_descend(menu, NULL, menu->reg_focus) :
            RUNTIME_STATUS_OK;
    if (command == OVERLAY_MENU_EDIT_COMMAND) {
        open_editor(menu, NULL);
        return RUNTIME_STATUS_OK;
    }
    if (!count)
        return RUNTIME_STATUS_OK;
    const CarafeRegEntry *entry = &menu->reg_entries[menu->reg_focus];
    if (command == OVERLAY_MENU_CONFIRM) {
        if (entry->state == CarafeRegDeleted)
            return overlay_registry_remove_pending(menu, entry);
        if (entry->key)
            return overlay_registry_descend(menu, entry, menu->reg_hive);
        if (overlay_registry_editable(entry))
            open_editor(menu, entry);
    } else if (command == OVERLAY_MENU_RESET) {
        return overlay_registry_remove_pending(menu, entry);
    } else if (command == OVERLAY_MENU_REMOVE) {
        if (armed) {
            if (entry->state == CarafeRegAdded || entry->state == CarafeRegDeleted)
                return overlay_registry_remove_pending(menu, entry);
            if (entry->key)
                return overlay_registry_stage_key_removal(menu, entry);
            return overlay_registry_stage(menu, entry->name, entry->type, NULL, 0, true);
        }
        menu->reg_armed = true;
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus overlay_registry_touch(OverlayConsoleMenu *menu, int kind, int value)
{
    if (kind == HitRegKey && menu->edit) {
        if (!overlay_registry_edit_on_type(menu))
            edit_press(menu, value);
    } else if (kind == HitRegField && menu->edit) {
        if (value == 3)
            edit_toggle_base(menu);
        else if (menu->edit_field == 1 && value == 1)
            edit_set_type(menu, overlay_registry_number(menu->edit_type) ? REGISTRY_REG_SZ : REGISTRY_REG_DWORD);
        else {
            menu->edit_field = value;
            menu->edit_key = 0;
        }
    } else if (kind == HitRegRow && menu->reg && !menu->edit) {
        if (menu->reg_focus == value)
            return overlay_registry_input(menu, OVERLAY_MENU_CONFIRM);
        menu->reg_focus = value;
        menu->reg_armed = false;
    }
    return RUNTIME_STATUS_OK;
}
