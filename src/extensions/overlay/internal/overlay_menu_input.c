#include "overlay_menu_view.h"

#include <string.h>

static int cycle(int value, int direction, int count)
{
    return count > 0 ? (value + count + direction) % count : 0;
}

static void switch_tab(OverlayConsoleMenu *menu, int direction)
{
    if (menu->group >= 0) {
        const CarafeGroup *group = &menu->catalog->groups[menu->group];
        menu->page = cycle(menu->page, direction, group->page_count);
        menu->group_focus = menu->group_scroll = 0;
    } else {
        menu->tab = cycle(menu->tab, direction, overlay_menu_tab_count(menu));
        menu->focus = menu->scroll = 0;
        menu->pad_focus = STRIP_MAX;
    }
    menu->reset_armed = false;
}

static RuntimeStatus step_setting(OverlayConsoleMenu *menu, int index, int direction)
{
    CarafeSetting *setting = &menu->catalog->settings[index];
    if (!overlay_menu_setting_active(menu, setting) || setting->value_count == 0)
        return RUNTIME_STATUS_OK;
    int previous = setting->current < 0 ? overlay_menu_default_index(setting) : setting->current;
    return overlay_menu_store_setting(menu, setting, cycle(previous, direction, setting->value_count));
}

static RuntimeStatus reset_setting(OverlayConsoleMenu *menu, int index)
{
    CarafeSetting *setting = &menu->catalog->settings[index];
    if (!overlay_menu_setting_active(menu, setting) || setting->value_count == 0)
        return RUNTIME_STATUS_OK;
    return overlay_menu_store_setting(menu, setting, overlay_menu_default_index(setting));
}

static RuntimeStatus activate_item(OverlayConsoleMenu *menu, const Item *item, int direction, bool confirm)
{
    if (item->kind != ItemReset)
        menu->reset_armed = false;
    switch (item->kind) {
    case ItemSetting:
        return step_setting(menu, item->index, direction);
    case ItemGroup:
        if (confirm) {
            menu->group = item->index;
            menu->page = menu->group_focus = menu->group_scroll = 0;
        }
        break;
    case ItemPreset: {
        const CarafeSection *section = overlay_menu_tab_section(menu, menu->tab);
        int current = overlay_menu_preset_current(menu->catalog, section);
        int next = current < 0 && direction < 0 ? section->preset_count - 1 :
            cycle(current, direction, section->preset_count);
        return overlay_menu_preset_apply(menu, &section->presets[next]);
    }
    case ItemReset:
        if (confirm) {
            bool armed = menu->reset_armed;
            menu->reset_armed = !armed;
            if (armed)
                return overlay_menu_restore(menu, true);
        }
        break;
    case ItemSuggest:
        if (confirm) {
            const CarafeSuggest *suggestion = &menu->catalog->suggests[item->index];
            return overlay_menu_store_setting(menu, &menu->catalog->settings[suggestion->setting], item->value);
        }
        break;
    case ItemRegistry:
        return confirm ? overlay_registry_open(menu) : RUNTIME_STATUS_OK;
    }
    return RUNTIME_STATUS_OK;
}

static void open_picker(OverlayConsoleMenu *menu, int source)
{
    menu->picker_source = source;
    menu->picker_pad = !overlay_menu_keyboard_mode(menu);
    menu->picker_chord = *overlay_menu_chord(menu, source, menu->picker_pad);
    menu->picker = overlay_menu_picker_count(menu) > 0;
    menu->picker_focus = 0;
}

static RuntimeStatus finish_picker(OverlayConsoleMenu *menu)
{
    RuntimeStatus status = overlay_menu_store_binding(menu);
    if (status == RUNTIME_STATUS_OK)
        menu->picker = false;
    return status;
}

