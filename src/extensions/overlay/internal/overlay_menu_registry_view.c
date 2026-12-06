#include "overlay_menu_view.h"

#include <stdio.h>
#include <string.h>

void overlay_menu_fit_text(const OverlayCanvas *canvas, const char* text, int size, OverlayFontWeight weight, int max, char* out, size_t out_size) {
    snprintf(out, out_size, "%s", text);
    if (overlay_ui_text_width(canvas, out, size, weight) <= max) {
        return;
    }
    size_t length = strlen(out);
    while (length > 0) {
        length--;
        while (length > 0 && (out[length] & 0xC0) == 0x80) {
            length--;
        }
        snprintf(out + length, out_size - length, "…");
        if (overlay_ui_text_width(canvas, out, size, weight) <= max) {
            return;
        }
    }
}

static const char* registry_type_tag(const OverlayConsoleMenu *menu, uint32_t type) {
    if (overlay_registry_number(type)) {
        return overlay_menu_registry_strings(menu)->number;
    }
    if (type == REGISTRY_REG_SZ || type == REGISTRY_REG_EXPAND_SZ || type == REGISTRY_REG_MULTI_SZ) {
        return overlay_menu_registry_strings(menu)->string;
    }
    return "HEX";
}

const char* overlay_menu_registry_type_name(const OverlayConsoleMenu *menu, uint32_t type, char* out, size_t size) {
    const RegStrings* r = overlay_menu_registry_strings(menu);
    const uint32_t types[6] = { REGISTRY_REG_DWORD, REGISTRY_REG_QWORD, REGISTRY_REG_SZ, REGISTRY_REG_EXPAND_SZ,
        REGISTRY_REG_MULTI_SZ, REGISTRY_REG_BINARY };
    for (int i = 0; i < 6; i++) {
        if (types[i] == type) {
            return r->type_names[i];
        }
    }
    snprintf(out, size, r->type_other, type);
    return out;
}

static void draw_tag(OverlayCanvas *canvas, int right, int y, const char* label, bool focused, bool strong) {
    int w = overlay_ui_text_width(canvas, label, 11, OVERLAY_FONT_BOLD) + 16;
    uint32_t fill = focused ? 0xFFEAD7DEu : strong ? OVERLAY_UI_FOCUS : OVERLAY_UI_WHITE;
    unsigned int alpha = focused ? 255 : strong ? 46 : 20;
    overlay_ui_round(canvas, right - w, y + (ROW_H - 20) / 2, w, 20, 10, fill, alpha);
    OverlayTextStyle style = { 11, OVERLAY_FONT_BOLD, 20, focused ? OVERLAY_UI_DIM : strong ? OVERLAY_UI_CHIP
                                                                                      : OVERLAY_UI_HINT,
        true };
    overlay_ui_line(canvas, label, &style, right - w, y + (ROW_H - 20) / 2, w);
}

static void draw_folder(OverlayCanvas *canvas, int x, int y, uint32_t color) {
    overlay_ui_stroke(canvas, x, y + 4, 18, 13, 3, 2, color, 255);
    overlay_ui_round(canvas, x, y + 1, 8, 5, 2, color, 255);
}

static void draw_registry_row(OverlayConsoleMenu *menu, OverlayCanvas *canvas, int index, int y, bool focused, const char* name, const char* value,
    const char* tag, bool strong_tag, bool dot, bool dim, bool folder) {
    if (focused) {
        overlay_ui_focus(canvas, LIST_X, y, LIST_W, ROW_H, 14);
    }
    uint32_t ink = focused ? OVERLAY_UI_PRIMARY_INK : dim ? OVERLAY_UI_DIM : OVERLAY_UI_VALUE;
    if (dot) {
        overlay_ui_circle(canvas, LIST_X + 18, y + ROW_H / 2, 4, OVERLAY_UI_FOCUS, 255);
    }
    int x = LIST_X + 32;
    if (folder) {
        draw_folder(canvas, x, y + 11, focused ? OVERLAY_UI_ACCENT : OVERLAY_UI_HINT);
        x += 28;
    }
    char shown[TEXT_SIZE];
    overlay_menu_fit_text(canvas, value, 16, OVERLAY_FONT_BOLD, 250, shown, sizeof(shown));
    int value_w = overlay_ui_text_width(canvas, shown, 16, OVERLAY_FONT_BOLD);
    int right = LIST_X + LIST_W - 16 - value_w;
    int tag_w = tag != NULL ? overlay_ui_text_width(canvas, tag, 11, OVERLAY_FONT_BOLD) + 16 + 10 : 0;
    char label[TEXT_SIZE];
    overlay_menu_fit_text(canvas, name, 16, OVERLAY_FONT_REGULAR, right - tag_w - x - 12, label, sizeof(label));
    OverlayTextStyle name_style = { 16, OVERLAY_FONT_REGULAR, ROW_H, ink, false };
    overlay_ui_line(canvas, label, &name_style, x, y, 0);
    if (tag != NULL) {
        draw_tag(canvas, right - 10, y, tag, focused, strong_tag);
    }
    OverlayTextStyle val = { 16, OVERLAY_FONT_BOLD, ROW_H, focused ? OVERLAY_UI_PRIMARY_INK : dim ? OVERLAY_UI_DIM
                                                                                         : OVERLAY_UI_INK,
        false };
    overlay_ui_line(canvas, shown, &val, right, y, 0);
    overlay_menu_add_hit(menu, HitRegRow, index, LIST_X, y, LIST_W, ROW_H);
}

