#include "overlay_error_text.h"
#include "overlay_ui.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#define SCREEN_HEIGHT OVERLAY_UI_HEIGHT
#define SCREEN_WIDTH OVERLAY_UI_WIDTH
#define NAME_SIZE OVERLAY_PATH_CAPACITY
#define MAX_BUTTONS 3
#define MAX_ROWS 6

#define MARGIN 72
#define TEXT_WIDTH 600
#define ICON_SIZE 168
#define ICON_RADIUS 32
#define BUTTON_HEIGHT 64
#define BUTTON_RADIUS 16
#define BUTTON_GAP 16
#define BUTTON_PAD 30
#define BUTTON_FOCUS_PAD 14
#define GLYPH_SIZE 34
#define CARD_WIDTH 440
#define CARD_X (SCREEN_WIDTH - MARGIN - CARD_WIDTH)
#define CARD_RADIUS 24
#define CARD_PAD_X 36
#define CARD_PAD_Y 40

typedef struct Button {
    int x;
    int y;
    int width;
    const char *label;
} Button;

static const struct {
    unsigned int code;
    const char* name;
} CODE_NAMES[] = {
    { 0x00000003u, "abort" },
    { 0x80000003u, "breakpoint" },
    { 0xC0000005u, "access violation" },
    { 0xC0000017u, "no memory" },
    { 0xC000001Du, "illegal instruction" },
    { 0xC000007Bu, "bad image" },
    { 0xC0000094u, "integer divide by zero" },
    { 0xC00000FDu, "stack overflow" },
    { 0xC000012Du, "commitment limit" },
    { 0xC0000135u, "DLL not found" },
    { 0xC0000139u, "entry point not found" },
    { 0xC0000142u, "DLL init failed" },
    { 0xC0000409u, "stack buffer overrun" },
    { 0xE06D7363u, "C++ exception" },
};

static OverlayErrorKind classify(const OverlayErrorReport *report) {
    if (report->native_failure) {
        return KindSystem;
    }
    switch (report->code) {
    case 0xC0000017u:
    case 0xC000012Du:
        return KindMemory;
    case 0xC000007Bu:
    case 0xC0000135u:
    case 0xC0000139u:
    case 0xC0000142u:
        return KindSetup;
    default:
        break;
    }
    return report->thread_refused ? KindThreads : KindCrash;
}

static void draw_icon(OverlayCanvas *canvas, const OverlaySurface *cover, const char *game_title, int left, int top) {
    if (!cover) {
        overlay_ui_round(canvas, left, top, ICON_SIZE, ICON_SIZE, ICON_RADIUS, OVERLAY_UI_ACCENT, 255);
        char initial[8] = "";
        const unsigned char* first = (const unsigned char*)game_title;
        size_t length = *first >= 0xF0 ? 4 : *first >= 0xE0 ? 3 : *first >= 0xC0 ? 2 : 1;
        snprintf(initial, sizeof(initial), "%.*s", (int)length, game_title);
        OverlayTextStyle style = { 64, OVERLAY_FONT_HEAVY, ICON_SIZE, OVERLAY_UI_INK, true };
        overlay_ui_line(canvas, initial, &style, left, top, ICON_SIZE);
        return;
    }
    overlay_ui_picture(canvas, cover, left, top, ICON_SIZE, ICON_RADIUS);
}

static void code_text(const OverlayErrorReport *report, char* out, size_t size) {
    if (classify(report) == KindSystem) {
        snprintf(out, size, "ESR 0x%08X", report->code);
        return;
    }
    for (size_t i = 0; i < sizeof(CODE_NAMES) / sizeof(CODE_NAMES[0]); i++) {
        if (CODE_NAMES[i].code == report->code) {
            snprintf(out, size, report->code < 0x100 ? "%u %s" : "0x%08X %s", report->code, CODE_NAMES[i].name);
            return;
        }
    }
    snprintf(out, size, report->code < 0x100 ? "%u" : "0x%08X", report->code);
}

static bool repeated(const OverlayErrorReport *report)
{
    return !report->trial && classify(report) != KindSetup && report->repeated;
}

