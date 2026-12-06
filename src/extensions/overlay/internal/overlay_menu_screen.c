#include "overlay_menu_view.h"

#include <stdio.h>
#include <string.h>

void overlay_menu_draw_glyph(OverlayCanvas *canvas, int x, int y, const char* label, uint32_t fill, uint32_t ink) {
    int width = overlay_ui_text_width(canvas, label, 12, OVERLAY_FONT_HEAVY);
    int w = width + 12 < 24 ? 24 : width + 12;
    overlay_ui_round(canvas, x, y, w, 24, 12, fill, 255);
    OverlayTextStyle style = { 12, OVERLAY_FONT_HEAVY, 24, ink, true };
    overlay_ui_line(canvas, label, &style, x, y, w);
}

int overlay_menu_draw_hint(OverlayCanvas *canvas, int x, int y, const char* key, const char* label) {
    overlay_menu_draw_glyph(canvas, x, y, key, OVERLAY_UI_PRIMARY_INK, OVERLAY_UI_INK);
    int glyph = overlay_ui_text_width(canvas, key, 12, OVERLAY_FONT_HEAVY) + 12;
    glyph = glyph < 24 ? 24 : glyph;
    OverlayTextStyle style = { 14, OVERLAY_FONT_REGULAR, 24, OVERLAY_UI_HINT, false };
    overlay_ui_line(canvas, label, &style, x + glyph + 6, y, 0);
    return x + glyph + 6 + overlay_ui_text_width(canvas, label, 14, OVERLAY_FONT_REGULAR) + 18;
}

void overlay_menu_add_hit(OverlayConsoleMenu *menu, HitKind kind, int value, int x, int y, int w, int h) {
    if (menu->hit_count < MAX_HITS) {
        menu->hits[menu->hit_count++] = (Hit){ kind, value, x, y, w, h };
    }
}

static int draw_button_at(OverlayConsoleMenu *menu, OverlayCanvas *canvas, int x, const char* glyph, const char* label, int style, ButtonId id) {
    int glyph_w = glyph != NULL ? 34 + 12 : 0;
    int width = (glyph != NULL ? 14 : 30) + glyph_w + overlay_ui_text_width(canvas, label, 22, OVERLAY_FONT_BOLD) + 30;
    uint32_t fill = style == 1 ? OVERLAY_UI_INK : style == 2 ? OVERLAY_UI_RESTART : OVERLAY_UI_WHITE;
    uint32_t ink = style == 1 ? OVERLAY_UI_PRIMARY_INK : style == 2 ? OVERLAY_UI_RESTART_INK : OVERLAY_UI_INK;
    if (style == 0) {
        overlay_ui_round(canvas, x, BUTTONS_Y, width, BUTTON_H, 16, OVERLAY_UI_WHITE, 18);
        overlay_ui_stroke(canvas, x, BUTTONS_Y, width, BUTTON_H, 16, 2, OVERLAY_UI_WHITE, 36);
    } else {
        overlay_ui_round(canvas, x, BUTTONS_Y, width, BUTTON_H, 16, fill, 255);
    }
    int text_x = x + (glyph != NULL ? 14 : 30);
    if (glyph != NULL) {
        uint32_t glyph_fill = style == 2 ? OVERLAY_UI_RESTART_INK : OVERLAY_UI_PRIMARY_INK;
        uint32_t glyph_ink = style == 2 ? OVERLAY_UI_RESTART : OVERLAY_UI_INK;
        overlay_ui_circle(canvas, text_x + 17, BUTTONS_Y + BUTTON_H / 2, 17, glyph_fill, 255);
        OverlayTextStyle g = { 19, OVERLAY_FONT_HEAVY, 34, glyph_ink, true };
        overlay_ui_line(canvas, glyph, &g, text_x, BUTTONS_Y + (BUTTON_H - 34) / 2, 34);
        text_x += glyph_w;
    }
    OverlayTextStyle s = { 22, OVERLAY_FONT_BOLD, BUTTON_H, ink, false };
    overlay_ui_line(canvas, label, &s, text_x, BUTTONS_Y, 0);
    overlay_menu_add_hit(menu, HitButton, id, x, BUTTONS_Y, width, BUTTON_H);
    return x + width + 16;
}

