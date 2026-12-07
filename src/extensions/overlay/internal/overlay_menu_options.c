#include "overlay_menu_view.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int overlay_ui_format_lines(OverlayCanvas *canvas, const char *text, const OverlayTextStyle *style, int width,
                            char *lines);

static const char* item_name(OverlayConsoleMenu *menu, const Item* item) {
    switch (item->kind) {
    case ItemSetting:
        return overlay_menu_pick(menu, menu->catalog->settings[item->index].name);
    case ItemGroup:
        return overlay_menu_pick(menu, menu->catalog->groups[item->index].name);
    case ItemPreset:
        return overlay_menu_strings(menu)->preset;
    case ItemReset:
        return overlay_menu_strings(menu)->reset_all;
    case ItemSuggest:
        return overlay_menu_pick(menu, menu->catalog->settings[menu->catalog->suggests[item->index].setting].name);
    case ItemRegistry:
        return overlay_menu_registry_strings(menu)->title;
    }
    return "";
}

static void item_value(OverlayConsoleMenu *menu, const Item* item, char* out, size_t size) {
    out[0] = '\0';
    switch (item->kind) {
    case ItemSetting:
        snprintf(out, size, "%s", overlay_menu_value_label(menu, &menu->catalog->settings[item->index]));
        break;
    case ItemGroup:
        snprintf(out, size, "›");
        break;
    case ItemPreset: {
        const CarafeSection* section = overlay_menu_tab_section(menu, menu->tab);
        int current = section != NULL ? overlay_menu_preset_current(menu->catalog, section) : -1;
        snprintf(out, size, "%s", current >= 0 ? overlay_menu_pick(menu, section->presets[current].name) : overlay_menu_strings(menu)->custom);
        break;
    }
    case ItemReset:
    case ItemRegistry:
        snprintf(out, size, "›");
        break;
    case ItemSuggest:
        snprintf(out, size, "%s", overlay_menu_value_label(menu, &menu->catalog->settings[menu->catalog->suggests[item->index].setting]));
        break;
    }
}

static bool item_changed(OverlayConsoleMenu *menu, const Item* item) {
    if (item->kind == ItemSetting || item->kind == ItemSuggest) {
        int index = item->kind == ItemSetting ? item->index : menu->catalog->suggests[item->index].setting;
        const CarafeSetting* setting = &menu->catalog->settings[index];
        return setting->current != overlay_menu_default_index(setting);
    }
    return false;
}

static bool item_dimmed(OverlayConsoleMenu *menu, const Item* item) {
    if (item->kind == ItemSetting) {
        return !overlay_menu_setting_active(menu, &menu->catalog->settings[item->index]);
    }
    return false;
}

static void draw_row(OverlayConsoleMenu *menu, OverlayCanvas *canvas, int index, const Item* item, int y, bool focused) {
    char value[TEXT_SIZE];
    item_value(menu, item, value, sizeof(value));
    bool dim = item_dimmed(menu, item);
    if (focused) {
        overlay_ui_focus(canvas, LIST_X, y, LIST_W, ROW_H, 14);
    }
    uint32_t ink = focused ? OVERLAY_UI_PRIMARY_INK : dim ? OVERLAY_UI_DIM : OVERLAY_UI_VALUE;
    if (item_changed(menu, item)) {
        overlay_ui_circle(canvas, LIST_X + 18, y + ROW_H / 2, 4, OVERLAY_UI_FOCUS, 255);
    }
    int value_w = overlay_ui_text_width(canvas, value, 16, OVERLAY_FONT_BOLD);
    OverlayTextStyle name = { 16, OVERLAY_FONT_REGULAR, ROW_H, ink, false };
    overlay_ui_line(canvas, item_name(menu, item), &name, LIST_X + 32, y, 0);
    OverlayTextStyle val = { 16, OVERLAY_FONT_BOLD, ROW_H, focused ? OVERLAY_UI_PRIMARY_INK : dim ? OVERLAY_UI_DIM
                                                                                         : OVERLAY_UI_INK,
        false };
    overlay_ui_line(canvas, value, &val, LIST_X + LIST_W - 16 - value_w, y, 0);
    overlay_menu_add_hit(menu, HitRow, index, LIST_X, y, LIST_W, ROW_H);
}

