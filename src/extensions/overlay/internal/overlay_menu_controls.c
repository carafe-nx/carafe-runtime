#include "overlay_menu_view.h"

#include <stdio.h>
#include <string.h>

static void draw_device_part(OverlayConsoleMenu *menu, OverlayCanvas *canvas, int source, int x, int y, int w, int h, int radius) {
    bool on = false;
    int focused = menu->pad_focus - STRIP_MAX;
    if (focused >= 0) {
        int left[16];
        int right[16];
        int left_count = overlay_menu_column_sources(0, left);
        overlay_menu_column_sources(1, right);
        int focus_source = focused < left_count ? left[focused] : right[focused - left_count];
        on = focus_source == source || ((source == S_STICKL)
                                           && (focus_source == S_LUP || focus_source == S_LDOWN
                                               || focus_source == S_LLEFT || focus_source == S_LRIGHT))
            || ((source == S_STICKR)
                && (focus_source == S_RUP || focus_source == S_RDOWN || focus_source == S_RLEFT
                    || focus_source == S_RRIGHT));
    }
    overlay_ui_round(canvas, x, y, w, h, radius, on ? OVERLAY_UI_FOCUS : 0xFF1C0B13u, 255);
    overlay_ui_stroke(canvas, x, y, w, h, radius, 2, on ? OVERLAY_UI_FOCUS : OVERLAY_UI_TEXT, 255);
}

static void draw_device(OverlayConsoleMenu *menu, OverlayCanvas *canvas) {
    const float k = 600.0f / 251.0f;
    const int ox = 340 + (int)(6 * k);
    const int oy = 210 + (int)(16 * k);
#define DX(v) (ox + (int)((v) * k))
#define DY(v) (oy + (int)((v) * k))
#define DS(v) ((int)((v) * k))
    overlay_ui_stroke(canvas, DX(0), DY(0), DS(239), DS(102), DS(16), 2, OVERLAY_UI_TEXT, 255);
    overlay_ui_round(canvas, DX(35.9f), DY(0), 2, DS(102), 0, OVERLAY_UI_TEXT, 255);
    overlay_ui_round(canvas, DX(203.1f), DY(0), 2, DS(102), 0, OVERLAY_UI_TEXT, 255);
    overlay_ui_stroke(canvas, DX(43.5f), DY(8), DS(152), DS(86), 4, 1, OVERLAY_UI_TEXT, 200);
    OverlayTextStyle mode = { 13, OVERLAY_FONT_REGULAR, 20, OVERLAY_UI_LABEL, true };
    overlay_ui_line(canvas, overlay_menu_keyboard_mode(menu) ? overlay_menu_strings(menu)->keyboard : overlay_menu_strings(menu)->gamepad, &mode, DX(43.5f), DY(47), DS(152));
    draw_device_part(menu, canvas, S_ZL, DX(9), DY(-11.5f), DS(24.5f), DS(7.5f), DS(3.75f));
    draw_device_part(menu, canvas, S_ZR, DX(205.5f), DY(-11.5f), DS(24.5f), DS(7.5f), DS(3.75f));
    draw_device_part(menu, canvas, S_L, DX(6), DY(-2.5f), DS(28), DS(3), DS(1.5f));
    draw_device_part(menu, canvas, S_R, DX(205), DY(-2.5f), DS(28), DS(3), DS(1.5f));
    draw_device_part(menu, canvas, S_MINUS, DX(25.8f), DY(7.6f), DS(6.4f), DS(1.9f) + 2, 2);
    draw_device_part(menu, canvas, S_PLUS, DX(207.5f), DY(6), DS(5), DS(5), 3);
    draw_device_part(menu, canvas, S_STICKL, DX(17.5f - 8), DY(28 - 8), DS(16), DS(16), DS(8));
    draw_device_part(menu, canvas, S_STICKR, DX(221.5f - 8), DY(60 - 8), DS(16), DS(16), DS(8));
    const int dpad[4][3] = { { S_UP, 0, -1 }, { S_DOWN, 0, 1 }, { S_LEFT, -1, 0 }, { S_RIGHT, 1, 0 } };
    for (int i = 0; i < 4; i++) {
        draw_device_part(menu, canvas, dpad[i][0], DX(17.5f + dpad[i][1] * 9.2f - 4.2f), DY(60 + dpad[i][2] * 9.2f - 4.2f),
            DS(8.4f), DS(8.4f), DS(4.2f));
    }
    const int abxy[4][3] = { { S_X, 0, -1 }, { S_B, 0, 1 }, { S_Y, -1, 0 }, { S_A, 1, 0 } };
    const char* letters[4] = { "X", "B", "Y", "A" };
    for (int i = 0; i < 4; i++) {
        int bx = DX(221.5f + abxy[i][1] * 9.2f - 4.2f);
        int by = DY(28 + abxy[i][2] * 9.2f - 4.2f);
        draw_device_part(menu, canvas, abxy[i][0], bx, by, DS(8.4f), DS(8.4f), DS(4.2f));
        OverlayTextStyle letter = { 12, OVERLAY_FONT_HEAVY, DS(8.4f), OVERLAY_UI_INK, true };
        overlay_ui_line(canvas, letters[i], &letter, bx, by, DS(8.4f));
    }
#undef DX
#undef DY
#undef DS
}