static void draw_header(OverlayConsoleMenu *menu, OverlayCanvas *canvas) {
    const MenuStrings * s = overlay_menu_strings(menu);
    int x = LIST_X;
    if (menu->cover != NULL) {
        overlay_ui_picture(canvas, overlay_cover_surface(menu->cover), x, 36, 48, 12);
    } else {
        overlay_ui_round(canvas, x, 36, 48, 48, 12, OVERLAY_UI_ACCENT, 255);
    }
    x += 64;
    OverlayTextStyle name = { 21, OVERLAY_FONT_BOLD, 26, OVERLAY_UI_INK, false };
    overlay_ui_line(canvas, menu->current.title[0] ? menu->current.title : "Carafe", &name, x, 38, 0);
    char subline[TEXT_SIZE];
    int pending = overlay_menu_pending_count(menu);
    if ((menu->failure != CarafeKindNone)) {
        snprintf(subline, sizeof(subline), "%s", s->failed);
    } else if (pending > 0) {
        snprintf(subline, sizeof(subline), s->pending[overlay_menu_plural(menu, pending)], pending);
    } else {
        snprintf(subline, sizeof(subline), "%s", s->running);
    }
    OverlayTextStyle sub = { 14, OVERLAY_FONT_REGULAR, 20, pending > 0 && !(menu->failure != CarafeKindNone) ? OVERLAY_UI_RESTART : OVERLAY_UI_LABEL,
        false };
    overlay_ui_line(canvas, subline, &sub, x, 64, 0);

    if (menu->group >= 0 || menu->picker || menu->reg) {
        int bx = 1208;
        const CarafeSection* section = overlay_menu_tab_section(menu, menu->tab);
        const char* parent = section != NULL ? overlay_menu_pick(menu, section->name) : "";
        char title[TEXT_SIZE];
        if (menu->reg) {
            snprintf(title, sizeof(title), "%s", overlay_menu_registry_strings(menu)->title);
        } else if (menu->picker) {
            snprintf(title, sizeof(title), s->button, carafe_source_names[menu->picker_source]);
        } else {
            snprintf(title, sizeof(title), "%s", overlay_menu_pick(menu, menu->catalog->groups[menu->group].name));
        }
        int title_w = overlay_ui_text_width(canvas, title, 20, OVERLAY_FONT_BOLD);
        bx -= title_w;
        overlay_ui_text(canvas, title, 20, OVERLAY_FONT_BOLD, bx, 45, OVERLAY_UI_INK);
        char crumb[TEXT_SIZE];
        snprintf(crumb, sizeof(crumb), "%s ›", parent);
        int crumb_w = overlay_ui_text_width(canvas, crumb, 17, OVERLAY_FONT_REGULAR);
        bx -= crumb_w + 10;
        overlay_ui_text(canvas, crumb, 17, OVERLAY_FONT_REGULAR, bx, 48, OVERLAY_UI_HINT);
        const char* back = menu->reg && menu->reg_hive >= 0 ? overlay_menu_registry_strings(menu)->up : s->back;
        int back_w = 24 + 8 + overlay_ui_text_width(canvas, back, 15, OVERLAY_FONT_BOLD) + 18;
        bx -= back_w + 14;
        overlay_ui_round(canvas, bx, 42, back_w, 36, 12, OVERLAY_UI_WHITE, 18);
        overlay_menu_draw_glyph(canvas, bx + 6, 48, "B", OVERLAY_UI_PRIMARY_INK, OVERLAY_UI_INK);
        overlay_ui_text(canvas, back, 15, OVERLAY_FONT_BOLD, bx + 38, 50, OVERLAY_UI_INK);
        overlay_menu_add_hit(menu, HitButton, ButtonBack, bx, 42, back_w, 36);
        return;
    }
    int count = overlay_menu_tab_count(menu);
    int widths[16];
    int total = 34 + 8 + 34;
    for (int i = 0; i < count && i < 16; i++) {
        const char* label = overlay_menu_tab_is_try(menu, i) ? s->what_to_try : overlay_menu_pick(menu, overlay_menu_tab_section(menu, i)->name);
        widths[i] = overlay_ui_text_width(canvas, label, 16, OVERLAY_FONT_BOLD) + 28;
        total += widths[i] + 4;
    }
    int tx = 1208 - total;
    overlay_ui_stroke(canvas, tx, 43, 34, 26, 8, 2, OVERLAY_UI_DIM, 255);
    OverlayTextStyle shoulder = { 13, OVERLAY_FONT_HEAVY, 26, OVERLAY_UI_HINT, true };
    overlay_ui_line(canvas, "L", &shoulder, tx, 43, 34);
    tx += 34 + 4;
    for (int i = 0; i < count && i < 16; i++) {
        const char* label = overlay_menu_tab_is_try(menu, i) ? s->what_to_try : overlay_menu_pick(menu, overlay_menu_tab_section(menu, i)->name);
        bool on = i == menu->tab;
        if (on) {
            overlay_ui_round(canvas, tx, 36, widths[i], 40, 12, OVERLAY_UI_FOCUS, 255);
        }
        OverlayTextStyle style = { 16, OVERLAY_FONT_BOLD, 40, on ? 0xFF22121Au : OVERLAY_UI_HINT, true };
        overlay_ui_line(canvas, label, &style, tx, 36, widths[i]);
        overlay_menu_add_hit(menu, HitTab, i, tx, 36, widths[i], 40);
        tx += widths[i] + 4;
    }
    overlay_ui_stroke(canvas, tx, 43, 34, 26, 8, 2, OVERLAY_UI_DIM, 255);
    overlay_ui_line(canvas, "R", &shoulder, tx, 43, 34);
}

