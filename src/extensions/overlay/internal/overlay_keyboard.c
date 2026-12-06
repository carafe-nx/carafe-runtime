#include "overlay_ui.h"

#include <math.h>

enum { KEY_CHAR, KEY_ACTION, KEY_SHIFT, KEY_CAPS, KEY_CLOSE, KEY_ARROW };

struct osk_key
{
    const char *label, *shifted;
    unsigned short vk;
    unsigned char quarters;
    unsigned char kind;
};

#define ROWS 5
#define ROW_UNITS 15


#define C( label, shifted, vk ) { label, shifted, vk, 4, KEY_CHAR }
#define K( label, vk, quarters, kind ) { label, NULL, vk, quarters, kind }

static const struct osk_key row0[] =
{
    C( "`", "~", 0xc0 ), C( "1", "!", '1' ), C( "2", "@", '2' ), C( "3", "#", '3' ),
    C( "4", "$", '4' ), C( "5", "%", '5' ), C( "6", "^", '6' ), C( "7", "&", '7' ),
    C( "8", "*", '8' ), C( "9", "(", '9' ), C( "0", ")", '0' ), C( "-", "_", 0xbd ),
    C( "=", "+", 0xbb ), K( "Back", 0x08, 8, KEY_ACTION ), { NULL, NULL, 0, 0, 0 }
};
static const struct osk_key row1[] =
{
    K( "Tab", 0x09, 6, KEY_ACTION ),
    C( "q", "Q", 'Q' ), C( "w", "W", 'W' ), C( "e", "E", 'E' ), C( "r", "R", 'R' ),
    C( "t", "T", 'T' ), C( "y", "Y", 'Y' ), C( "u", "U", 'U' ), C( "i", "I", 'I' ),
    C( "o", "O", 'O' ), C( "p", "P", 'P' ), C( "[", "{", 0xdb ), C( "]", "}", 0xdd ),
    { "\\", "|", 0xdc, 6, KEY_CHAR }, { NULL, NULL, 0, 0, 0 }
};
static const struct osk_key row2[] =
{
    K( "Caps", 0, 7, KEY_CAPS ),
    C( "a", "A", 'A' ), C( "s", "S", 'S' ), C( "d", "D", 'D' ), C( "f", "F", 'F' ),
    C( "g", "G", 'G' ), C( "h", "H", 'H' ), C( "j", "J", 'J' ), C( "k", "K", 'K' ),
    C( "l", "L", 'L' ), C( ";", ":", 0xba ), C( "'", "\"", 0xde ),
    K( "Enter", 0x0d, 9, KEY_ACTION ), { NULL, NULL, 0, 0, 0 }
};
static const struct osk_key row3[] =
{
    K( "Shift", 0, 9, KEY_SHIFT ),
    C( "z", "Z", 'Z' ), C( "x", "X", 'X' ), C( "c", "C", 'C' ), C( "v", "V", 'V' ),
    C( "b", "B", 'B' ), C( "n", "N", 'N' ), C( "m", "M", 'M' ), C( ",", "<", 0xbc ),
    C( ".", ">", 0xbe ), C( "/", "?", 0xbf ), K( "Shift", 0, 11, KEY_SHIFT ), { NULL, NULL, 0, 0, 0 }
};
static const struct osk_key row4[] =
{
    K( "Esc", 0x1b, 6, KEY_ACTION ), K( "Space", 0x20, 24, KEY_ACTION ),
    K( "<", 0x25, 4, KEY_ARROW ), K( "v", 0x28, 4, KEY_ARROW ), K( "^", 0x26, 4, KEY_ARROW ),
    K( ">", 0x27, 4, KEY_ARROW ), K( "Del", 0x2e, 6, KEY_ACTION ),
    K( "Close", 0, 8, KEY_CLOSE ), { NULL, NULL, 0, 0, 0 }
};
static const struct osk_key *const rows[ROWS] = { row0, row1, row2, row3, row4 };

#define PANEL    0xff15171cu
#define BORDER   0xff3a3f4bu
#define KEY      0xff2e323bu
#define SPECIAL  0xff23262du
#define SELECTED 0xff1e88e5u
#define ACTIVE   0xff3d5a80u
#define TEXT     0xfff2f4f8u
#define DIM      0xff9aa3b2u

typedef struct KeyboardLayout {
    int unit;
    int key_height;
    int gap;
    int padding;
    int hint;
    int width;
    int height;
    int x;
    int y;
} KeyboardLayout;

static KeyboardLayout layout(const OverlaySurface *surface, bool at_top)
{
    float scale = fminf(surface->height / 720.0f, surface->width / 1000.0f);
    KeyboardLayout result = {
        .unit = (int)(64 * scale), .key_height = (int)(50 * scale), .gap = (int)(6 * scale),
        .padding = (int)(12 * scale), .hint = (int)(30 * scale),
    };
    if (result.gap < 2)
        result.gap = 2;
    result.width = ROW_UNITS * result.unit + 2 * result.padding;
    result.height = result.hint + ROWS * result.key_height + (ROWS - 1) * result.gap + 2 * result.padding;
    result.x = (surface->width - result.width) / 2;
    result.y = at_top ? result.padding : surface->height - result.height - result.padding;
    if (result.y < 0)
        result.y = 0;
    return result;
}

