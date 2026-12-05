#include "overlay_surface.h"

enum {
    SCREEN_MARGIN_DIVISOR = 12,
    FONT_SCALE_DIVISOR = 128,
    SCREEN_TITLE_HEIGHT = OVERLAY_GLYPH_HEIGHT + OVERLAY_GLYPH_SPACING,
    MENU_ROW_HEIGHT = OVERLAY_GLYPH_HEIGHT + 3 * OVERLAY_GLYPH_SPACING,
};

static const OverlayColor screen_background = {42, 13, 25, 255};
static const OverlayColor screen_text = {255, 245, 248, 255};
static const OverlayColor progress_fill = {240, 163, 181, 255};
static const OverlayColor error_accent = {219, 110, 135, 255};
static const OverlayColor menu_shade = {20, 7, 9, 128};
static const OverlayColor menu_panel = {18, 6, 10, 235};
static const OverlayColor menu_selection = {142, 40, 70, 255};

static OverlayRect full_surface(const OverlaySurface *surface)
{
    return (OverlayRect){0, 0, surface->width, surface->height};
}

static int32_t shorter_side(const OverlaySurface *surface)
{
    return surface->width < surface->height ? surface->width : surface->height;
}

static OverlayRect inset_surface(const OverlaySurface *surface)
{
    int32_t margin = shorter_side(surface) / SCREEN_MARGIN_DIVISOR;
    return (OverlayRect){margin, margin, surface->width - 2 * margin, surface->height - 2 * margin};
}

static int32_t text_scale(const OverlaySurface *surface)
{
    return 1 + shorter_side(surface) / FONT_SCALE_DIVISOR;
}

static int32_t font_height(int32_t available, int32_t divisor)
{
    enum { MINIMUM_HEIGHT = 7, MAXIMUM_SCREEN_FONT = 128 };
    int32_t height = available / divisor;
    if (height < MINIMUM_HEIGHT)
        return MINIMUM_HEIGHT;
    return height > MAXIMUM_SCREEN_FONT ? MAXIMUM_SCREEN_FONT : height;
}

RuntimeStatus overlay_render_error(OverlaySurface *surface, const char *title, const char *detail)
{
    if (!overlay_surface_valid(surface) || !title || !detail) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    overlay_fill_rectangle(surface, full_surface(surface), screen_background);
    OverlayRect panel = inset_surface(surface);
    int32_t scale = text_scale(surface);
    int32_t detail_top = panel.y + panel.height / 3;
    OverlayRect title_box = {panel.x, panel.y, panel.width, detail_top - panel.y};
    OverlayRect detail_box = {panel.x, detail_top, panel.width, panel.height - title_box.height};
    overlay_draw_text(surface, title_box, title, scale, error_accent);
    overlay_draw_text(surface, detail_box, detail, scale, screen_text);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus draw_menu_rows(OverlaySurface *surface, OverlayFont *font, OverlayRect panel, int32_t scale,
                                   const char *const *items, size_t item_count, size_t selected_index)
{
    int32_t row_height = MENU_ROW_HEIGHT * scale;
    size_t visible_rows = (size_t)(panel.height / row_height);
    if (visible_rows > item_count) {
        visible_rows = item_count;
    }
    if (visible_rows == 0) {
        return RUNTIME_STATUS_OK;
    }
    size_t first_row = 0;
    if (selected_index != SIZE_MAX && selected_index >= visible_rows) {
        first_row = selected_index - visible_rows + 1;
    }
    OverlayRect row = {panel.x, panel.y, panel.width, row_height};
    for (size_t index = 0; index < visible_rows; ++index) {
        size_t item_index = first_row + index;
        if (item_index == selected_index) {
            overlay_fill_rectangle(surface, row, menu_selection);
        }
        OverlayRect label = {row.x + scale, row.y + scale, row.width - scale, row.height - scale};
        const char *text = items[item_index] ? items[item_index] : "";
        if (font) {
            RuntimeStatus status = overlay_font_draw(font, surface, label, text,
                                                     font_height(label.height, 1), screen_text);
            if (status != RUNTIME_STATUS_OK)
                return status;
        } else {
            overlay_draw_text(surface, label, text, scale, screen_text);
        }
        row.y += row_height;
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus overlay_render_menu_with_font(OverlaySurface *surface, OverlayFont *font, const char *title,
                                             const char *const *items, size_t item_count, size_t selected_index)
{
    if (!overlay_surface_valid(surface) || !title || (!items && item_count > 0) ||
        (selected_index != SIZE_MAX && selected_index >= item_count)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    overlay_fill_rectangle(surface, full_surface(surface), menu_shade);
    OverlayRect panel = inset_surface(surface);
    overlay_fill_rectangle(surface, panel, menu_panel);
    int32_t scale = text_scale(surface);
    int32_t title_height = SCREEN_TITLE_HEIGHT * scale;
    if (title_height > panel.height) {
        title_height = panel.height;
    }
    OverlayRect title_box = {panel.x, panel.y, panel.width, title_height};
    if (font) {
        RuntimeStatus status = overlay_font_draw(font, surface, title_box, title,
                                                 font_height(title_height, 1), progress_fill);
        if (status != RUNTIME_STATUS_OK)
            return status;
    } else {
        overlay_draw_text(surface, title_box, title, scale, progress_fill);
    }
    panel.y += title_height;
    panel.height -= title_height;
    return draw_menu_rows(surface, font, panel, scale, items, item_count, selected_index);
}

RuntimeStatus overlay_render_menu(OverlaySurface *surface, const char *title, const char *const *items,
                                  size_t item_count, size_t selected_index)
{
    return overlay_render_menu_with_font(surface, NULL, title, items, item_count, selected_index);
}

RuntimeStatus overlay_render_hud(OverlaySurface *surface, OverlayFont *font, const char *metrics)
{
    if (!overlay_surface_valid(surface) || !metrics)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    OverlayRect panel = inset_surface(surface);
    panel.width /= 3;
    panel.height /= 4;
    overlay_fill_rectangle(surface, panel, menu_panel);
    return overlay_font_draw(font, surface, panel, metrics, font_height(shorter_side(surface), 36), screen_text);
}