static RuntimeStatus select_binding(OverlayConsoleMenu *menu)
{
    unsigned code = overlay_menu_picker_code(menu, menu->picker_focus);
    enum { LAST_KEYBOARD_MOUSE_CODE = 0x10c };
    unsigned limit = menu->picker_pad ? CARAFE_CONFIG_MAX_CONTROLLER_BINDINGS : LAST_KEYBOARD_MOUSE_CODE;
    if (!code || code > limit)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    CarafeChord *chord = &menu->picker_chord;
    if (menu->picker_pad) {
        chord->count = 1;
        chord->code[0] = (uint16_t)code;
        return finish_picker(menu);
    }
    for (int index = 0; index < chord->count; ++index) {
        if (chord->code[index] == code) {
            --chord->count;
            memmove(&chord->code[index], &chord->code[index + 1],
                    (size_t)(chord->count - index) * sizeof(*chord->code));
            return RUNTIME_STATUS_OK;
        }
    }
    if (chord->count < CARAFE_CHORD_MAX)
        chord->code[chord->count++] = (uint16_t)code;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus picker_input(OverlayConsoleMenu *menu, OverlayMenuCommand command)
{
    int columns = menu->picker_pad ? 4 : 8;
    int count = overlay_menu_picker_count(menu);
    int focus = menu->picker_focus;
    switch (command) {
    case OVERLAY_MENU_CANCEL: menu->picker = false; break;
    case OVERLAY_MENU_RESTART_COMMAND: return finish_picker(menu);
    case OVERLAY_MENU_RESET: menu->picker_chord.count = 0; break;
    case OVERLAY_MENU_CONFIRM: return select_binding(menu);
    case OVERLAY_MENU_PREVIOUS_VALUE: focus -= 1; break;
    case OVERLAY_MENU_NEXT_VALUE: focus += 1; break;
    case OVERLAY_MENU_UP: focus -= columns; break;
    case OVERLAY_MENU_DOWN: focus += columns; break;
    default: break;
    }
    if (focus >= 0 && focus < count)
        menu->picker_focus = focus;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus controls_input(OverlayConsoleMenu *menu, OverlayMenuCommand command)
{
    int strip[STRIP_MAX];
    int strips = overlay_menu_strip_items(menu, strip);
    if (menu->pad_focus < STRIP_MAX && strips > 0) {
        int position = menu->pad_focus < strips ? menu->pad_focus : strips - 1;
        switch (command) {
        case OVERLAY_MENU_PREVIOUS_VALUE: menu->pad_focus = position > 0 ? position - 1 : position; break;
        case OVERLAY_MENU_NEXT_VALUE: menu->pad_focus = position + 1 < strips ? position + 1 : position; break;
        case OVERLAY_MENU_DOWN: menu->pad_focus = STRIP_MAX; break;
        case OVERLAY_MENU_CONFIRM: return step_setting(menu, strip[position], 1);
        case OVERLAY_MENU_RESET: return reset_setting(menu, strip[position]);
        default: break;
        }
        return RUNTIME_STATUS_OK;
    }
    int sources[2][16];
    int length[] = {overlay_menu_column_sources(0, sources[0]), overlay_menu_column_sources(1, sources[1])};
    int ordinal = menu->pad_focus > STRIP_MAX ? menu->pad_focus - STRIP_MAX : 0;
    int column = ordinal >= length[0];
    int position = ordinal - (column ? length[0] : 0);
    switch (command) {
    case OVERLAY_MENU_UP:
        if (position == 0) {
            menu->pad_focus = strips > 0 ? 0 : STRIP_MAX;
            return RUNTIME_STATUS_OK;
        }
        --position;
        break;
    case OVERLAY_MENU_DOWN: ++position; break;
    case OVERLAY_MENU_PREVIOUS_VALUE: column = 0; break;
    case OVERLAY_MENU_NEXT_VALUE: column = 1; break;
    case OVERLAY_MENU_CONFIRM: open_picker(menu, sources[column][position]); break;
    default: break;
    }
    if (position >= length[column])
        position = length[column] - 1;
    menu->pad_focus = STRIP_MAX + (column ? length[0] : 0) + position;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus list_input(OverlayConsoleMenu *menu, OverlayMenuCommand command)
{
    Item items[MAX_ITEMS];
    int count = overlay_menu_build_items(menu, items);
    int *focus = overlay_menu_focus(menu);
    if (!count)
        return RUNTIME_STATUS_OK;
    if (*focus >= count)
        *focus = count - 1;
    Item *item = &items[*focus];
    switch (command) {
    case OVERLAY_MENU_UP: *focus = cycle(*focus, -1, count); break;
    case OVERLAY_MENU_DOWN: *focus = cycle(*focus, 1, count); break;
    case OVERLAY_MENU_CONFIRM: return activate_item(menu, item, 1, true);
    case OVERLAY_MENU_PREVIOUS_VALUE: return activate_item(menu, item, -1, false);
    case OVERLAY_MENU_NEXT_VALUE: return activate_item(menu, item, 1, false);
    case OVERLAY_MENU_RESET:
        if (item->kind == ItemSetting)
            return reset_setting(menu, item->index);
        break;
    default: break;
    }
    menu->reset_armed = false;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus confirm_input(OverlayConsoleMenu *menu, OverlayMenuCommand command, OverlayMenuAction *action)
{
    switch (command) {
    case OVERLAY_MENU_CANCEL: menu->confirm = false; break;
    case OVERLAY_MENU_TRIAL_TOGGLE: menu->trial = !menu->trial; break;
    case OVERLAY_MENU_PREVIOUS_VALUE:
        if (menu->confirm_focus > 0)
            --menu->confirm_focus;
        break;
    case OVERLAY_MENU_NEXT_VALUE:
        if (menu->confirm_focus < 2)
            ++menu->confirm_focus;
        break;
    case OVERLAY_MENU_CONFIRM:
        menu->confirm = false;
        if (menu->confirm_focus == 0)
            *action = menu->trial ? OVERLAY_MENU_TRIAL_RESTART : OVERLAY_MENU_RESTART;
        else if (menu->confirm_focus == 1)
            *action = OVERLAY_MENU_DEFER;
        else
            return overlay_menu_restore(menu, false);
        break;
    default: break;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus menu_input(OverlayConsoleMenu *menu, OverlayMenuCommand command, OverlayMenuAction *action)
{
    if (command == OVERLAY_MENU_DISCARD_COMMAND) {
        *action = OVERLAY_MENU_DISCARD;
        return RUNTIME_STATUS_OK;
    }
    if (menu->confirm)
        return confirm_input(menu, command, action);
    if (menu->picker)
        return picker_input(menu, command);
    if (menu->reg && command != OVERLAY_MENU_RESTART_COMMAND)
        return overlay_registry_input(menu, command);
    if (menu->edit)
        return overlay_registry_input(menu, command);
    switch (command) {
    case OVERLAY_MENU_CANCEL:
        if (menu->group >= 0)
            menu->group = -1;
        else
            *action = menu->restart_available ? OVERLAY_MENU_DISCARD : OVERLAY_MENU_APPLY;
        break;
    case OVERLAY_MENU_RESTART_COMMAND:
        if (menu->restart_available) {
            if (menu->failure != CarafeKindNone)
                *action = OVERLAY_MENU_RESTART;
            else if (overlay_menu_pending_count(menu) > 0) {
                menu->confirm = true;
                menu->confirm_focus = 0;
            }
        }
        break;
    case OVERLAY_MENU_PREVIOUS_TAB: switch_tab(menu, -1); break;
    case OVERLAY_MENU_NEXT_TAB: switch_tab(menu, 1); break;
    default:
        if (menu->group < 0 && overlay_menu_tab_is_controls(menu))
            return controls_input(menu, command);
        return list_input(menu, command);
    }
    return RUNTIME_STATUS_OK;
}

typedef struct MenuInputView {
    uint32_t generation;
    int navigation[25];
    CarafeChord chord;
    const char *edit_error;
    char edit_name[CARAFE_REG_NAME];
    char edit_text[CARAFE_REG_NAME];
} MenuInputView;

static MenuInputView input_view(const OverlayConsoleMenu *menu)
{
    MenuInputView view = {
        .generation = menu->generation,
        .navigation = {menu->tab, menu->focus, menu->scroll, menu->group, menu->page, menu->group_focus,
            menu->group_scroll, menu->pad_focus, menu->picker, menu->picker_focus, menu->confirm,
            menu->confirm_focus, menu->trial, menu->reset_armed, menu->reg, menu->reg_focus, menu->reg_scroll,
            menu->reg_armed, menu->reg_hive, menu->edit, menu->edit_field, menu->edit_key, menu->edit_hex,
            menu->edit_shift, (int)menu->edit_type},
    };
    if (menu->picker)
        view.chord = menu->picker_chord;
    if (menu->edit) {
        view.edit_error = menu->edit_error;
        strcpy(view.edit_name, menu->edit_name);
        strcpy(view.edit_text, menu->edit_text);
    }
    return view;
}

static bool input_view_changed(const OverlayConsoleMenu *menu, const MenuInputView *before)
{
    const MenuInputView after = input_view(menu);
    return memcmp(before->navigation, after.navigation, sizeof(after.navigation)) != 0 ||
        before->chord.count != after.chord.count ||
        memcmp(before->chord.code, after.chord.code, (size_t)after.chord.count * sizeof(*after.chord.code)) != 0 ||
        before->edit_error != after.edit_error || strcmp(before->edit_name, after.edit_name) != 0 ||
        strcmp(before->edit_text, after.edit_text) != 0;
}

static RuntimeStatus report_input(OverlayConsoleMenu *menu, const MenuInputView *before, RuntimeStatus status,
                                  OverlayMenuAction *action)
{
    if (status == RUNTIME_STATUS_OK && *action == OVERLAY_MENU_CONTINUE && menu->changed_live && menu->restart_available)
        *action = OVERLAY_MENU_LIVE_CHANGE;
    if (menu->generation != before->generation || input_view_changed(menu, before)) {
        menu->generation = before->generation + 1;
        menu->hit_count = 0;
    }
    return status;
}

RuntimeStatus overlay_console_menu_input(OverlayConsoleMenu *menu, OverlayMenuCommand command,
                                          OverlayMenuAction *action)
{
    *action = OVERLAY_MENU_CONTINUE;
    menu->changed_live = false;
    const MenuInputView before = input_view(menu);
    RuntimeStatus status = menu_input(menu, command, action);
    return report_input(menu, &before, status, action);
}

static RuntimeStatus touch_button(OverlayConsoleMenu *menu, int button, OverlayMenuAction *action)
{
    switch (button) {
    case ButtonGame: *action = menu->restart_available ? OVERLAY_MENU_DISCARD : OVERLAY_MENU_APPLY; break;
    case ButtonBack: return menu_input(menu, OVERLAY_MENU_CANCEL, action);
    case ButtonRestart: return menu_input(menu, OVERLAY_MENU_RESTART_COMMAND, action);
    case ButtonDone: return finish_picker(menu);
    case ButtonClear: menu->picker_chord.count = 0; break;
    case ButtonEditDone:
        return overlay_registry_input(menu, OVERLAY_MENU_RESTART_COMMAND);
    case ButtonEditCancel:
        return overlay_registry_input(menu, OVERLAY_MENU_CANCEL);
    case ButtonTrial: menu->trial = !menu->trial; break;
    case ButtonConfirm:
    case ButtonLater:
    case ButtonUndo:
        menu->confirm_focus = button == ButtonConfirm ? 0 : button == ButtonLater ? 1 : 2;
        return confirm_input(menu, OVERLAY_MENU_CONFIRM, action);
    default: break;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus tap(OverlayConsoleMenu *menu, Hit hit, OverlayMenuAction *action)
{
    switch (hit.kind) {
    case HitTab:
        menu->tab = hit.value;
        menu->focus = menu->scroll = 0;
        menu->pad_focus = STRIP_MAX;
        break;
    case HitPage:
        menu->page = hit.value;
        menu->group_focus = menu->group_scroll = 0;
        break;
    case HitRow: {
        int *focus = overlay_menu_focus(menu);
        if (*focus == hit.value)
            return list_input(menu, OVERLAY_MENU_CONFIRM);
        *focus = hit.value;
        menu->reset_armed = false;
        break;
    }
    case HitStrip:
        if (menu->pad_focus == hit.value)
            return controls_input(menu, OVERLAY_MENU_CONFIRM);
        menu->pad_focus = hit.value;
        break;
    case HitSource:
        menu->pad_focus = hit.value;
        return controls_input(menu, OVERLAY_MENU_CONFIRM);
    case HitKey:
        menu->picker_focus = hit.value;
        return select_binding(menu);
    case HitRegRow:
    case HitRegKey:
    case HitRegField:
        return overlay_registry_touch(menu, hit.kind, hit.value);
    case HitButton:
        return touch_button(menu, hit.value, action);
    default: break;
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus overlay_console_menu_touch(OverlayConsoleMenu *menu, int x, int y, OverlayMenuAction *action)
{
    *action = OVERLAY_MENU_CONTINUE;
    if (menu->hit_count == 0)
        return RUNTIME_STATUS_NOT_FOUND;
    float local_x = ((float)x - menu->origin_x) / menu->scale;
    float local_y = ((float)y - menu->origin_y) / menu->scale;
    for (int index = menu->hit_count - 1; index >= 0; --index) {
        Hit hit = menu->hits[index];
        if (local_x >= hit.x && local_x < hit.x + hit.w && local_y >= hit.y && local_y < hit.y + hit.h) {
            menu->changed_live = false;
            const MenuInputView before = input_view(menu);
            RuntimeStatus status = tap(menu, hit, action);
            return report_input(menu, &before, status, action);
        }
    }
    return RUNTIME_STATUS_NOT_FOUND;
}

RuntimeStatus overlay_console_menu_pad(OverlayConsoleMenu *menu, unsigned held, int stick_x, int stick_y,
                                         uint64_t now_ns, OverlayMenuAction *action)
{
    enum { STICK_DEADZONE = 16000, REPEAT_FIRST_NS = 380000000, REPEAT_NEXT_NS = 110000000 };
    const unsigned direction_mask = OVERLAY_MENU_PAD_UP | OVERLAY_MENU_PAD_DOWN |
        OVERLAY_MENU_PAD_LEFT | OVERLAY_MENU_PAD_RIGHT;
    const unsigned close_chord = OVERLAY_MENU_PAD_L | OVERLAY_MENU_PAD_R |
        OVERLAY_MENU_PAD_MINUS | OVERLAY_MENU_PAD_PLUS;
    if (stick_x > STICK_DEADZONE)
        held |= OVERLAY_MENU_PAD_RIGHT;
    else if (stick_x < -STICK_DEADZONE)
        held |= OVERLAY_MENU_PAD_LEFT;
    if (stick_y > STICK_DEADZONE)
        held |= OVERLAY_MENU_PAD_UP;
    else if (stick_y < -STICK_DEADZONE)
        held |= OVERLAY_MENU_PAD_DOWN;
    *action = OVERLAY_MENU_CONTINUE;
    unsigned pressed = held & ~menu->pad_held;
    bool close = (held & close_chord) == close_chord && (menu->pad_held & close_chord) != close_chord;
    menu->pad_held = held;
    if (close) {
        *action = menu->restart_available ? OVERLAY_MENU_DISCARD : OVERLAY_MENU_APPLY;
        return RUNTIME_STATUS_OK;
    }
    unsigned directions = held & direction_mask;
    unsigned repeat = directions & (0u - directions);
    if (repeat != menu->pad_repeating) {
        menu->pad_repeating = repeat;
        menu->pad_repeat_at = now_ns + REPEAT_FIRST_NS;
    } else if (repeat && now_ns >= menu->pad_repeat_at) {
        pressed |= repeat;
        menu->pad_repeat_at = now_ns + REPEAT_NEXT_NS;
    }
    static const struct {
        unsigned button;
        OverlayMenuCommand command;
    } controls[] = {
        {OVERLAY_MENU_PAD_B, OVERLAY_MENU_CANCEL}, {OVERLAY_MENU_PAD_PLUS, OVERLAY_MENU_RESTART_COMMAND},
        {OVERLAY_MENU_PAD_L, OVERLAY_MENU_PREVIOUS_TAB}, {OVERLAY_MENU_PAD_R, OVERLAY_MENU_NEXT_TAB},
        {OVERLAY_MENU_PAD_UP, OVERLAY_MENU_UP}, {OVERLAY_MENU_PAD_DOWN, OVERLAY_MENU_DOWN},
        {OVERLAY_MENU_PAD_LEFT, OVERLAY_MENU_PREVIOUS_VALUE}, {OVERLAY_MENU_PAD_RIGHT, OVERLAY_MENU_NEXT_VALUE},
        {OVERLAY_MENU_PAD_A, OVERLAY_MENU_CONFIRM}, {OVERLAY_MENU_PAD_Y, OVERLAY_MENU_RESET},
        {OVERLAY_MENU_PAD_X, OVERLAY_MENU_EDIT_COMMAND}, {OVERLAY_MENU_PAD_MINUS, OVERLAY_MENU_REMOVE},
    };
    for (size_t index = 0; index < sizeof(controls) / sizeof(*controls); ++index) {
        if (pressed & controls[index].button) {
            OverlayMenuCommand command = controls[index].command;
            if (menu->confirm && command == OVERLAY_MENU_EDIT_COMMAND)
                command = OVERLAY_MENU_TRIAL_TOGGLE;
            return overlay_console_menu_input(menu, command, action);
        }
    }
    return RUNTIME_STATUS_OK;
}