static void draw_registry_chips(OverlayConsoleMenu *menu, OverlayCanvas *canvas) {
    const char *label = overlay_menu_registry_strings(menu)->whole;
    int width = overlay_ui_text_width(canvas, label, 14, OVERLAY_FONT_BOLD) + 24;
    overlay_ui_round(canvas, LIST_X, 104, width, 32, 16, OVERLAY_UI_FOCUS, 255);
    const OverlayTextStyle style = {14, OVERLAY_FONT_BOLD, 32, 0xFF22121Au, true};
    overlay_ui_line(canvas, label, &style, LIST_X, 104, width);
}

static void registry_path_parts(const OverlayConsoleMenu *menu, char* head, size_t head_size, char* tail, size_t tail_size) {
    head[0] = '\0';
    if (menu->reg_hive < 0) {
        snprintf(tail, tail_size, "%s", overlay_menu_registry_strings(menu)->computer);
        return;
    }
    const char* hive = overlay_registry_hive_name(menu->reg_hive);
    if (menu->reg_path[0] == '\0') {
        snprintf(tail, tail_size, "%s", hive);
        return;
    }
    const char* slash = strrchr(menu->reg_path, '\\');
    snprintf(tail, tail_size, "%s", slash != NULL ? slash + 1 : menu->reg_path);
    size_t used = (size_t)snprintf(head, head_size, "%s \\ ", hive);
    for (const char* p = menu->reg_path; slash != NULL && p < slash && used + 4 < head_size; p++) {
        if (*p == '\\') {
            used += (size_t)snprintf(head + used, head_size - used, " \\ ");
        } else {
            head[used++] = *p;
            head[used] = '\0';
        }
    }
    if (slash != NULL && used + 4 < head_size) {
        snprintf(head + used, head_size - used, " \\ ");
    }
}

static void draw_registry_path(OverlayConsoleMenu *menu, OverlayCanvas *canvas) {
    overlay_ui_round(canvas, LIST_X, 150, LIST_W, 34, 10, OVERLAY_UI_PANEL, 128);
    draw_folder(canvas, LIST_X + 14, 157, OVERLAY_UI_HINT);
    char head[REG_LINE];
    char tail[REG_LINE];
    registry_path_parts(menu, head, sizeof(head), tail, sizeof(tail));
    int x = LIST_X + 44;
    int room = LIST_W - 60;
    char shown_tail[REG_LINE];
    overlay_menu_fit_text(canvas, tail, 14, OVERLAY_FONT_BOLD, room / 2, shown_tail, sizeof(shown_tail));
    int tail_w = overlay_ui_text_width(canvas, shown_tail, 14, OVERLAY_FONT_BOLD);
    if (head[0] != '\0') {
        char shown[REG_LINE + 8];
        if (overlay_ui_text_width(canvas, head, 14, OVERLAY_FONT_REGULAR) > room - tail_w) {
            const char* cut = head;
            while (*cut != '\0' && overlay_ui_text_width(canvas, cut, 14, OVERLAY_FONT_REGULAR) + overlay_ui_text_width(canvas, "… ", 14, OVERLAY_FONT_REGULAR)
                    > room - tail_w) {
                cut++;
                while ((*cut & 0xC0) == 0x80) {
                    cut++;
                }
            }
            snprintf(shown, sizeof(shown), "… %s", cut);
        } else {
            snprintf(shown, sizeof(shown), "%s", head);
        }
        OverlayTextStyle style = { 14, OVERLAY_FONT_REGULAR, 34, OVERLAY_UI_HINT, false };
        overlay_ui_line(canvas, shown, &style, x, 150, 0);
        x += overlay_ui_text_width(canvas, shown, 14, OVERLAY_FONT_REGULAR);
    }
    OverlayTextStyle bold = { 14, OVERLAY_FONT_BOLD, 34, OVERLAY_UI_INK, false };
    overlay_ui_line(canvas, shown_tail, &bold, x, 150, 0);
}