void overlay_menu_draw_controls(OverlayConsoleMenu *menu, OverlayCanvas *canvas) {
    int strip[4];
    int strips = overlay_menu_strip_items(menu, strip);
    int width = strips > 0 ? (1136 - (strips - 1) * 10) / strips : 0;
    for (int i = 0; i < strips; i++) {
        const CarafeSetting* setting = &menu->catalog->settings[strip[i]];
        int x = LIST_X + i * (width + 10);
        bool focus = menu->pad_focus == i;
        if (focus) {
            overlay_ui_focus(canvas, x, 104, width, 52, 14);
        } else {
            overlay_ui_round(canvas, x, 104, width, 52, 14, OVERLAY_UI_WHITE, 13);
            overlay_ui_stroke(canvas, x, 104, width, 52, 14, 2, OVERLAY_UI_WHITE, 26);
        }
        uint32_t ink = focus ? OVERLAY_UI_PRIMARY_INK : OVERLAY_UI_VALUE;
        OverlayTextStyle name = { 15, OVERLAY_FONT_REGULAR, 52, ink, false };
        overlay_ui_line(canvas, overlay_menu_pick(menu, setting->name), &name, x + 14, 104, 0);
        const char* value = overlay_menu_value_label(menu, setting);
        int vw = overlay_ui_text_width(canvas, value, 15, OVERLAY_FONT_BOLD);
        OverlayTextStyle val = { 15, OVERLAY_FONT_BOLD, 52, focus ? OVERLAY_UI_PRIMARY_INK : OVERLAY_UI_INK, false };
        overlay_ui_line(canvas, value, &val, x + width - 14 - vw, 104, 0);
        overlay_menu_add_hit(menu, HitStrip, i, x, 104, width, 52);
    }
    bool pad = !overlay_menu_keyboard_mode(menu);
    int left[16];
    int left_count = overlay_menu_column_sources(0, left);
    for (int column = 0; column < 2; column++) {
        int x = column == 0 ? 72 : 958;
        int y = 176;
        int ordinal = column == 0 ? 0 : left_count;
        for (int r = 0; r < 5; r++) {
            const MapRow* row = &overlay_menu_controller_map[column][r];
            int h = row->cross ? 118 : 42;
            bool row_on = false;
            for (int c = 0; c < row->count; c++) {
                row_on |= menu->pad_focus - STRIP_MAX == ordinal + c;
            }
            overlay_ui_round(canvas, x, y, 250, h, 14, row_on ? OVERLAY_UI_FOCUS : OVERLAY_UI_PANEL,
                row_on ? 36 : 115);
            overlay_ui_stroke(canvas, x, y, 250, h, 14, 1, row_on ? OVERLAY_UI_FOCUS : OVERLAY_UI_WHITE,
                row_on ? 255 : 20);
            overlay_ui_text(canvas, overlay_menu_strings(menu)->rows[row->label][0], 13, OVERLAY_FONT_BOLD, x + 10, y + (row->cross ? 4 : 5),
                OVERLAY_UI_INK);
            overlay_ui_text(canvas, overlay_menu_strings(menu)->rows[row->label][1], 11, OVERLAY_FONT_REGULAR, x + 10, y + (row->cross ? 20 : 21),
                OVERLAY_UI_LABEL);
            for (int c = 0; c < row->count; c++) {
                const Cell* cell = &row->cells[c];
                int cw = row->cross ? 76 : 120;
                int cx = row->cross ? x + 6 + cell->column * 80 : x + 124;
                int cy = row->cross ? y + 26 + cell->row * 30 : y + 7;
                bool focus = menu->pad_focus - STRIP_MAX == ordinal + c;
                char label[TEXT_SIZE];
                overlay_menu_chord_label(menu,  pad, overlay_menu_chord(menu, cell->source, pad), label, sizeof(label));
                if (focus) {
                    overlay_ui_round(canvas, cx - 4, cy - 4, cw + 8, 36, 12, OVERLAY_UI_FOCUS, 255);
                    overlay_ui_round(canvas, cx - 2, cy - 2, cw + 4, 32, 11, OVERLAY_UI_GAP, 255);
                    overlay_ui_round(canvas, cx, cy, cw, 28, 9, OVERLAY_UI_INK, 255);
                } else {
                    overlay_ui_round(canvas, cx, cy, cw, 28, 9, 0xFF1C0B13u, 255);
                    overlay_ui_stroke(canvas, cx, cy, cw, 28, 9, 1, OVERLAY_UI_DIM, 255);
                }
                bool marked = cell->mark[0] != '\0' && strstr(label, cell->mark) == NULL;
                int mark_w = marked ? overlay_ui_text_width(canvas, cell->mark, 10, OVERLAY_FONT_BOLD) + 8 : 0;
                if (marked) {
                    overlay_ui_text(canvas, cell->mark, 10, OVERLAY_FONT_BOLD, cx + 6, cy + 7,
                        focus ? OVERLAY_UI_DIM : OVERLAY_UI_LABEL);
                }
                int size = 12;
                while (size > 9 && overlay_ui_text_width(canvas, label, size, OVERLAY_FONT_BOLD) > cw - 8 - mark_w) {
                    size--;
                }
                OverlayTextStyle chip = { size, OVERLAY_FONT_BOLD, 28, focus ? OVERLAY_UI_PRIMARY_INK : OVERLAY_UI_VALUE,
                    true };
                overlay_ui_line(canvas, label, &chip, cx + mark_w, cy, cw - mark_w);
                overlay_menu_add_hit(menu, HitSource, STRIP_MAX + ordinal + c, cx, cy, cw, 28);
            }
            ordinal += row->count;
            y += h + 8;
        }
    }
    draw_device(menu, canvas);
}