static void draw_footer(OverlayConsoleMenu *menu, OverlayCanvas *canvas) {
    const MenuStrings * s = overlay_menu_strings(menu);
    int x = LIST_X;
    int pending = overlay_menu_pending_count(menu);
    if (menu->picker) {
        x = draw_button_at(menu, canvas, x, "+", s->done, 1, ButtonDone);
        draw_button_at(menu, canvas, x, NULL, s->clear, 0, ButtonClear);
    } else if ((menu->failure != CarafeKindNone)) {
        char label[TEXT_SIZE];
        if (pending > 0) {
            snprintf(label, sizeof(label), s->restart_count, pending);
        } else {
            snprintf(label, sizeof(label), "%s", s->restart);
        }
        x = draw_button_at(menu, canvas, x, "+", label, pending > 0 ? 2 : 1, ButtonRestart);
        draw_button_at(menu, canvas, x, NULL, s->to_error, 0, ButtonBack);
    } else {
        if (pending > 0 && menu->restart_available) {
            char label[TEXT_SIZE];
            snprintf(label, sizeof(label), s->restart_count, pending);
            x = draw_button_at(menu, canvas, x, "+", label, 2, ButtonRestart);
        }
        draw_button_at(menu, canvas, x, NULL, s->to_game, 0, ButtonGame);
    }
    int hx = CARD_X;
    int hy = BUTTONS_Y + 18;
    if (menu->reg) {
        const RegStrings *registry = overlay_menu_registry_strings(menu);
        hx = overlay_menu_draw_hint(canvas, hx, hy, "A", registry->open_change);
        hx = overlay_menu_draw_hint(canvas, hx, hy, "X", registry->new_value);
        hx = overlay_menu_draw_hint(canvas, hx, hy, "Y", registry->undo);
        overlay_menu_draw_hint(canvas, hx, hy, "−", registry->remove);
        overlay_menu_draw_hint(canvas, CARD_X, hy + 28, "B", registry->up);
        return;
    }
    if (menu->picker) {
        hx = overlay_menu_draw_hint(canvas, hx, hy, "A", menu->picker_pad ? s->choose : s->toggle);
        hx = overlay_menu_draw_hint(canvas, hx, hy, "Y", s->clear);
        overlay_menu_draw_hint(canvas, hx, hy, "B", s->cancel);
        return;
    }
    hx = overlay_menu_draw_hint(canvas, hx, hy, "A", s->change);
    hx = overlay_menu_draw_hint(canvas, hx, hy, "Y", s->reset);
    hx = overlay_menu_draw_hint(canvas, hx, hy, "L R", menu->group >= 0 ? s->pages : s->sections);
    overlay_menu_draw_hint(canvas, hx, hy, "B", menu->group >= 0 ? s->back : (menu->failure != CarafeKindNone) ? s->to_error : s->to_game);
}

RuntimeStatus overlay_console_menu_render(OverlayConsoleMenu *menu, OverlayFont *font, OverlaySurface *surface)
{
    if (!overlay_surface_valid(surface))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    const char *language = menu->current.language[0] && strcmp(menu->current.language, "auto") != 0
        ? menu->current.language : overlay_system_language();
    overlay_font_select_language(font, language);
    OverlayCanvas canvas = overlay_ui_canvas(surface, font);
    menu->scale = canvas.scale;
    menu->origin_x = canvas.origin_x;
    menu->origin_y = canvas.origin_y;
    menu->hit_count = 0;
    overlay_ui_background(&canvas, menu->failure == CarafeKindNone ? MENU_OPACITY : 255);
    draw_header(menu, &canvas);
    if (menu->picker)
        overlay_menu_draw_picker(menu, &canvas);
    else if (menu->reg)
        overlay_menu_draw_registry(menu, &canvas);
    else if (menu->group < 0 && overlay_menu_tab_is_controls(menu))
        overlay_menu_draw_controls(menu, &canvas);
    else
        overlay_menu_draw_list(menu, &canvas);
    draw_footer(menu, &canvas);
    if (menu->edit)
        overlay_menu_draw_editor(menu, &canvas);
    if (menu->confirm) {
        menu->hit_count = 0;
        overlay_menu_draw_confirm(menu, &canvas);
    }
    return RUNTIME_STATUS_OK;
}