static size_t available_actions(const OverlayErrorReport *report, OverlayErrorAction *actions)
{
    size_t count = 0;
    bool can_restart = classify(report) != KindSetup;
    if (report->trial) {
        actions[count++] = OVERLAY_ERROR_REVERT;
        actions[count++] = OVERLAY_ERROR_KEEP;
    } else if (can_restart) {
        actions[count++] = repeated(report) ? OVERLAY_ERROR_RECOMMENDED : OVERLAY_ERROR_RESTART;
        if (report->settings_available)
            actions[count++] = OVERLAY_ERROR_SETTINGS;
    }
    actions[count++] = OVERLAY_ERROR_EXIT;
    return count;
}

OverlayErrorAction overlay_error_action(const OverlayErrorReport *report, size_t action_index)
{
    OverlayErrorAction actions[MAX_BUTTONS];
    if (!report || action_index >= available_actions(report, actions))
        return OVERLAY_ERROR_NO_ACTION;
    return actions[action_index];
}

static void layout_buttons(OverlayCanvas *canvas, const OverlayErrorStrings *strings,
                           const OverlayErrorAction *actions, Button *buttons, size_t count)
{
    const char *const labels[] = {
        [OVERLAY_ERROR_RESTART] = strings->restart, [OVERLAY_ERROR_EXIT] = strings->exit,
        [OVERLAY_ERROR_SETTINGS] = strings->settings, [OVERLAY_ERROR_REVERT] = strings->revert,
        [OVERLAY_ERROR_KEEP] = strings->keep, [OVERLAY_ERROR_RECOMMENDED] = strings->recommended,
    };
    int x = MARGIN;
    for (size_t index = 0; index < count; ++index) {
        const char *label = labels[actions[index]];
        int width = BUTTON_FOCUS_PAD + GLYPH_SIZE + 12 +
            overlay_ui_text_width(canvas, label, 22, OVERLAY_FONT_BOLD) + BUTTON_PAD;
        buttons[index] = (Button){x, SCREEN_HEIGHT - MARGIN - BUTTON_HEIGHT, width, label};
        x += width + BUTTON_GAP;
    }
}

static void draw_button(OverlayCanvas *canvas, const Button* button, bool focused) {
    OverlayTextStyle label = { 22, OVERLAY_FONT_BOLD, BUTTON_HEIGHT, focused ? OVERLAY_UI_PRIMARY_INK : OVERLAY_UI_INK,
        false };
    if (!focused) {
        overlay_ui_round(canvas, button->x, button->y, button->width, BUTTON_HEIGHT, BUTTON_RADIUS, OVERLAY_UI_WHITE,
            18);
        overlay_ui_stroke(canvas, button->x, button->y, button->width, BUTTON_HEIGHT, BUTTON_RADIUS, 2,
            OVERLAY_UI_WHITE, 36);
        label.centered = true;
        overlay_ui_line(canvas, button->label, &label, button->x, button->y, button->width);
        return;
    }
    overlay_ui_focus(canvas, button->x, button->y, button->width, BUTTON_HEIGHT, BUTTON_RADIUS);
    int glyph_x = button->x + BUTTON_FOCUS_PAD;
    int glyph_y = button->y + (BUTTON_HEIGHT - GLYPH_SIZE) / 2;
    overlay_ui_round(canvas, glyph_x, glyph_y, GLYPH_SIZE, GLYPH_SIZE, GLYPH_SIZE / 2, OVERLAY_UI_PRIMARY_INK, 255);
    OverlayTextStyle glyph = { 19, OVERLAY_FONT_HEAVY, GLYPH_SIZE, OVERLAY_UI_INK, true };
    overlay_ui_line(canvas, "A", &glyph, glyph_x, glyph_y, GLYPH_SIZE);
    overlay_ui_line(canvas, button->label, &label, glyph_x + GLYPH_SIZE + 12, button->y, 0);
}

static bool value_break(char character)
{
    return character == ' ' || character == '/' || character == '\\';
}