void overlay_menu_draw_picker(OverlayConsoleMenu *menu, OverlayCanvas *canvas) {
    const MenuStrings * s = overlay_menu_strings(menu);
    const int columns = menu->picker_pad ? 4 : 8;
    const int cell_w = menu->picker_pad ? 152 : 74;
    const int cell_h = 44;
    int count = overlay_menu_picker_count(menu);
    int rows_visible = (LIST_BOTTOM - LIST_TOP) / (cell_h + 6);
    int focus_row = menu->picker_focus / columns;
    int first_row = focus_row >= rows_visible ? focus_row - rows_visible + 1 : 0;
    for (int i = first_row * columns; i < count && i < (first_row + rows_visible) * columns; i++) {
        int column = i % columns;
        int row = i / columns - first_row;
        int x = LIST_X + column * (cell_w + 6);
        int y = LIST_TOP + row * (cell_h + 6);
        unsigned int code = overlay_menu_picker_code(menu, i);
        bool chosen = false;
        for (int c = 0; c < menu->picker_chord.count; c++) {
            chosen |= menu->picker_chord.code[c] == code;
        }
        bool focus = i == menu->picker_focus;
        if (focus) {
            overlay_ui_focus(canvas, x, y, cell_w, cell_h, 10);
        } else {
            overlay_ui_round(canvas, x, y, cell_w, cell_h, 10, chosen ? OVERLAY_UI_ACCENT : OVERLAY_UI_WHITE,
                chosen ? 255 : 20);
        }
        const CarafeKey* key = menu->picker_pad ? &menu->catalog->pads[i] : &menu->catalog->keys[i];
        const char* label = overlay_menu_pick(menu, key->label);
        int size = 15;
        while (size > 9 && overlay_ui_text_width(canvas, label, size, OVERLAY_FONT_BOLD) > cell_w - 6) {
            size--;
        }
        OverlayTextStyle style = { size, OVERLAY_FONT_BOLD, cell_h, focus ? OVERLAY_UI_PRIMARY_INK : OVERLAY_UI_VALUE, true };
        overlay_ui_line(canvas, label, &style, x, y, cell_w);
        overlay_menu_add_hit(menu, HitKey, i, x, y, cell_w, cell_h);
    }
    int top = LIST_TOP;
    overlay_ui_round(canvas, CARD_X, top, CARD_W, LIST_BOTTOM - top, 24, OVERLAY_UI_PANEL, 128);
    int x = CARD_X + 30;
    int width = CARD_W - 60;
    char title[TEXT_SIZE];
    snprintf(title, sizeof(title), s->button, carafe_source_names[menu->picker_source]);
    OverlayTextStyle head = { 24, OVERLAY_FONT_HEAVY, 29, OVERLAY_UI_INK, false };
    int y = overlay_ui_wrap(canvas, title, &head, x, top + 26, width) + 8;
    OverlayTextStyle body = { 16, OVERLAY_FONT_REGULAR, 24, OVERLAY_UI_TEXT, false };
    y = overlay_ui_wrap(canvas, menu->picker_pad ? s->pick_pad : s->pick_keys, &body, x, y, width) + 12;
    char chord[TEXT_SIZE];
    overlay_menu_chord_label(menu,  menu->picker_pad, &menu->picker_chord, chord, sizeof(chord));
    int cw = overlay_ui_text_width(canvas, chord, 16, OVERLAY_FONT_BOLD) + 28;
    overlay_ui_round(canvas, x, y, cw > width ? width : cw, 34, 17, OVERLAY_UI_FOCUS, 41);
    OverlayTextStyle chip = { 16, OVERLAY_FONT_BOLD, 34, OVERLAY_UI_CHIP, true };
    overlay_ui_line(canvas, chord, &chip, x, y, cw > width ? width : cw);
    int mode_h = 40;
    overlay_ui_round(canvas, x - 4, LIST_BOTTOM - 26 - mode_h, width + 8, mode_h, 12, OVERLAY_UI_LIVE, 30);
    OverlayTextStyle mode = { 14, OVERLAY_FONT_REGULAR, mode_h, OVERLAY_UI_LIVE, false };
    overlay_ui_line(canvas, s->live_controls, &mode, x + 10, LIST_BOTTOM - 26 - mode_h, 0);
}
