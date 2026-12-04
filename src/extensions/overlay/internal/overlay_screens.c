#include "overlay_surface.h"

enum {
    SCREEN_MARGIN_DIVISOR = 12,
    LOADING_BAR_HEIGHT_DIVISOR = 12,
    FONT_SCALE_DIVISOR = 128,
    SCREEN_TITLE_HEIGHT = OVERLAY_GLYPH_HEIGHT + OVERLAY_GLYPH_SPACING,
    MENU_ROW_HEIGHT = OVERLAY_GLYPH_HEIGHT + 3 * OVERLAY_GLYPH_SPACING,
};

static const OverlayColor screen_background = {42, 13, 25, 255};
static const OverlayColor screen_text = {255, 245, 248, 255};
static const OverlayColor secondary_text = {235, 214, 221, 255};
static const OverlayColor progress_track = {90, 26, 48, 255};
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

RuntimeStatus overlay_render_loading(OverlaySurface *surface, const char *title, const char *status,
                                     uint32_t progress)
{
    if (!overlay_surface_valid(surface) || !title || !status || progress > OVERLAY_PROGRESS_COMPLETE) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    overlay_fill_rectangle(surface, full_surface(surface), screen_background);
    OverlayRect panel = inset_surface(surface);
    int32_t scale = text_scale(surface);
    int32_t middle = panel.y + panel.height / 2;
    OverlayRect title_box = {panel.x, panel.y, panel.width, panel.height / 2};
    overlay_draw_text(surface, title_box, title, scale, screen_text);
    int32_t bar_height = 1 + panel.height / LOADING_BAR_HEIGHT_DIVISOR;
    int32_t bar_top = panel.y + panel.height - bar_height;
    OverlayRect status_box = {panel.x, middle, panel.width, bar_top - middle};
    overlay_draw_text(surface, status_box, status, scale, secondary_text);
    OverlayRect bar = {panel.x, bar_top, panel.width, bar_height};
    overlay_fill_rectangle(surface, bar, progress_track);
    bar.width = (int32_t)((int64_t)bar.width * progress / OVERLAY_PROGRESS_COMPLETE);
    overlay_fill_rectangle(surface, bar, progress_fill);
    return RUNTIME_STATUS_OK;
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

static void draw_menu_rows(OverlaySurface *surface, OverlayRect panel, int32_t scale, const char *const *items,
                           size_t item_count, size_t selected_index)
{
    int32_t row_height = MENU_ROW_HEIGHT * scale;
    size_t visible_rows = (size_t)(panel.height / row_height);
    if (visible_rows > item_count) {
        visible_rows = item_count;
    }
    if (visible_rows == 0) {
        return;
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
        OverlayRect label = {row.x + scale, row.y + scale, row.width - scale, OVERLAY_GLYPH_HEIGHT * scale};
        overlay_draw_text(surface, label, items[item_index] ? items[item_index] : "", scale, screen_text);
        row.y += row_height;
    }
}

RuntimeStatus overlay_render_menu(OverlaySurface *surface, const char *title, const char *const *items,
                                  size_t item_count, size_t selected_index)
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
    overlay_draw_text(surface, title_box, title, scale, progress_fill);
    panel.y += title_height;
    panel.height -= title_height;
    draw_menu_rows(surface, panel, scale, items, item_count, selected_index);
    return RUNTIME_STATUS_OK;
}