static int diagnostic_value(OverlayCanvas *canvas, const char *text, const OverlayTextStyle *style,
                            int x, int top, int width)
{
    enum { DETAIL_LINE_LIMIT = 3 };
    char line[NAME_SIZE];
    for (int row = 0; *text && row < DETAIL_LINE_LIMIT; ++row) {
        size_t used = 0;
        size_t breakpoint = 0;
        while (text[used]) {
            size_t bytes = overlay_ui_character_size(text + used);
            if (used + bytes >= sizeof(line))
                break;
            memcpy(line + used, text + used, bytes);
            line[used + bytes] = '\0';
            if (used && overlay_ui_text_width(canvas, line, style->size, style->weight) > width)
                break;
            if (value_break(text[used]))
                breakpoint = used + bytes;
            used += bytes;
        }
        if (row + 1 == DETAIL_LINE_LIMIT && text[used]) {
            static const char ellipsis[] = "…";
            size_t limit = sizeof(line) - sizeof(ellipsis);
            if (used > limit)
                used = limit;
            while (used && ((unsigned char)text[used] & 0xC0u) == 0x80u)
                --used;
            do {
                memcpy(line + used, ellipsis, sizeof(ellipsis));
                if (!used || overlay_ui_text_width(canvas, line, style->size, style->weight) <= width)
                    break;
                do {
                    --used;
                } while (used && ((unsigned char)text[used] & 0xC0u) == 0x80u);
            } while (true);
            overlay_ui_line(canvas, line, style, x, top, width);
            return top + style->line_height;
        }
        if (text[used] && breakpoint)
            used = breakpoint;
        line[used] = '\0';
        overlay_ui_line(canvas, line, style, x, top, width);
        top += style->line_height;
        text += used;
        while (*text == ' ')
            ++text;
    }
    return top;
}

static void draw_card(OverlayCanvas *canvas, const OverlayErrorReport *report, const OverlayErrorStrings *strings, const OverlaySurface *cover) {
    const char *game_title = report->game_title && *report->game_title ? report->game_title : strings->fallback_title;
    const char* labels[MAX_ROWS];
    char values[MAX_ROWS][NAME_SIZE];
    int rows = 0;
    if (report->missing_dll && report->missing_dll[0] != '\0') {
        labels[rows] = strings->missing;
        snprintf(values[rows++], NAME_SIZE, "%s", report->missing_dll);
    }
    labels[rows] = strings->code;
    code_text(report, values[rows++], NAME_SIZE);
    if (report->module && report->module[0] != '\0') {
        labels[rows] = strings->module;
        snprintf(values[rows++], NAME_SIZE, "%s", report->module);
    }
    if (report->native_failure && report->native_pc) {
        labels[rows] = "PC";
        snprintf(values[rows++], NAME_SIZE, "0x%" PRIXPTR, report->native_pc);
    }
    labels[rows] = strings->played;
    snprintf(values[rows++], NAME_SIZE, "%02u:%02u", report->elapsed_seconds / 60, report->elapsed_seconds % 60);

    if (report->log_path && *report->log_path) {
        labels[rows] = overlay_error_log_label(report->language);
        snprintf(values[rows++], NAME_SIZE, "%s", report->log_path);
    }
    const OverlayTextStyle label_style = { 17, OVERLAY_FONT_REGULAR, 26, OVERLAY_UI_LABEL, false };
    const OverlayTextStyle value_style = { 17, OVERLAY_FONT_REGULAR, 26, OVERLAY_UI_VALUE, false };
    const int inner_x = CARD_X + CARD_PAD_X;
    const int inner_width = CARD_WIDTH - 2 * CARD_PAD_X;
    int label_width = 0;
    for (int i = 0; i < rows; i++) {
        int w = overlay_ui_text_width(canvas, labels[i], label_style.size, label_style.weight);
        label_width = w > label_width ? w : label_width;
    }
    const int value_x = inner_x + label_width + 18;
    const int value_width = inner_width - label_width - 18;
    int details_height = 0;
    OverlayCanvas measure = *canvas;
    measure.surface = NULL;
    for (int i = 0; i < rows; i++) {
        details_height += diagnostic_value(&measure, values[i], &value_style, 0, 0, value_width) + (i ? 6 : 0);
    }

    const int card_y = MARGIN;
    const int card_height = SCREEN_HEIGHT - 2 * MARGIN;
    overlay_ui_round(canvas, CARD_X, card_y, CARD_WIDTH, card_height, CARD_RADIUS, OVERLAY_UI_PANEL, 107);
    overlay_ui_stroke(canvas, CARD_X, card_y, CARD_WIDTH, card_height, CARD_RADIUS, 1, OVERLAY_UI_WHITE, 20);

    int y = card_y + CARD_PAD_Y;
    draw_icon(canvas, cover, game_title, CARD_X + (CARD_WIDTH - ICON_SIZE) / 2, y);
    y += ICON_SIZE + 22;
    const OverlayTextStyle name = { 26, OVERLAY_FONT_BOLD, 31, OVERLAY_UI_INK, true };
    y = overlay_ui_wrap(canvas, game_title, &name, inner_x, y, inner_width) + 14;
    const char* chip_text = report->trial ? strings->trial_chip : strings->closed;
    const OverlayTextStyle chip = { 16, OVERLAY_FONT_BOLD, 34, OVERLAY_UI_CHIP, true };
    int chip_width = overlay_ui_text_width(canvas, chip_text, chip.size, chip.weight) + 28;
    int chip_x = CARD_X + (CARD_WIDTH - chip_width) / 2;
    overlay_ui_round(canvas, chip_x, y, chip_width, chip.line_height, chip.line_height / 2, OVERLAY_UI_FOCUS, 41);
    overlay_ui_line(canvas, chip_text, &chip, chip_x, y, chip_width);

    y = card_y + card_height - CARD_PAD_Y - details_height;
    overlay_ui_round(canvas, inner_x, y - 18, inner_width, 1, 0, OVERLAY_UI_WHITE, 40);
    for (int i = 0; i < rows; i++) {
        overlay_ui_line(canvas, labels[i], &label_style, inner_x, y, 0);
        y = diagnostic_value(canvas, values[i], &value_style, value_x, y, value_width) + 6;
    }
}

