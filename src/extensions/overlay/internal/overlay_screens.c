#include "overlay_surface.h"
#include "overlay_loading.h"

#include <string.h>

#ifdef __SWITCH__
#include <switch/services/set.h>
#endif

enum {
    SCREEN_MARGIN_DIVISOR = 12,
    LOADING_BAR_HEIGHT_DIVISOR = 12,
    FONT_SCALE_DIVISOR = 128,
    SCREEN_TITLE_HEIGHT = OVERLAY_GLYPH_HEIGHT + OVERLAY_GLYPH_SPACING,
    LOADING_TITLE_REGION_DIVISOR = 3,
    LOADING_TITLE_FONT_DIVISOR = 12,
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
static const OverlayColor loading_background = {0, 0, 0, 255};
static const OverlayColor loading_pending = {139, 125, 132, 255};

typedef struct OverlayLoadingStrings {
    const char *language;
    const char *title;
    const char *steps[OVERLAY_LOADING_COMPLETE];
} OverlayLoadingStrings;

static const OverlayLoadingStrings loading_strings[] = {
    {"en", "Windows game", {"Starting the Windows environment", "Starting the game", "The game's first picture"}},
    {"ru", "Игра для Windows", {"Запуск среды Windows", "Запуск игры", "Первая картинка игры"}},
    {"zh-Hans", "Windows 游戏", {"正在启动 Windows 环境", "正在启动游戏", "游戏的第一个画面"}},
    {"ja", "Windowsのゲーム", {"Windows環境を起動中", "ゲームを起動中", "ゲームの最初の画面"}},
    {"ko", "Windows 게임", {"Windows 환경을 시작하는 중", "게임을 시작하는 중", "게임의 첫 화면"}},
    {"zh-Hant", "Windows 遊戲", {"啟動 Windows 環境", "啟動遊戲", "遊戲的第一個畫面"}},
    {"fr", "Jeu Windows", {"Démarrage de l’environnement Windows", "Démarrage du jeu", "Première image du jeu"}},
    {"de", "Windows-Spiel", {"Windows-Umgebung wird gestartet", "Spiel wird gestartet", "Das erste Bild des Spiels"}},
    {"it", "Gioco per Windows", {"Avvio dell'ambiente Windows", "Avvio del gioco", "La prima immagine del gioco"}},
    {"es", "Juego de Windows", {"Iniciando el entorno de Windows", "Iniciando el juego", "Primera imagen del juego"}},
    {"nl", "Windows-game", {"Windows-omgeving starten", "Game starten", "Eerste beeld van de game"}},
    {"pt", "Jogo para Windows", {"A iniciar o ambiente Windows", "A iniciar o jogo", "A primeira imagem do jogo"}},
    {"pt-BR", "Jogo para Windows", {"Iniciando o ambiente Windows", "Iniciando o jogo", "Primeira imagem do jogo"}}
};

const char *overlay_system_language(void)
{
#ifdef __SWITCH__
    static const char *const languages[SetLanguage_Total] = {
        [SetLanguage_RU] = "ru", [SetLanguage_JA] = "ja", [SetLanguage_KO] = "ko",
        [SetLanguage_ZHCN] = "zh-Hans", [SetLanguage_ZHTW] = "zh-Hant",
        [SetLanguage_ZHHANS] = "zh-Hans", [SetLanguage_ZHHANT] = "zh-Hant",
        [SetLanguage_FR] = "fr", [SetLanguage_FRCA] = "fr", [SetLanguage_DE] = "de",
        [SetLanguage_IT] = "it", [SetLanguage_ES] = "es", [SetLanguage_ES419] = "es",
        [SetLanguage_NL] = "nl", [SetLanguage_PT] = "pt", [SetLanguage_PTBR] = "pt-BR"
    };
    if (R_SUCCEEDED(setInitialize())) {
        uint64_t code;
        SetLanguage language;
        bool known = R_SUCCEEDED(setGetSystemLanguage(&code)) &&
                     R_SUCCEEDED(setMakeLanguage(code, &language)) &&
                     (unsigned)language < SetLanguage_Total && languages[language];
        setExit();
        if (known)
            return languages[language];
    }
#endif
    return "en";
}

static const OverlayLoadingStrings *loading_text(const char *language)
{
    if (!language || !*language || strcmp(language, "auto") == 0)
        language = overlay_system_language();
    if (strcmp(language, "zh-CN") == 0)
        language = "zh-Hans";
    if (strcmp(language, "zh-TW") == 0)
        language = "zh-Hant";
    const OverlayLoadingStrings *match = &loading_strings[0];
    for (size_t index = 0; index < sizeof(loading_strings) / sizeof(loading_strings[0]); ++index) {
        const char *tag = loading_strings[index].language;
        if (strcmp(language, tag) == 0)
            return &loading_strings[index];
        size_t length = strlen(tag);
        if (strncmp(language, tag, length) == 0 && language[length] == '-')
            match = &loading_strings[index];
    }
    return match;
}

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
    RuntimeContext *runtime = overlay_active_loading_runtime();
    if (runtime) {
        RuntimeStatus result = overlay_render_runtime_loading(runtime, surface);
        if (result != RUNTIME_STATUS_NOT_FOUND)
            return result;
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

static int32_t font_height(int32_t available, int32_t divisor)
{
    enum { MINIMUM_HEIGHT = 7, MAXIMUM_SCREEN_FONT = 128 };
    int32_t height = available / divisor;
    if (height < MINIMUM_HEIGHT)
        return MINIMUM_HEIGHT;
    return height > MAXIMUM_SCREEN_FONT ? MAXIMUM_SCREEN_FONT : height;
}

static RuntimeStatus draw_loading_cover(OverlaySurface *surface, OverlayRect *panel, const OverlaySurface *cover)
{
    if (!cover)
        return RUNTIME_STATUS_OK;
    if (!overlay_surface_valid(cover))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    int32_t size = panel->width / 4;
    if (size > panel->height / 2)
        size = panel->height / 2;
    int32_t width = size;
    int32_t height = size;
    if (cover->width > cover->height)
        height = (int32_t)((int64_t)size * cover->height / cover->width);
    else
        width = (int32_t)((int64_t)size * cover->width / cover->height);
    RuntimeStatus status = overlay_surface_blit(surface, (OverlayRect){panel->x, panel->y, width, height}, cover);
    if (status == RUNTIME_STATUS_OK) {
        int32_t column = size + panel->width / 24;
        panel->x += column;
        panel->width -= column;
    }
    return status;
}

static RuntimeStatus draw_loading_steps(OverlaySurface *surface, OverlayRect panel, OverlayLoadingStep step,
                                       const OverlayLoadingStrings *strings, OverlayFont *font)
{
    enum { STEP_LINE_DIVISOR = 15, STEP_MARKER_DIVISOR = 3 };
    int32_t font_size = font_height(panel.height, 26);
    int32_t line_height = panel.height / STEP_LINE_DIVISOR + font_size;
    if (line_height > panel.height / OVERLAY_LOADING_COMPLETE)
        line_height = panel.height / OVERLAY_LOADING_COMPLETE;
    int32_t marker = line_height / STEP_MARKER_DIVISOR;
    if (line_height == 0 || panel.width <= marker * 2)
        return RUNTIME_STATUS_OK;
    for (int32_t index = 0; index < OVERLAY_LOADING_COMPLETE; ++index) {
        OverlayColor color = (unsigned)index <= (unsigned)step ? screen_text : loading_pending;
        OverlayColor marker_color = (unsigned)index < (unsigned)step ? progress_fill :
                                    (unsigned)index == (unsigned)step ? menu_selection : progress_track;
        int32_t y = panel.y + line_height * index;
        overlay_fill_rectangle(surface, (OverlayRect){panel.x, y + marker / 2, marker, marker}, marker_color);
        OverlayRect box = {panel.x + marker * 2, y, panel.width - marker * 2, line_height};
        RuntimeStatus status = overlay_font_draw(font, surface, box, strings->steps[index], font_size, color);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    return RUNTIME_STATUS_OK;
}

RuntimeStatus overlay_render_loading_step(OverlaySurface *surface, OverlayLoadingStep step,
                                          const char *title, const char *language,
                                          const OverlaySurface *cover, OverlayFont *font)
{
    if (!overlay_surface_valid(surface) || (unsigned)step > OVERLAY_LOADING_COMPLETE)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    const OverlayLoadingStrings *strings = loading_text(language);
    overlay_font_select_language(font, strings->language);
    overlay_fill_rectangle(surface, full_surface(surface), loading_background);
    OverlayRect panel = inset_surface(surface);
    int32_t bar_height = 1 + panel.height / 64;
    OverlayRect bar = {panel.x, panel.y + panel.height - bar_height, panel.width, bar_height};
    RuntimeStatus status = draw_loading_cover(surface, &panel, cover);
    if (status != RUNTIME_STATUS_OK)
        return status;
    int32_t title_height = panel.height / LOADING_TITLE_REGION_DIVISOR;
    OverlayRect title_box = {panel.x, panel.y, panel.width, title_height};
    status = overlay_font_draw(font, surface, title_box, title && *title ? title : strings->title,
                               font_height(panel.height, LOADING_TITLE_FONT_DIVISOR), screen_text);
    if (status != RUNTIME_STATUS_OK)
        return status;
    panel.y += title_height;
    panel.height -= title_height + bar_height;
    status = draw_loading_steps(surface, panel, step, strings, font);
    overlay_fill_rectangle(surface, bar, progress_track);
    bar.width = (int32_t)((int64_t)bar.width * step / OVERLAY_LOADING_COMPLETE);
    overlay_fill_rectangle(surface, bar, progress_fill);
    return status;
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