static void draw_setting_card(OverlayConsoleMenu *menu, OverlayCanvas *canvas, const CarafeSetting* setting, const char* why, int top, int bottom) {
    const MenuStrings * s = overlay_menu_strings(menu);
    int x = CARD_X + 30;
    int width = CARD_W - 60;
    OverlayTextStyle title = { 24, OVERLAY_FONT_HEAVY, 29, OVERLAY_UI_INK, false };
    int y = overlay_ui_wrap(canvas, overlay_menu_pick(menu, setting->name), &title, x, top + 26, width) + 8;
    OverlayTextStyle body = { 16, OVERLAY_FONT_REGULAR, 24, OVERLAY_UI_TEXT, false };
    if (why != NULL && why[0] != '\0') {
        OverlayTextStyle reason = { 16, OVERLAY_FONT_BOLD, 24, OVERLAY_UI_CHIP, false };
        y = overlay_ui_wrap(canvas, why, &reason, x, y, width) + 4;
    }
    y = overlay_ui_wrap(canvas, overlay_menu_pick(menu, setting->hint), &body, x, y, width);
    if (!overlay_menu_setting_active(menu, setting)) {
        OverlayTextStyle off = { 16, OVERLAY_FONT_REGULAR, 24, OVERLAY_UI_LABEL, false };
        y = overlay_ui_wrap(canvas, s->inactive, &off, x, y, width);
    }
    y += 10;
    int def = overlay_menu_default_index(setting);
    int limit = bottom - 64;
    for (int i = 0; i < setting->value_count && y + 34 <= limit; i++) {
        bool current = i == setting->current;
        if (current) {
            overlay_ui_round(canvas, x - 4, y, width + 8, 32, 10, OVERLAY_UI_FOCUS, 41);
            overlay_ui_ring(canvas, x + 10, y + 16, 8, 5, OVERLAY_UI_FOCUS, 255);
        } else {
            overlay_ui_ring(canvas, x + 10, y + 16, 8, 2, OVERLAY_UI_DIM, 255);
        }
        OverlayTextStyle option = { 15, current ? OVERLAY_FONT_BOLD : OVERLAY_FONT_REGULAR, 32,
            current ? OVERLAY_UI_INK : OVERLAY_UI_TEXT, false };
        const char* label = overlay_menu_pick(menu, setting->values[i].label);
        overlay_ui_line(canvas, label, &option, x + 28, y, 0);
        if (i == def) {
            int w = overlay_ui_text_width(canvas, s->default_mark, 12, OVERLAY_FONT_REGULAR);
            overlay_ui_text(canvas, s->default_mark, 12, OVERLAY_FONT_REGULAR, x + width - w, y + 8, OVERLAY_UI_CHIP);
        }
        y += 34;
    }
    const char* mode = setting->now ? s->now : (menu->failure != CarafeKindNone) ? s->after_restart_error : s->after_restart;
    uint32_t color = setting->now ? OVERLAY_UI_LIVE : OVERLAY_UI_RESTART;
    OverlayTextStyle mode_style = { 14, OVERLAY_FONT_REGULAR, 20, color, false };
    char local_lines[2 * TEXT_SIZE + 1];
    size_t capacity = 2 * strlen(mode) + 1;
    char *lines = capacity <= sizeof(local_lines) ? local_lines : malloc(capacity);
    if (!lines)
        return;
    int text_height = overlay_ui_format_lines(canvas, mode, &mode_style, width - 28, lines);
    int panel_top = bottom - 26 - text_height - 16;
    overlay_ui_round(canvas, x - 4, panel_top, width + 8, text_height + 16, 12, color, 30);
    const char *line = lines;
    for (int offset = 0; offset < text_height; offset += mode_style.line_height) {
        overlay_ui_line(canvas, line, &mode_style, x + 10, panel_top + 8 + offset, width - 28);
        line += strlen(line) + 1;
    }
    if (lines != local_lines)
        free(lines);
}