void overlay_menu_registry_short_path(const OverlayConsoleMenu *menu, char* out, size_t size, const char* leaf) {
    snprintf(out, size, "%s%s%s%s%s", menu->reg_hive == CARAFE_REG_HIVE_MACHINE ? "HKLM" : "HKCU",
        menu->reg_path[0] != '\0' ? "\\" : "", menu->reg_path, leaf != NULL ? "\\" : "", leaf != NULL ? leaf : "");
}

static int draw_mode_box(OverlayCanvas *canvas, const char* mode, uint32_t color, int bottom) {
    int x = CARD_X + 30;
    int width = CARD_W - 60;
    OverlayTextStyle style = { 14, OVERLAY_FONT_REGULAR, 20, color, false };
    int mode_h = overlay_ui_wrapped_height(canvas, mode, &style, width - 28) + 16;
    overlay_ui_round(canvas, x - 4, bottom - 26 - mode_h, width + 8, mode_h, 12, color, 30);
    overlay_ui_wrap(canvas, mode, &style, x + 10, bottom - 26 - mode_h + 8, width - 28);
    return bottom - 26 - mode_h;
}

static void draw_registry_card(OverlayConsoleMenu *menu, OverlayCanvas *canvas, int top) {
    const RegStrings* r = overlay_menu_registry_strings(menu);
    int bottom = LIST_BOTTOM;
    overlay_ui_round(canvas, CARD_X, top, CARD_W, bottom - top, 24, OVERLAY_UI_PANEL, 128);
    overlay_ui_stroke(canvas, CARD_X, top, CARD_W, bottom - top, 24, 1, OVERLAY_UI_WHITE, 20);
    int x = CARD_X + 30;
    int width = CARD_W - 60;
    OverlayTextStyle title = { 24, OVERLAY_FONT_HEAVY, 29, OVERLAY_UI_INK, false };
    OverlayTextStyle body = { 16, OVERLAY_FONT_REGULAR, 24, OVERLAY_UI_TEXT, false };
    OverlayTextStyle small = { 13, OVERLAY_FONT_REGULAR, 19, OVERLAY_UI_LABEL, false };
    int focus = menu->reg_focus;
    char line[REG_LINE];
    if (menu->reg_hive < 0) {
        int hive = focus;
        int y = overlay_ui_wrap(canvas, overlay_registry_hive_name(hive), &title, x, top + 26, width) + 8;
        overlay_ui_wrap(canvas, r->hive_hint[hive], &body, x, y, width);
        draw_mode_box(canvas, r->mode_key, OVERLAY_UI_HINT, bottom);
        return;
    }
    char head[REG_LINE];
    char tail[REG_LINE];
    registry_path_parts(menu, head, sizeof(head), tail, sizeof(tail));
    if (menu->reg_count == 0) {
        int y = overlay_ui_wrap(canvas, tail, &title, x, top + 26, width) + 8;
        overlay_ui_wrap(canvas, menu->reg_missing ? r->missing : r->empty, &body, x, y, width);
        if (!menu->reg_missing) {
            draw_mode_box(canvas, r->mode_empty, OVERLAY_UI_HINT, bottom);
        }
        return;
    }
    const CarafeRegEntry* entry = &menu->reg_entries[focus < menu->reg_count ? focus : menu->reg_count - 1];
    const char* name = entry->name[0] != '\0' ? entry->name : "@";
    int y = overlay_ui_wrap(canvas, name, &title, x, top + 26, width) + 8;
    if (entry->key) {
        overlay_menu_registry_short_path(menu, line, sizeof(line), entry->name);
        char ref[REG_LINE + 64];
        snprintf(ref, sizeof(ref), "%s %s", r->path, line);
        overlay_ui_wrap(canvas, ref, &small, x, y, width);
        const char *mode = menu->reg_armed ? r->delete_again :
            entry->state == CarafeRegDeleted ? r->mode_deleted : r->mode_key;
        draw_mode_box(canvas, mode, OVERLAY_UI_HINT, bottom);
        return;
    }
    char type_name[64];
    y = overlay_ui_wrap(canvas, overlay_menu_registry_type_name(menu, entry->type, type_name, sizeof(type_name)), &body, x, y, width) + 8;
    char value[TEXT_SIZE * 2];
    overlay_registry_format(entry->type, entry->data, entry->size, value, sizeof(value));
    OverlayTextStyle big = { 22, OVERLAY_FONT_HEAVY, 28, OVERLAY_UI_INK, false };
    int box_h = overlay_ui_wrapped_height(canvas, value[0] != '\0' ? value : " ", &big, width - 28);
    if (box_h > 140) {
        box_h = 140;
    }
    bool hex = overlay_registry_number(entry->type) && entry->size >= 4;
    int box_total = box_h + 20 + (hex ? 22 : 0);
    overlay_ui_round(canvas, x - 4, y, width + 8, box_total, 12, OVERLAY_UI_WHITE, 15);
    overlay_ui_wrap(canvas, value[0] != '\0' ? value : " ", &big, x + 10, y + 10, width - 28);
    if (hex) {
        unsigned long long number = 0;
        for (uint32_t i = 0; i < entry->size && i < 8; i++) {
            number |= (unsigned long long)entry->data[i] << (8 * i);
        }
        char hex_text[32];
        snprintf(hex_text, sizeof(hex_text), entry->size == 4 ? "0x%08llX" : "0x%016llX", number);
        overlay_ui_text(canvas, hex_text, 14, OVERLAY_FONT_REGULAR, x + 10, y + 10 + box_h + 2, OVERLAY_UI_LABEL);
    }
    y += box_total + 8;
    if (entry->state == CarafeRegChanged) {
        char was[TEXT_SIZE];
        char shown[TEXT_SIZE * 2];
        overlay_registry_format(entry->live_type, entry->live_data, entry->live_size, was, sizeof(was));
        snprintf(shown, sizeof(shown), r->was, was);
        y = overlay_ui_wrap(canvas, shown, &small, x, y, width) + 4;
    }
    overlay_menu_registry_short_path(menu, line, sizeof(line), NULL);
    char ref[REG_LINE + 64];
    snprintf(ref, sizeof(ref), "%s %s", r->path, line);
    overlay_ui_wrap(canvas, ref, &small, x, y, width);
    const char* mode = r->mode_value;
    uint32_t color = OVERLAY_UI_RESTART;
    if (menu->reg_armed) {
        mode = r->delete_again;
    } else if (entry->state == CarafeRegDeleted) {
        mode = r->mode_deleted;
    } else if (entry->state == CarafeRegAdded) {
        mode = r->mode_added;
    } else if (!overlay_registry_editable(entry)) {
        mode = r->mode_readonly;
        color = OVERLAY_UI_HINT;
    }
    draw_mode_box(canvas, mode, color, bottom);
}

