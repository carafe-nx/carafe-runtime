#include "overlay_menu_view.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int draw_editor_field(OverlayConsoleMenu *menu, OverlayCanvas *canvas, int x, int y, int w, const char* label, const char* text, bool on,
    bool caret, const char* prefix, int field) {
    OverlayTextStyle caption = { 13, OVERLAY_FONT_BOLD, 18, OVERLAY_UI_LABEL, false };
    overlay_ui_line(canvas, label, &caption, x, y, 0);
    y += 22;
    overlay_ui_round(canvas, x, y, w, 52, 14, OVERLAY_UI_GAP, 255);
    overlay_ui_stroke(canvas, x, y, w, 52, 14, 2, on ? OVERLAY_UI_FOCUS : 0xFF3A1A27u, 255);
    int tx = x + 16;
    if (prefix != NULL) {
        overlay_ui_text(canvas, prefix, 22, OVERLAY_FONT_REGULAR, tx, y + 11, OVERLAY_UI_LABEL);
        tx += overlay_ui_text_width(canvas, prefix, 22, OVERLAY_FONT_REGULAR) + 4;
    }
    char shown[CARAFE_REG_NAME + 8];
    overlay_menu_fit_text(canvas, text, 22, OVERLAY_FONT_BOLD, w - (tx - x) - 24, shown, sizeof(shown));
    overlay_ui_text(canvas, shown, 22, OVERLAY_FONT_BOLD, tx, y + 11, OVERLAY_UI_INK);
    if (caret) {
        overlay_ui_round(canvas, tx + overlay_ui_text_width(canvas, shown, 22, OVERLAY_FONT_BOLD) + 2, y + 12, 2, 28, 0, OVERLAY_UI_FOCUS,
            255);
    }
    overlay_menu_add_hit(menu, HitRegField, field, x, y, w, 52);
    return y + 52 + 12;
}

static int draw_segment(OverlayConsoleMenu *menu, OverlayCanvas *canvas, int x, int y, int w, const char* left, const char* right, bool right_on,
    bool focused, int field) {
    overlay_ui_round(canvas, x, y, w, 44, 14, OVERLAY_UI_GAP, 255);
    if (focused) {
        overlay_ui_stroke(canvas, x, y, w, 44, 14, 2, OVERLAY_UI_FOCUS, 255);
    }
    int half = (w - 8) / 2;
    for (int i = 0; i < 2; i++) {
        bool on = (i == 1) == right_on;
        int bx = x + 4 + i * half;
        if (on) {
            overlay_ui_round(canvas, bx, y + 4, half, 36, 10, OVERLAY_UI_FOCUS, 255);
        }
        OverlayTextStyle style = { 15, OVERLAY_FONT_BOLD, 36, on ? 0xFF22121Au : OVERLAY_UI_HINT, true };
        overlay_ui_line(canvas, i == 0 ? left : right, &style, bx, y + 4, half);
    }
    overlay_menu_add_hit(menu, HitRegField, field, x, y, w, 44);
    return y + 44 + 12;
}