static void draw_card(OverlayConsoleMenu *menu, OverlayCanvas *canvas, const Item* item, int top) {
    int bottom = LIST_BOTTOM;
    overlay_ui_round(canvas, CARD_X, top, CARD_W, bottom - top, 24, OVERLAY_UI_PANEL, 128);
    overlay_ui_stroke(canvas, CARD_X, top, CARD_W, bottom - top, 24, 1, OVERLAY_UI_WHITE, 20);
    if (item == NULL) {
        return;
    }
    const MenuStrings * s = overlay_menu_strings(menu);
    int x = CARD_X + 30;
    int width = CARD_W - 60;
    if (item->kind == ItemSetting) {
        draw_setting_card(menu, canvas, &menu->catalog->settings[item->index], NULL, top, bottom);
        return;
    }
    if (item->kind == ItemSuggest) {
        const CarafeSuggest* suggest = &menu->catalog->suggests[item->index];
        draw_setting_card(menu, canvas, &menu->catalog->settings[suggest->setting], overlay_menu_pick(menu, suggest->why), top, bottom);
        return;
    }
    OverlayTextStyle title = { 24, OVERLAY_FONT_HEAVY, 29, OVERLAY_UI_INK, false };
    OverlayTextStyle body = { 16, OVERLAY_FONT_REGULAR, 24, OVERLAY_UI_TEXT, false };
    int y = overlay_ui_wrap(canvas, item_name(menu, item), &title, x, top + 26, width) + 8;
    if (item->kind == ItemPreset) {
        const CarafeSection* section = overlay_menu_tab_section(menu, menu->tab);
        y = overlay_ui_wrap(canvas, s->preset_hint, &body, x, y, width) + 10;
        int current = overlay_menu_preset_current(menu->catalog, section);
        for (int i = 0; i < section->preset_count; i++) {
            bool on = i == current;
            if (on) {
                overlay_ui_round(canvas, x - 4, y, width + 8, 32, 10, OVERLAY_UI_FOCUS, 41);
            }
            overlay_ui_ring(canvas, x + 10, y + 16, 8, on ? 5 : 2, on ? OVERLAY_UI_FOCUS : OVERLAY_UI_DIM, 255);
            OverlayTextStyle option = { 15, on ? OVERLAY_FONT_BOLD : OVERLAY_FONT_REGULAR, 32, on ? OVERLAY_UI_INK : OVERLAY_UI_TEXT,
                false };
            overlay_ui_line(canvas, overlay_menu_pick(menu, section->presets[i].name), &option, x + 28, y, 0);
            y += 34;
            y = overlay_ui_wrap(canvas, overlay_menu_pick(menu, section->presets[i].hint),
                    &(OverlayTextStyle){ 13, OVERLAY_FONT_REGULAR, 18, OVERLAY_UI_LABEL, false }, x + 28, y, width - 28) + 6;
        }
    } else if (item->kind == ItemRegistry) {
        overlay_ui_wrap(canvas, overlay_menu_registry_strings(menu)->item_hint, &body, x, y, width);
    } else if (item->kind == ItemReset) {
        overlay_ui_wrap(canvas, menu->reset_armed ? s->reset_again : s->reset_all_hint, &body, x, y, width);
    } else if (item->kind == ItemGroup) {
        const CarafeGroup* group = &menu->catalog->groups[item->index];
        for (int p = 0; p < group->page_count; p++) {
            char line[TEXT_SIZE];
            int visible = 0;
            for (int r = 0; r < group->pages[p].row_count; r++) {
                visible += overlay_menu_setting_visible(menu->catalog, &menu->catalog->settings[group->pages[p].rows[r].index]);
            }
            snprintf(line, sizeof(line), "%s · %d", overlay_menu_pick(menu, group->pages[p].name), visible);
            y = overlay_ui_wrap(canvas, line, &body, x, y, width);
        }
    }
}