void overlay_menu_draw_registry(OverlayConsoleMenu *menu, OverlayCanvas *canvas) {
    const RegStrings* r = overlay_menu_registry_strings(menu);
    draw_registry_chips(menu, canvas);
    int top = REG_LIST_TOP;
    draw_registry_path(menu, canvas);
    int count = (menu->reg_hive < 0 ? 2 : menu->reg_count);
    int* focus = &menu->reg_focus;
    int* scroll = &menu->reg_scroll;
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
        bool focused = i == *focus;
        if (menu->reg_hive < 0) {
            draw_registry_row(menu, canvas, i, y + 3, focused, overlay_registry_hive_name(i), "›", NULL, false, false, false,
                true);
        } else {
            const CarafeRegEntry* entry = &menu->reg_entries[i];
            const char* name = entry->name[0] != '\0' ? entry->name : "@";
            bool deleted = entry->state == CarafeRegDeleted;
            if (entry->key) {
                draw_registry_row(menu, canvas, i, y + 3, focused, name, "›", deleted ? r->tags[1] : NULL, true, deleted, deleted,
                    true);
            } else {
                char value[TEXT_SIZE];
                overlay_registry_format(entry->type, entry->data, entry->size, value, sizeof(value));
                const char* tag = entry->state == CarafeRegAdded ? r->tags[0]
                    : deleted                                    ? r->tags[1]
                                                                 : registry_type_tag(menu, entry->type);
                bool strong = entry->state == CarafeRegAdded || deleted;
                draw_registry_row(menu, canvas, i, y + 3, focused, name, value, tag, strong, entry->state != CarafeRegLive, deleted,
                    false);
            }
        }
        y += ROW_H + ROW_GAP;
    }
    if (*scroll + visible < count) {
        overlay_ui_text(canvas, "…", 18, OVERLAY_FONT_BOLD, LIST_X + LIST_W / 2, LIST_BOTTOM - 8, OVERLAY_UI_LABEL);
    }
    draw_registry_card(menu, canvas, LIST_TOP_PAGES);
}
