#include "overlay_ui.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

enum {
    HUD_TEXT_SIZE = 16, HUD_LEFT = 8, HUD_TOP = 8, HUD_LINE = 20,
    HUD_GRAPH_WIDTH = 420, HUD_GRAPH_HEIGHT = 80, HUD_GRAPH_BOTTOM = 120,
    HUD_US_PER_MS = 1000, HUD_GRAPH_COLOR = 0xd3dadf, HUD_LABEL_COLOR = 0xc0c0c0,
};

static void draw_metric(OverlaySurface *surface, OverlayFont *font, const char *label, const char *value, int y)
{
    if (!value || !*value)
        return;
    const OverlayColor gray = overlay_ui_color(HUD_LABEL_COLOR, 255);
    const OverlayColor white = overlay_ui_color(OVERLAY_UI_WHITE, 255);
    int x = HUD_LEFT;
    if (label && *label) {
        x += overlay_font_measure_weight(font, label, HUD_TEXT_SIZE, OVERLAY_FONT_REGULAR).width + 8;
        overlay_font_draw_weight(font, surface, HUD_LEFT, y, label, HUD_TEXT_SIZE, OVERLAY_FONT_REGULAR, gray);
    }
    overlay_font_draw_weight(font, surface, x, y, value, HUD_TEXT_SIZE, OVERLAY_FONT_REGULAR, white);
}

static int graph_point(uint32_t value, uint32_t minimum, uint32_t maximum, int height)
{
    return maximum == minimum ? height / 2 :
        height - 1 - (int)((uint64_t)(value - minimum) * (height - 1) / (maximum - minimum));
}

static void draw_graph(OverlaySurface *surface, OverlayFont *font, const uint32_t *times, size_t count)
{
    if (!count || surface->height <= HUD_GRAPH_BOTTOM + HUD_GRAPH_HEIGHT || surface->width <= HUD_LEFT)
        return;
    int width = surface->width - HUD_LEFT < HUD_GRAPH_WIDTH ? surface->width - HUD_LEFT : HUD_GRAPH_WIDTH;
    if (count > (size_t)width) {
        times += count - (size_t)width;
        count = (size_t)width;
    }
    uint32_t minimum = times[0];
    uint32_t maximum = minimum;
    for (size_t index = 1; index < count; ++index) {
        minimum = times[index] < minimum ? times[index] : minimum;
        maximum = times[index] > maximum ? times[index] : maximum;
    }
    int top = surface->height - HUD_GRAPH_BOTTOM - HUD_GRAPH_HEIGHT;
    overlay_fill_rectangle(surface, (OverlayRect){HUD_LEFT, top, width, HUD_GRAPH_HEIGHT}, (OverlayColor){0, 0, 0, 191});
    OverlayColor line_color = overlay_ui_color(HUD_GRAPH_COLOR, 255);
    int previous = graph_point(times[0], minimum, maximum, HUD_GRAPH_HEIGHT);
    int left = HUD_LEFT + width - (int)count;
    for (size_t index = 0; index < count; ++index) {
        int point = graph_point(times[index], minimum, maximum, HUD_GRAPH_HEIGHT);
        int start = point < previous ? point : previous;
        int end = point > previous ? point : previous;
        overlay_fill_rectangle(surface, (OverlayRect){left + (int)index, top + start, 1, end - start + 1}, line_color);
        previous = point;
    }
    char range[80];
    snprintf(range, sizeof(range), "min %.1f ms     max %.1f ms", (double)minimum / HUD_US_PER_MS,
             (double)maximum / HUD_US_PER_MS);
    draw_metric(surface, font, NULL, range, top + HUD_GRAPH_HEIGHT + 4);
}

RuntimeStatus overlay_render_hud_metrics(OverlaySurface *surface, OverlayFont *font, const OverlayHudMetrics *metrics)
{
    if (!overlay_surface_valid(surface) || !metrics || (unsigned)metrics->mode > OVERLAY_HUD_FULL ||
        (metrics->frame_time_count && !metrics->frame_times_us))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (metrics->mode == OVERLAY_HUD_OFF || metrics->dxvk_owns_hud)
        return RUNTIME_STATUS_OK;
    int y = HUD_TOP;
    if (metrics->mode == OVERLAY_HUD_FULL && metrics->version && *metrics->version) {
        draw_metric(surface, font, NULL, metrics->version, y);
        y += HUD_LINE;
    }
    if (metrics->mode >= OVERLAY_HUD_COMPACT && metrics->api && *metrics->api) {
        draw_metric(surface, font, "API:", metrics->api, y);
        y += HUD_LINE;
    }
    if (metrics->mode == OVERLAY_HUD_FULL && metrics->device && *metrics->device) {
        draw_metric(surface, font, NULL, metrics->device, y);
        y += HUD_LINE;
    }
    char fps[32];
    snprintf(fps, sizeof(fps), "%" PRIu32 ".%" PRIu32, metrics->fps_tenths / 10, metrics->fps_tenths % 10);
    draw_metric(surface, font, "FPS:", fps, y);
    y += HUD_LINE;
    if (metrics->mode == OVERLAY_HUD_FULL) {
        draw_metric(surface, font, NULL, metrics->memory, y);
        draw_metric(surface, font, NULL, metrics->compiler, y + HUD_LINE);
    }
    if (metrics->mode >= OVERLAY_HUD_COMPACT)
        draw_graph(surface, font, metrics->frame_times_us, metrics->frame_time_count);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus overlay_render_hud(OverlaySurface *surface, OverlayFont *font, const char *metrics)
{
    if (!overlay_surface_valid(surface) || !metrics)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    int y = HUD_TOP;
    while (*metrics && y < surface->height) {
        size_t length = strcspn(metrics, "\n");
        char line[128];
        snprintf(line, sizeof(line), "%.*s", (int)(length < sizeof(line) ? length : sizeof(line) - 1), metrics);
        if (length > 4 && length < sizeof(line) && strcmp(line + length - 4, " FPS") == 0) {
            line[length - 4] = '\0';
            draw_metric(surface, font, "FPS:", line, y);
        } else {
            draw_metric(surface, font, NULL, line, y);
        }
        y += HUD_LINE;
        metrics += length;
        if (*metrics == '\n')
            ++metrics;
    }
    return RUNTIME_STATUS_OK;
}