void overlay_menu_draw_list(OverlayConsoleMenu *menu, OverlayCanvas *canvas) {
    Item items[MAX_ITEMS];
    int count = overlay_menu_build_items(menu, items);
    int top = LIST_TOP;
    if (menu->group >= 0 && menu->catalog->groups[menu->group].page_count > 1) {
        const CarafeGroup* group = &menu->catalog->groups[menu->group];
        int x = LIST_X;
        for (int p = 0; p < group->page_count; p++) {
            const char* name = overlay_menu_pick(menu, group->pages[p].name);
            int w = overlay_ui_text_width(canvas, name, 14, OVERLAY_FONT_BOLD) + 24;
            if (x + w > 1208) {
                break;
            }
            bool on = p == menu->page;
            overlay_ui_round(canvas, x, 104, w, 32, 16, on ? OVERLAY_UI_FOCUS : OVERLAY_UI_WHITE, on ? 255 : 18);
            OverlayTextStyle style = { 14, OVERLAY_FONT_BOLD, 32, on ? 0xFF22121Au : OVERLAY_UI_HINT, true };
            overlay_ui_line(canvas, name, &style, x, 104, w);
            overlay_menu_add_hit(menu, HitPage, p, x, 104, w, 32);
            x += w + 6;
        }
        top = LIST_TOP_PAGES;
    }
    int* focus = overlay_menu_focus(menu);
    int* scroll = overlay_menu_scroll(menu);
    if (*focus >= count) {
        *focus = count > 0 ? count - 1 : 0;
    }
    int visible = (LIST_BOTTOM - top) / (ROW_H + ROW_GAP);
    if (*focus < *scroll) {
        *scroll = *focus;
    }
    if (*focus >= *scroll + visible) {
        *scroll = *focus - visible + 1;
    }
    int y = top;
    for (int i = *scroll; i < count && i < *scroll + visible; i++) {
        draw_row(menu, canvas, i, &items[i], y + 3, i == *focus);
        y += ROW_H + ROW_GAP;
    }
    if (*scroll + visible < count) {
        overlay_ui_text(canvas, "…", 18, OVERLAY_FONT_BOLD, LIST_X + LIST_W / 2, LIST_BOTTOM - 8, OVERLAY_UI_LABEL);
    }
    draw_card(menu, canvas, count > 0 ? &items[*focus] : NULL, top);
}