static void arrow(OverlaySurface *surface, int center_x, int center_y, int size, uint16_t code)
{
    for (int y = -size; y <= size; ++y) {
        for (int x = -size; x <= size; ++x) {
            float along = code == 0x25 ? -x : code == 0x27 ? x : code == 0x26 ? -y : y;
            float across = fabsf((float)(code == 0x25 || code == 0x27 ? y : x));
            float inside = (size - along) * 0.6f - across;
            int pixel_x = center_x + x;
            int pixel_y = center_y + y;
            if (along < -size * 0.6f || inside <= -0.5f || pixel_x < 0 || pixel_y < 0 ||
                pixel_x >= surface->width || pixel_y >= surface->height)
                continue;
            uint8_t *pixel = surface->pixels + (size_t)pixel_y * surface->stride + (size_t)pixel_x * 4;
            overlay_blend_pixel(pixel, overlay_ui_color(TEXT, inside >= 0.5f ? 255 : (unsigned)((inside + 0.5f) * 255)));
        }
    }
}

static void draw_key_background(OverlaySurface *surface, OverlayRect key, int radius, uint32_t color)
{
    if (radius < 1) {
        overlay_fill_rectangle(surface, key, overlay_ui_color(color, 255));
        return;
    }
    for (int y = key.y < 0 ? 0 : key.y; y < key.y + key.height && y < surface->height; ++y) {
        int upper = key.y + radius, lower = key.y + key.height - radius - 1;
        int delta_y = y < upper ? upper - y : y > lower ? y - lower : 0;
        for (int x = key.x < 0 ? 0 : key.x; x < key.x + key.width && x < surface->width; ++x) {
            int left = key.x + radius, right = key.x + key.width - radius - 1;
            int delta_x = x < left ? left - x : x > right ? x - right : 0;
            float distance = sqrtf((float)delta_x * delta_x + (float)delta_y * delta_y);
            if (distance >= radius + 0.5f)
                continue;
            unsigned alpha = distance <= radius - 0.5f ? 255 : (unsigned)((radius + 0.5f - distance) * 255);
            uint8_t *pixel = surface->pixels + (size_t)y * surface->stride + (size_t)x * 4;
            overlay_blend_pixel(pixel, overlay_ui_color(color, alpha));
        }
    }
}

static void draw_key(OverlayCanvas *canvas, const KeyboardLayout *geometry, const OverlayKeyboardVisual *state,
                     size_t row, size_t column, int quarters)
{
    const struct osk_key *key = &rows[row][column];
    int x = geometry->x + geometry->padding + quarters * geometry->unit / 4 + geometry->gap / 2;
    int y = geometry->y + geometry->padding + geometry->hint + (int)row * (geometry->key_height + geometry->gap);
    int width = key->quarters * geometry->unit / 4 - geometry->gap;
    int height = geometry->key_height;
    uint32_t color = key->kind == KEY_CHAR ? KEY : SPECIAL;
    if ((key->kind == KEY_SHIFT && state->shift) || (key->kind == KEY_CAPS && state->caps))
        color = ACTIVE;
    if (row == state->row && column == state->column)
        color = SELECTED;
    draw_key_background(canvas->surface, (OverlayRect){x, y, width, height}, height / 8, color);
    if (key->kind == KEY_ARROW) {
        arrow(canvas->surface, x + width / 2, y + height / 2, height / 5, key->vk);
        return;
    }
    bool letter = key->kind == KEY_CHAR && key->vk >= 'A' && key->vk <= 'Z';
    bool shifted = letter ? state->shift != state->caps : state->shift;
    const char *label = key->kind == KEY_CHAR && shifted ? key->shifted : key->label;
    int size = (int)(height * 0.42f);
    OverlayTextStyle style = {key->kind == KEY_CHAR ? size : (int)(size * 0.8f), OVERLAY_FONT_REGULAR, height, TEXT, true};
    overlay_ui_line(canvas, label, &style, x, y, width);
}

RuntimeStatus overlay_render_keyboard(OverlaySurface *surface, OverlayFont *font, const OverlayKeyboardVisual *state)
{
    if (!overlay_surface_valid(surface) || !state)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (!state->visible)
        return RUNTIME_STATUS_OK;
    KeyboardLayout geometry = layout(surface, state->at_top);
    if (geometry.unit <= geometry.gap || geometry.key_height < 5)
        return RUNTIME_STATUS_OK;
    OverlayCanvas canvas = {.surface = surface, .font = font, .scale = 1.0f};
    OverlayRect panel = {geometry.x, geometry.y, geometry.width, geometry.height};
    overlay_fill_rectangle(surface, panel, overlay_ui_color(BORDER, 255));
    OverlayRect inset = {panel.x + 1, panel.y + 1, panel.width - 2, panel.height - 2};
    overlay_fill_rectangle(surface, inset, overlay_ui_color(PANEL, 255));
    const OverlayTextStyle hint = {geometry.hint / 2, OVERLAY_FONT_BOLD, geometry.hint, DIM, true};
    overlay_ui_line(&canvas, "A type   B back   Y space   X shift   L R cursor   + enter   ZL ZR move   - close",
                    &hint, panel.x, panel.y + geometry.padding - 2, panel.width);
    for (size_t row = 0; row < ROWS; ++row) {
        int quarters = 0;
        for (size_t column = 0; rows[row][column].label; ++column) {
            draw_key(&canvas, &geometry, state, row, column, quarters);
            quarters += rows[row][column].quarters;
        }
    }
    return RUNTIME_STATUS_OK;
}