static void render(OverlayCanvas *canvas, const OverlayErrorReport *report, const OverlaySurface *cover,
                   const char *custom_title, const char *custom_detail, size_t focus)
{
    const OverlayErrorStrings *strings = overlay_error_strings(report->language);
    const OverlayErrorKindText *text = report->trial ? &strings->trial : &strings->kinds[classify(report)];
    OverlayErrorAction actions[MAX_BUTTONS];
    Button buttons[MAX_BUTTONS];
    size_t count = available_actions(report, actions);
    layout_buttons(canvas, strings, actions, buttons, count);
    const OverlayTextStyle title = { 40, OVERLAY_FONT_HEAVY, 46, OVERLAY_UI_INK, false };
    const OverlayTextStyle body = { 22, OVERLAY_FONT_REGULAR, 32, OVERLAY_UI_TEXT, false };
    const OverlayTextStyle hint = { 19, OVERLAY_FONT_REGULAR, 28, OVERLAY_UI_HINT, false };
    overlay_ui_background(canvas, 255);

    int y = MARGIN;
    y = overlay_ui_wrap(canvas, custom_title ? custom_title : text->title, &title, MARGIN, y, TEXT_WIDTH) + 18;
    y = overlay_ui_wrap(canvas, custom_detail ? custom_detail : text->body, &body, MARGIN, y, TEXT_WIDTH) + 18;
    overlay_ui_wrap(canvas, repeated(report) ? strings->again : text->hint, &hint, MARGIN, y, TEXT_WIDTH);

    for (size_t i = 0; i < count; i++) {
        draw_button(canvas, &buttons[i], i == focus);
    }
    draw_card(canvas, report, strings, cover);
}

RuntimeStatus overlay_render_error_report(OverlaySurface *surface, OverlayFont *font, const OverlaySurface *cover,
                                           const OverlayErrorReport *report, size_t focused_action)
{
    if (!overlay_surface_valid(surface) || !report || (cover && !overlay_surface_valid(cover)) ||
        (focused_action != SIZE_MAX && overlay_error_action(report, focused_action) == OVERLAY_ERROR_NO_ACTION))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    overlay_font_select_language(font, report->language && strcmp(report->language, "auto") != 0
                                 ? report->language : overlay_system_language());
    OverlayCanvas canvas = overlay_ui_canvas(surface, font);
    render(&canvas, report, cover, NULL, NULL, focused_action);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus overlay_render_error(OverlaySurface *surface, const char *title, const char *detail)
{
    if (!overlay_surface_valid(surface) || !title || !detail)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    OverlayFont *font = NULL;
    OverlayCover *cover = NULL;
    (void)overlay_font_load(NULL, &font);
    (void)overlay_cover_load(NULL, &cover);
    const char *language = overlay_system_language();
    OverlayErrorReport report = {.language = language};
    overlay_font_select_language(font, language);
    OverlayCanvas canvas = overlay_ui_canvas(surface, font);
    render(&canvas, &report, cover ? overlay_cover_surface(cover) : NULL, title, detail, 0);
    overlay_cover_destroy(cover);
    overlay_font_destroy(font);
    return RUNTIME_STATUS_OK;
}