void overlay_menu_draw_confirm(OverlayConsoleMenu *menu, OverlayCanvas *canvas) {
    const MenuStrings * s = overlay_menu_strings(menu);
    overlay_ui_round(canvas, 0, 0, OVERLAY_UI_WIDTH, OVERLAY_UI_HEIGHT, 0, 0xFF0E0408u, 184);
    int pending[MAX_ITEMS];
    int count = 0;
    for (int i = 0; i < menu->catalog->setting_count && count < 6; i++) {
        if (overlay_menu_setting_pending(&menu->catalog->settings[i])) {
            pending[count++] = i;
        }
    }
    int registry_count = menu->registry_change_count;
    if (registry_count > 6 - count)
        registry_count = 6 - count;
    const int w = 700;
    const int x = (OVERLAY_UI_WIDTH - w) / 2;
    const int h = 250 + (count + registry_count) * 44 + 90;
    const int y = (OVERLAY_UI_HEIGHT - h) / 2;
    overlay_ui_round(canvas, x, y, w, h, 24, 0xFF1C0B13u, 255);
    overlay_ui_stroke(canvas, x, y, w, h, 24, 1, OVERLAY_UI_WHITE, 26);
    OverlayTextStyle title = { 28, OVERLAY_FONT_HEAVY, 34, OVERLAY_UI_INK, false };
    int ty = overlay_ui_wrap(canvas, s->confirm_title, &title, x + 36, y + 30, w - 72) + 6;
    OverlayTextStyle body = { 17, OVERLAY_FONT_REGULAR, 25, OVERLAY_UI_TEXT, false };
    ty = overlay_ui_wrap(canvas, s->confirm_body, &body, x + 36, ty, w - 72) + 10;
    for (int i = 0; i < count; i++) {
        const CarafeSetting* setting = &menu->catalog->settings[pending[i]];
        const char* from = setting->start >= 0 ? overlay_menu_pick(menu, setting->values[setting->start].label) : setting->start_text;
        char line[TEXT_SIZE];
        snprintf(line, sizeof(line), "%s → %s", from, overlay_menu_value_label(menu, setting));
        overlay_ui_text(canvas, overlay_menu_pick(menu, setting->name), 17, OVERLAY_FONT_REGULAR, x + 36, ty + 10, OVERLAY_UI_VALUE);
        int lw = overlay_ui_text_width(canvas, line, 17, OVERLAY_FONT_BOLD);
        overlay_ui_text(canvas, line, 17, OVERLAY_FONT_BOLD, x + w - 36 - lw, ty + 10, OVERLAY_UI_INK);
        overlay_ui_round(canvas, x + 36, ty + 43, w - 72, 1, 0, OVERLAY_UI_WHITE, 26);
        ty += 44;
    }
    for (int index = 0; index < registry_count; ++index) {
        const OverlayRegistryChange *change = &menu->registry_changes[index];
        char formatted[TEXT_SIZE];
        char value[TEXT_SIZE];
        char label[TEXT_SIZE];
        const char *display = change->deleted ? overlay_menu_registry_strings(menu)->deleted : formatted;
        if (!change->deleted)
            overlay_registry_format(change->type, change->data, change->size, formatted, sizeof(formatted));
        overlay_menu_fit_text(canvas, display, 17, OVERLAY_FONT_BOLD, (w - 72) / 2, value, sizeof(value));
        int value_width = overlay_ui_text_width(canvas, value, 17, OVERLAY_FONT_BOLD);
        overlay_menu_fit_text(canvas, *change->name ? change->name : "@", 17, OVERLAY_FONT_REGULAR,
                               w - 72 - value_width - 16, label, sizeof(label));
        overlay_ui_text(canvas, label, 17, OVERLAY_FONT_REGULAR, x + 36, ty + 10, OVERLAY_UI_VALUE);
        overlay_ui_text(canvas, value, 17, OVERLAY_FONT_BOLD, x + w - 36 - value_width, ty + 10, OVERLAY_UI_INK);
        overlay_ui_round(canvas, x + 36, ty + 43, w - 72, 1, 0, OVERLAY_UI_WHITE, 26);
        ty += 44;
    }
    ty += 14;
    int box = ty;
    overlay_ui_round(canvas, x + 36, box, w - 72, 64, 16, OVERLAY_UI_WHITE, 13);
    if (menu->trial) {
        overlay_ui_round(canvas, x + 52, box + 18, 28, 28, 8, OVERLAY_UI_FOCUS, 255);
        overlay_ui_text(canvas, "✓", 18, OVERLAY_FONT_HEAVY, x + 58, box + 18, 0xFF22121Au);
    } else {
        overlay_ui_stroke(canvas, x + 52, box + 18, 28, 28, 8, 2, OVERLAY_UI_DIM, 255);
    }
    overlay_ui_text(canvas, s->trial, 18, OVERLAY_FONT_BOLD, x + 96, box + 8, OVERLAY_UI_INK);
    overlay_ui_text(canvas, s->trial_hint, 14, OVERLAY_FONT_REGULAR, x + 96, box + 34, OVERLAY_UI_HINT);
    overlay_menu_draw_glyph(canvas, x + w - 36 - 24, box + 20, "X", OVERLAY_UI_PRIMARY_INK, OVERLAY_UI_INK);
    overlay_menu_add_hit(menu, HitButton, ButtonTrial, x + 36, box, w - 72, 64);
    int by = box + 84;
    const char* labels[3] = { s->restart, s->later, s->undo };
    const ButtonId ids[3] = { ButtonConfirm, ButtonLater, ButtonUndo };
    int bx = x + 36;
    for (int i = 0; i < 3; i++) {
        bool focus = i == menu->confirm_focus;
        int bw = (focus ? 14 + 46 : 30) + overlay_ui_text_width(canvas, labels[i], 20, OVERLAY_FONT_BOLD) + 30;
        if (focus) {
            overlay_ui_focus(canvas, bx, by, bw, 56, 16);
            overlay_ui_circle(canvas, bx + 14 + 17, by + 28, 17, OVERLAY_UI_PRIMARY_INK, 255);
            OverlayTextStyle g = { 19, OVERLAY_FONT_HEAVY, 34, OVERLAY_UI_INK, true };
            overlay_ui_line(canvas, "A", &g, bx + 14, by + 11, 34);
        } else {
            overlay_ui_round(canvas, bx, by, bw, 56, 16, OVERLAY_UI_WHITE, 18);
            overlay_ui_stroke(canvas, bx, by, bw, 56, 16, 2, OVERLAY_UI_WHITE, 36);
        }
        OverlayTextStyle label = { 20, OVERLAY_FONT_BOLD, 56, focus ? OVERLAY_UI_PRIMARY_INK : OVERLAY_UI_INK, false };
        overlay_ui_line(canvas, labels[i], &label, bx + (focus ? 14 + 46 : 30), by, 0);
        overlay_menu_add_hit(menu, HitButton, ids[i], bx, by, bw, 56);
        bx += bw + 14;
    }
}