void overlay_menu_draw_editor(OverlayConsoleMenu *menu, OverlayCanvas *canvas) {
    const RegStrings* r = overlay_menu_registry_strings(menu);
    const MenuStrings * s = overlay_menu_strings(menu);
    overlay_ui_round(canvas, 0, 0, OVERLAY_UI_WIDTH, OVERLAY_UI_HEIGHT, 0, 0xFF0E0408u, 184);
    menu->hit_count = 0;
    const char* const* keys;
    int columns;
    int count = overlay_registry_edit_keys(menu, &keys, &columns);
    int rows = (count + columns - 1) / columns;
    const int key_h = 44;
    const int w = REG_EDIT_W;
    const int x = (OVERLAY_UI_WIDTH - w) / 2;
    bool number = overlay_registry_number(menu->edit_type);
    bool value_on = !menu->edit_new || menu->edit_field == 2;
    bool base_shown = number && value_on;
    int h = 30 + 34 + 26 + (menu->edit_new ? 74 + 78 : 0) + 74 + (base_shown ? 56 : 0) + rows * (key_h + 6) + 16 + 56 + 30
        + (menu->edit_error != NULL ? 24 : 0);
    if (h > OVERLAY_UI_HEIGHT - 16) {
        h = OVERLAY_UI_HEIGHT - 16;
    }
    const int y = (OVERLAY_UI_HEIGHT - h) / 2;
    overlay_ui_round(canvas, x, y, w, h, 24, 0xFF1C0B13u, 255);
    overlay_ui_stroke(canvas, x, y, w, h, 24, 1, OVERLAY_UI_WHITE, 26);
    int inner = x + 36;
    int inner_w = w - 72;
    OverlayTextStyle title = { 26, OVERLAY_FONT_HEAVY, 32, OVERLAY_UI_INK, false };
    char line[REG_LINE + 128];
    char where[REG_LINE];
    overlay_menu_registry_short_path(menu, where, sizeof(where), NULL);
    overlay_ui_line(canvas, menu->edit_new ? r->new_value : (menu->edit_name[0] != '\0' ? menu->edit_name : "@"), &title, inner,
        y + 24, 0);
    char type_name[64];
    if (menu->edit_new) {
        snprintf(line, sizeof(line), r->in_key, where);
    } else {
        snprintf(line, sizeof(line), "%s · %s", where, overlay_menu_registry_type_name(menu, menu->edit_type, type_name, sizeof(type_name)));
    }
    char shown[REG_LINE + 128];
    overlay_menu_fit_text(canvas, line, 14, OVERLAY_FONT_REGULAR, inner_w, shown, sizeof(shown));
    overlay_ui_text(canvas, shown, 14, OVERLAY_FONT_REGULAR, inner, y + 58, OVERLAY_UI_LABEL);
    int ty = y + 90;
    if (menu->edit_new) {
        ty = draw_editor_field(menu, canvas, inner, ty, inner_w, r->name, menu->edit_name, menu->edit_field == 0, menu->edit_field == 0,
            NULL, 0);
        OverlayTextStyle caption = { 13, OVERLAY_FONT_BOLD, 18, OVERLAY_UI_LABEL, false };
        overlay_ui_line(canvas, r->type, &caption, inner, ty, 0);
        ty = draw_segment(menu, canvas, inner, ty + 22, inner_w, r->number, r->string, menu->edit_type == REGISTRY_REG_SZ,
            menu->edit_field == 1, 1);
    }
    ty = draw_editor_field(menu, canvas, inner, ty, inner_w, r->value, menu->edit_text, value_on, value_on,
        number && menu->edit_hex ? "0x" : NULL, 2);
    if (base_shown) {
        unsigned long long value = menu->edit_text[0] != '\0' ? strtoull(menu->edit_text, NULL, menu->edit_hex ? 16 : 10) : 0;
        char dec[64];
        char hex[64];
        snprintf(dec, sizeof(dec), "%s · %llu", r->decimal, value);
        snprintf(hex, sizeof(hex), "%s · 0x%llX", r->hex, value);
        ty = draw_segment(menu, canvas, inner, ty - 4, inner_w, dec, hex, menu->edit_hex, false, 3);
    }
    int key_w = (inner_w - (columns - 1) * 6) / columns;
    bool grid_on = !overlay_registry_edit_on_type(menu);
    for (int i = 0; i < count; i++) {
        int kx = inner + (i % columns) * (key_w + 6);
        int ky = ty + (i / columns) * (key_h + 6);
        const char* label = keys[i];
        char upper[4];
        if (strcmp(label, "SPACE") == 0) {
            label = r->space;
        } else if (strcmp(label, "CLR") == 0) {
            label = s->clear;
        } else if (menu->edit_shift && label[0] >= 'a' && label[0] <= 'z' && label[1] == '\0') {
            snprintf(upper, sizeof(upper), "%c", label[0] - 'a' + 'A');
            label = upper;
        }
        bool focus = grid_on && i == menu->edit_key;
        bool lit = strcmp(keys[i], "Aa") == 0 && menu->edit_shift;
        if (focus) {
            overlay_ui_focus(canvas, kx, ky, key_w, key_h, 10);
        } else {
            overlay_ui_round(canvas, kx, ky, key_w, key_h, 10, lit ? OVERLAY_UI_ACCENT : OVERLAY_UI_WHITE,
                lit ? 255 : 20);
        }
        int size = 16;
        while (size > 10 && overlay_ui_text_width(canvas, label, size, OVERLAY_FONT_BOLD) > key_w - 6) {
            size--;
        }
        OverlayTextStyle style = { size, OVERLAY_FONT_BOLD, key_h, focus ? OVERLAY_UI_PRIMARY_INK : OVERLAY_UI_VALUE, true };
        overlay_ui_line(canvas, label, &style, kx, ky, key_w);
        overlay_menu_add_hit(menu, HitRegKey, i, kx, ky, key_w, key_h);
    }
    ty += rows * (key_h + 6) + 10;
    if (menu->edit_error != NULL) {
        overlay_ui_text(canvas, menu->edit_error, 15, OVERLAY_FONT_BOLD, inner, ty, OVERLAY_UI_RESTART);
        ty += 24;
    }
    int bx = inner;
    const char* labels[2] = { s->done, s->cancel };
    const char* glyphs[2] = { "+", "B" };
    const ButtonId ids[2] = { ButtonEditDone, ButtonEditCancel };
    for (int i = 0; i < 2; i++) {
        int bw = 14 + 46 + overlay_ui_text_width(canvas, labels[i], 20, OVERLAY_FONT_BOLD) + 30;
        if (i == 0) {
            overlay_ui_round(canvas, bx, ty, bw, 52, 16, OVERLAY_UI_INK, 255);
        } else {
            overlay_ui_round(canvas, bx, ty, bw, 52, 16, OVERLAY_UI_WHITE, 18);
            overlay_ui_stroke(canvas, bx, ty, bw, 52, 16, 2, OVERLAY_UI_WHITE, 36);
        }
        overlay_ui_circle(canvas, bx + 14 + 17, ty + 26, 17, i == 0 ? OVERLAY_UI_PRIMARY_INK : OVERLAY_UI_GAP, 255);
        OverlayTextStyle g = { 19, OVERLAY_FONT_HEAVY, 34, OVERLAY_UI_INK, true };
        overlay_ui_line(canvas, glyphs[i], &g, bx + 14, ty + 9, 34);
        OverlayTextStyle label = { 20, OVERLAY_FONT_BOLD, 52, i == 0 ? OVERLAY_UI_PRIMARY_INK : OVERLAY_UI_INK, false };
        overlay_ui_line(canvas, labels[i], &label, bx + 60, ty, 0);
        overlay_menu_add_hit(menu, HitButton, ids[i], bx, ty, bw, 52);
        bx += bw + 14;
    }
    int hx = bx + 10;
    int hy = ty + 14;
    hx = overlay_menu_draw_hint(canvas, hx, hy, "A", r->press);
    hx = overlay_menu_draw_hint(canvas, hx, hy, "X", r->erase);
    if (base_shown) {
        hx = overlay_menu_draw_hint(canvas, hx, hy, "Y", r->base);
    }
    if (menu->edit_new) {
        overlay_menu_draw_hint(canvas, hx, hy, "L R", r->field);
    }
}
