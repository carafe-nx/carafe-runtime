#include "overlay_loading.h"
#include "overlay_surface.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

#ifdef __SWITCH__
#include <switch/services/set.h>
#endif

enum {
    BASE_WIDTH = 1280,
    SPLASH_LOGO_LEFT = 51,
    SPLASH_LOGO_TOP = 15,
    SPLASH_MOVIE_RIGHT = 1245,
    SPLASH_MOVIE_BOTTOM = 670,
    SPLASH_SCALE_NUMERATOR = 2,
    SPLASH_SCALE_DENOMINATOR = 3,
    SPLASH_LOGO_HEIGHT_NUMERATOR = 5,
    SPLASH_LOGO_HEIGHT_DENOMINATOR = 8,
    LAYOUT_MARGIN = 54,
    LAYOUT_LOGO_TOP = 28,
    LAYOUT_LOGO_HEIGHT = 37,
    LAYOUT_HINTS_TOP = 600,
    HINT_ROW_HEIGHT = 40,
    HINT_PILL_HEIGHT = 30,
    HINT_PILL_PADDING = 18,
    HINT_PILL_EDGE = 2,
    HINT_SEPARATOR_INSET = 5,
    HINT_SEPARATOR_GAP = 10,
    HINT_LABEL_GAP = 12,
    HINT_LABEL_INSET = 5,
    HINT_KEY_FONT = 15,
    HINT_LABEL_FONT = 16,
    COVER_PERCENT = 19,
    COVER_RADIUS_PER_MILLE = 12,
    COVER_GAP_PER_MILLE = 34,
    RIGHT_MARGIN_PERCENT = 8,
    TITLE_TOP_PER_MILLE = 6,
    TITLE_FONT_PER_MILLE = 44,
    TITLE_GAP_PER_MILLE = 14,
    STEP_FONT_PER_MILLE = 15,
    STEP_MARKER_PER_MILLE = 13,
    STEP_TEXT_GAP_PER_MILLE = 10,
    STEP_MARKER_EDGE_PER_TEN_THOUSAND = 25,
    STEP_ROW_GAP_PER_MILLE = 9,
    DETAIL_FONT_PER_TEN_THOUSAND = 135,
    DETAIL_TOP_PER_MILLE = 5,
    DETAIL_GAP_PER_MILLE = 8,
    STALL_GAP_PER_MILLE = 4,
    STEP_COUNT = 3,
    MIN_TEXT_SIZE = 8,
    MAX_TEXT_SIZE = 256,
    RGBA_BYTES = 4,
};

#define COLOR_BACKGROUND 0xFF000000u
#define COLOR_TITLE 0xFFF1E9ECu
#define COLOR_TEXT 0xFFC9BCC2u
#define COLOR_DIM 0xFF8B7D84u
#define COLOR_WARN 0xFFE2BC55u
#define COLOR_STEP_DONE 0xFF8E2846u
#define COLOR_STEP_NOW 0xFFC0466Bu
#define COLOR_STEP_LATER 0xFF4A3D49u
#define COLOR_PILL_FILL 0xFF231B20u
#define COLOR_PILL_EDGE 0xFF4A3D49u

typedef struct LoadingStrings {
    const char * title;
    const char * steps[STEP_COUNT];
    const char * details;
    const char * stall;
    const char * hint;
    const char * keyboard;
    const char * stick;
    const char * settings;
} LoadingStrings;

static const LoadingStrings STRINGS_EN = {
    "Windows game",
    { "Starting the Windows environment", "Starting the game", "The game's first picture" },
    "%u s  ·  %llu MB read",
    "No progress for %u s: the game may have stopped responding.",
    "Press HOME and close the software to quit.",
    "keyboard",
    "R-stick",
    "settings",
};

static const LoadingStrings STRINGS_RU = {
    "Игра для Windows",
    { "Запуск среды Windows", "Запуск игры", "Первая картинка игры" },
    "%u с  ·  %llu МБ прочитано",
    "Нет прогресса %u с: игра, возможно, не отвечает.",
    "Нажмите HOME и закройте программу, чтобы выйти.",
    "клавиатура",
    "R-стик",
    "настройки",
};

static const LoadingStrings STRINGS_ZH_HANS = {
    "Windows 游戏",
    { "正在启动 Windows 环境", "正在启动游戏", "游戏的第一个画面" },
    "%u 秒  ·  已读取 %llu MB",
    "已有 %u 秒没有进展：游戏可能已停止响应。",
    "按下 HOME 按钮并关闭软件即可退出。",
    "键盘",
    "右摇杆",
    "设置",
};

static const LoadingStrings STRINGS_JA = {
    "Windowsのゲーム",
    { "Windows環境を起動中", "ゲームを起動中", "ゲームの最初の画面" },
    "%u秒  ·  %llu MB読み込み済み",
    "%u秒間進んでいません。ゲームが応答していない可能性があります。",
    "やめるときは、HOMEボタンを押してソフトを終了してください。",
    "キーボード",
    "Rスティック",
    "設定",
};

static const LoadingStrings STRINGS_KO = {
    "Windows 게임",
    { "Windows 환경을 시작하는 중", "게임을 시작하는 중", "게임의 첫 화면" },
    "%u초  ·  %llu MB 읽음",
    "%u초 동안 진행되지 않았습니다. 게임이 응답하지 않을 수 있습니다.",
    "끝내려면 HOME 버튼을 누르고 소프트웨어를 종료하세요.",
    "키보드",
    "R스틱",
    "설정",
};

static const LoadingStrings STRINGS_ZH_HANT = {
    "Windows 遊戲",
    { "啟動 Windows 環境", "啟動遊戲", "遊戲的第一個畫面" },
    "%u 秒  ·  已讀取 %llu MB",
    "已有 %u 秒沒有進度：遊戲可能沒有回應。",
    "按下 HOME 按鈕並關閉軟體即可結束。",
    "鍵盤",
    "R 搖桿",
    "設定",
};

static const LoadingStrings STRINGS_FR = {
    "Jeu Windows",
    { "Démarrage de l’environnement Windows", "Démarrage du jeu", "Première image du jeu" },
    "%u s  ·  %llu Mo lus",
    "Aucun progrès depuis %u s : le jeu ne répond peut-être plus.",
    "Appuyez sur le bouton HOME et fermez le logiciel pour quitter.",
    "clavier",
    "Stick R",
    "paramètres",
};

static const LoadingStrings STRINGS_FR_CA = {
    "Jeu Windows",
    { "Démarrage de l’environnement Windows", "Démarrage du jeu", "Première image du jeu" },
    "%u s  ·  %llu Mo lus",
    "Aucune progression depuis %u s : le jeu ne répond peut-être plus.",
    "Appuyez sur le bouton HOME et fermez le logiciel pour quitter.",
    "clavier",
    "joystick R",
    "paramètres",
};

static const LoadingStrings STRINGS_DE = {
    "Windows-Spiel",
    { "Windows-Umgebung wird gestartet", "Spiel wird gestartet", "Das erste Bild des Spiels" },
    "%u s  ·  %llu MB gelesen",
    "Seit %u s kein Fortschritt: Das Spiel reagiert vielleicht nicht mehr.",
    "Drücke die HOME-Taste und schließe die Software, um das Spiel zu beenden.",
    "Tastatur",
    "R-Stick",
    "Einstellungen",
};

static const LoadingStrings STRINGS_IT = {
    "Gioco per Windows",
    { "Avvio dell'ambiente Windows", "Avvio del gioco", "La prima immagine del gioco" },
    "%u s  ·  %llu MB letti",
    "Nessun progresso da %u s: il gioco potrebbe non rispondere più.",
    "Premi HOME e chiudi il software per uscire.",
    "tastiera",
    "stick R",
    "impostazioni",
};

static const LoadingStrings STRINGS_ES = {
    "Juego de Windows",
    { "Iniciando el entorno de Windows", "Iniciando el juego", "Primera imagen del juego" },
    "%u s  ·  %llu MB leídos",
    "Sin avances desde hace %u s: puede que el juego no responda.",
    "Pulsa el botón HOME y cierra el programa para salir.",
    "teclado",
    "palanca R",
    "ajustes",
};

static const LoadingStrings STRINGS_ES_419 = {
    "Juego de Windows",
    { "Iniciando el entorno de Windows", "Iniciando el juego", "Primera imagen del juego" },
    "%u s  ·  %llu MB leídos",
    "Sin avances durante %u s: puede que el juego no responda.",
    "Presiona el botón HOME y cierra el programa para salir.",
    "teclado",
    "palanca R",
    "configuración",
};

static const LoadingStrings STRINGS_NL = {
    "Windows-game",
    { "Windows-omgeving starten", "Game starten", "Eerste beeld van de game" },
    "%u s  ·  %llu MB gelezen",
    "Al %u s geen voortgang: de game reageert misschien niet meer.",
    "Druk op de HOME-knop en sluit de software om te stoppen.",
    "toetsenbord",
    "R-stick",
    "instellingen",
};

static const LoadingStrings STRINGS_PT = {
    "Jogo para Windows",
    { "A iniciar o ambiente Windows", "A iniciar o jogo", "A primeira imagem do jogo" },
    "%u s  ·  %llu MB lidos",
    "Sem progresso há %u s: o jogo pode ter deixado de responder.",
    "Prima o botão HOME e feche o software para sair.",
    "teclado",
    "Manípulo R",
    "definições",
};

static const LoadingStrings STRINGS_PT_BR = {
    "Jogo para Windows",
    { "Iniciando o ambiente Windows", "Iniciando o jogo", "Primeira imagem do jogo" },
    "%u s  ·  %llu MB lidos",
    "Sem progresso há %u s: o jogo pode ter parado de responder.",
    "Pressione HOME e feche o software para sair.",
    "teclado",
    "Direcional R",
    "configurações",
};

static const struct {
    const char *tag;
    const LoadingStrings *strings;
} locales[] = {
    {"en", &STRINGS_EN},
    {"ru", &STRINGS_RU},
    {"zh-Hans", &STRINGS_ZH_HANS},
    {"ja", &STRINGS_JA},
    {"ko", &STRINGS_KO},
    {"zh-Hant", &STRINGS_ZH_HANT},
    {"fr", &STRINGS_FR},
    {"fr-CA", &STRINGS_FR_CA},
    {"de", &STRINGS_DE},
    {"it", &STRINGS_IT},
    {"es", &STRINGS_ES},
    {"es-419", &STRINGS_ES_419},
    {"nl", &STRINGS_NL},
    {"pt", &STRINGS_PT},
    {"pt-BR", &STRINGS_PT_BR},
};

const char *overlay_system_language(void)
{
#ifdef __SWITCH__
    static const char *const languages[SetLanguage_Total] = {
        [SetLanguage_RU] = "ru", [SetLanguage_JA] = "ja", [SetLanguage_KO] = "ko",
        [SetLanguage_ZHCN] = "zh-Hans", [SetLanguage_ZHTW] = "zh-Hant",
        [SetLanguage_ZHHANS] = "zh-Hans", [SetLanguage_ZHHANT] = "zh-Hant",
        [SetLanguage_FR] = "fr", [SetLanguage_FRCA] = "fr-CA", [SetLanguage_DE] = "de",
        [SetLanguage_IT] = "it", [SetLanguage_ES] = "es", [SetLanguage_ES419] = "es-419",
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

static size_t locale_index(const char *language)
{
    if (!language || !*language || strcmp(language, "auto") == 0)
        language = overlay_system_language();
    if (strcmp(language, "zh-CN") == 0)
        language = "zh-Hans";
    else if (strcmp(language, "zh-TW") == 0)
        language = "zh-Hant";
    else if (strcmp(language, "es-MX") == 0)
        language = "es-419";
    size_t match = 0;
    for (size_t index = 0; index < sizeof(locales) / sizeof(locales[0]); ++index) {
        const char *tag = locales[index].tag;
        size_t length = strlen(tag);
        if (strcmp(language, tag) == 0)
            return index;
        if (strncmp(language, tag, length) == 0 && language[length] == '-')
            match = index;
    }
    return match;
}

static int proportion(int width, int numerator, int denominator)
{
    return (int)((int64_t)width * numerator / denominator);
}

static int scaled(int units, int width)
{
    return (int)(((int64_t)units * width + BASE_WIDTH / 2) / BASE_WIDTH);
}

static int splash_size(int pixels, int width)
{
    return proportion(width, pixels * SPLASH_SCALE_NUMERATOR, SPLASH_SCALE_DENOMINATOR * BASE_WIDTH);
}

static int at_least_one(int value)
{
    return value < 1 ? 1 : value;
}

static OverlayColor loading_color(uint32_t argb)
{
    return (OverlayColor){(uint8_t)(argb >> 16), (uint8_t)(argb >> 8), (uint8_t)argb, (uint8_t)(argb >> 24)};
}

static uint8_t *pixel_address(OverlaySurface *surface, int x, int y)
{
    return surface->pixels + (size_t)y * surface->stride + (size_t)x * RGBA_BYTES;
}

static void draw_pixel(OverlaySurface *surface, int x, int y, uint32_t argb)
{
    if (x >= 0 && y >= 0 && x < surface->width && y < surface->height) {
        OverlayColor color = loading_color(argb);
        overlay_blend_pixel(pixel_address(surface, x, y), color);
    }
}

static int edge_distance(int position, int size, int radius)
{
    if (position < radius)
        return radius - position;
    return position >= size - radius ? position - (size - radius - 1) : 0;
}

static int64_t radius_squared(int x, int y)
{
    return (int64_t)x * x + (int64_t)y * y;
}

static void draw_image(OverlaySurface *surface, OverlayRect target, const OverlaySurface *image, int radius)
{
    int rows = surface->height - target.y;
    int columns = surface->width - target.x;
    if (rows > target.height)
        rows = target.height;
    if (columns > target.width)
        columns = target.width;
    for (int y = 0; y < rows; ++y) {
        int source_y = proportion(y, image->height, target.height);
        const uint8_t *row = image->pixels + (size_t)source_y * image->stride;
        int edge_y = edge_distance(y, target.height, radius);
        for (int x = 0; x < columns; ++x) {
            int edge_x = edge_distance(x, target.width, radius);
            if (radius_squared(edge_x, edge_y) > (int64_t)radius * radius)
                continue;
            int source_x = proportion(x, image->width, target.width);
            const uint8_t *source = row + (size_t)source_x * RGBA_BYTES;
            uint8_t *destination = pixel_address(surface, target.x + x, target.y + y);
            memcpy(destination, source, RGBA_BYTES - 1);
            destination[RGBA_BYTES - 1] = UINT8_MAX;
        }
    }
}

static void draw_splash(OverlaySurface *surface, const OverlaySurface *splash)
{
    if (!splash || !splash->pixels)
        return;
    int width = surface->width;
    OverlayRect target = {
        scaled(SPLASH_LOGO_LEFT, width), scaled(SPLASH_LOGO_TOP, width),
        splash_size(splash->width, width),
        proportion(splash_size(splash->height, width), SPLASH_LOGO_HEIGHT_NUMERATOR, SPLASH_LOGO_HEIGHT_DENOMINATOR)
    };
    draw_image(surface, target, splash, 0);
}

static void draw_movie(OverlaySurface *surface, const OverlayMovie *movie, uint64_t elapsed_ms)
{
    if (!movie || !movie->count)
        return;
    const OverlayMovieFrame *frame = &movie->frames[overlay_movie_frame_index(movie, elapsed_ms)];
    int width = splash_size(movie->width, surface->width);
    int height = splash_size(movie->height, surface->width);
    int left = scaled(SPLASH_MOVIE_RIGHT, surface->width) - width;
    int top = scaled(SPLASH_MOVIE_BOTTOM, surface->width) - height;
    for (int y = top < 0 ? -top : 0; y < height && top + y < surface->height; ++y) {
        const uint8_t *row = frame->indices + (size_t)proportion(y, movie->height, height) * movie->width;
        for (int x = left < 0 ? -left : 0; x < width && left + x < surface->width; ++x) {
            uint8_t index = row[proportion(x, movie->width, width)];
            draw_pixel(surface, left + x, top + y, COLOR_BACKGROUND | frame->palette[index]);
        }
    }
}

static int draw_text(OverlaySurface *surface, OverlayFont *font, const char *text, int size,
                     int left, int top, int max_width, uint32_t color)
{
    if (!text || !*text || size < MIN_TEXT_SIZE || max_width <= 0)
        return 0;
    if (size > MAX_TEXT_SIZE)
        size = MAX_TEXT_SIZE;
    OverlayTextSize measured = overlay_loading_measure_text(font, text, size, true);
    if (measured.width <= 0)
        return 0;
    if (measured.width > max_width) {
        size = proportion(size, max_width, measured.width);
        if (size < MIN_TEXT_SIZE)
            return 0;
    }
    return overlay_loading_draw_text(font, surface, left, top, text, size, loading_color(color));
}

static void draw_marker(OverlaySurface *surface, int center_x, int center_y, int radius, int thickness, int state)
{
    int inner = radius - thickness;
    int dot = radius * 2 / 5;
    for (int y = -radius; y <= radius; ++y) {
        for (int x = -radius; x <= radius; ++x) {
            int64_t distance = radius_squared(x, y);
            if (distance > (int64_t)radius * radius)
                continue;
            uint32_t color = 0;
            if (state < 0)
                color = COLOR_STEP_DONE;
            else if (distance > (int64_t)inner * inner)
                color = state == 0 ? COLOR_STEP_NOW : COLOR_STEP_LATER;
            else if (state == 0 && distance <= (int64_t)dot * dot)
                color = COLOR_STEP_NOW;
            if (color)
                draw_pixel(surface, center_x + x, center_y + y, color);
        }
    }
}

static void draw_pill(OverlaySurface *surface, int x, int y, int width, int height)
{
    int radius = height / 2;
    int inner = radius - HINT_PILL_EDGE;
    for (int row = 0; row < height && row < surface->height - y; ++row) {
        for (int column = 0; column < width && column < surface->width - x; ++column) {
            int64_t distance = radius_squared(edge_distance(column, width, radius), row - radius);
            if (distance <= (int64_t)radius * radius) {
                uint32_t color = distance > (int64_t)inner * inner ? COLOR_PILL_EDGE : COLOR_PILL_FILL;
                draw_pixel(surface, x + column, y + row, color);
            }
        }
    }
}

static int draw_chord(OverlaySurface *surface, OverlayFont *font, const char *const *keys, size_t count,
                      int x, int y, int size)
{
    int width = surface->width;
    int height = scaled(HINT_PILL_HEIGHT, width);
    for (size_t index = 0; index < count; ++index) {
        OverlayTextSize key = overlay_loading_measure_text(font, keys[index], size, false);
        int pill = key.width + scaled(HINT_PILL_PADDING, width);
        if (pill < height)
            pill = height;
        draw_pill(surface, x, y, pill, height);
        draw_text(surface, font, keys[index], size, x + (pill - key.width) / 2,
                  y + (height - key.height) / 2, pill, COLOR_TITLE);
        x += pill;
        if (index + 1 < count) {
            OverlayTextSize plus = overlay_loading_measure_text(font, "+", size, false);
            draw_text(surface, font, "+", size, x + scaled(HINT_SEPARATOR_INSET, width),
                      y + (height - plus.height) / 2, plus.width + HINT_PILL_EDGE, COLOR_STEP_LATER);
            x += plus.width + scaled(HINT_SEPARATOR_GAP, width);
        }
    }
    return x;
}

static void draw_hints(OverlaySurface *surface, const OverlayLoadingPicture *picture, const LoadingStrings *strings)
{
    const char *const keyboard[] = {"−", strings->stick};
    static const char *const settings[] = {"−", "+", "L", "R"};
    int width = surface->width;
    int x = scaled(LAYOUT_MARGIN, width);
    int y = scaled(LAYOUT_HINTS_TOP, width);
    int key_font = proportion(width, HINT_KEY_FONT, BASE_WIDTH);
    int label_font = proportion(width, HINT_LABEL_FONT, BASE_WIDTH);
    int end = draw_chord(surface, picture->font, keyboard, sizeof(keyboard) / sizeof(keyboard[0]), x, y, key_font);
    draw_text(surface, picture->font, strings->keyboard, label_font, end + scaled(HINT_LABEL_GAP, width),
              y + scaled(HINT_LABEL_INSET, width), width, COLOR_TEXT);
    if (picture->menu_available) {
        y += scaled(HINT_ROW_HEIGHT, width);
        end = draw_chord(surface, picture->font, settings, sizeof(settings) / sizeof(settings[0]), x, y, key_font);
        draw_text(surface, picture->font, strings->settings, label_font, end + scaled(HINT_LABEL_GAP, width),
                  y + scaled(HINT_LABEL_INSET, width), width, COLOR_TEXT);
    }
}

static int draw_steps(OverlaySurface *surface, const OverlayLoadingPicture *picture, const LoadingStrings *strings,
                      int x, int y, int max_width)
{
    int width = surface->width;
    int font = proportion(width, STEP_FONT_PER_MILLE, 1000);
    int marker = at_least_one(proportion(width, STEP_MARKER_PER_MILLE, 1000));
    int gap = proportion(width, STEP_TEXT_GAP_PER_MILLE, 1000);
    int thickness = at_least_one(proportion(width, STEP_MARKER_EDGE_PER_TEN_THOUSAND, 10000));
    for (int index = 0; index < STEP_COUNT; ++index) {
        int state = index - (int)picture->step;
        uint32_t color = state < 0 ? COLOR_TEXT : state == 0 ? COLOR_TITLE : COLOR_DIM;
        int line = draw_text(surface, picture->font, strings->steps[index], font, x + marker + gap, y,
                             max_width - marker - gap, color);
        if (line < marker)
            line = marker;
        draw_marker(surface, x + marker / 2, y + line / 2, marker / 2, thickness, state);
        y += line + proportion(width, STEP_ROW_GAP_PER_MILLE, 1000);
    }
    return y;
}

static unsigned elapsed_seconds(uint64_t ms)
{
    uint64_t seconds = ms / OVERLAY_LOADING_SECOND_MS;
    return seconds > UINT_MAX ? UINT_MAX : (unsigned)seconds;
}

static int draw_details(OverlaySurface *surface, const OverlayLoadingPicture *picture, const LoadingStrings *strings,
                         int x, int y, int max_width)
{
    enum { DETAILS_CAPACITY = 96, STALL_CAPACITY = 128, BYTES_PER_MEBIBYTE = 1024 * 1024 };
    int width = surface->width;
    int font = proportion(width, DETAIL_FONT_PER_TEN_THOUSAND, 10000);
    char details[DETAILS_CAPACITY];
    snprintf(details, sizeof(details), strings->details, elapsed_seconds(picture->elapsed_ms),
             (unsigned long long)(picture->bytes_read / BYTES_PER_MEBIBYTE));
    y += proportion(width, DETAIL_TOP_PER_MILLE, 1000);
    y += draw_text(surface, picture->font, picture->status_override ? picture->status_override : details,
                   font, x, y, max_width, COLOR_DIM) + proportion(width, DETAIL_GAP_PER_MILLE, 1000);
    unsigned idle = elapsed_seconds(picture->idle_ms);
    if (idle >= OVERLAY_LOADING_STALL_SECONDS) {
        char stall[STALL_CAPACITY];
        snprintf(stall, sizeof(stall), strings->stall, idle);
        y += draw_text(surface, picture->font, stall, font, x, y, max_width, COLOR_WARN) +
             proportion(width, STALL_GAP_PER_MILLE, 1000);
        y += draw_text(surface, picture->font, strings->hint, font, x, y, max_width, COLOR_WARN);
    }
    return y;
}

static OverlayRect draw_base(OverlaySurface *surface, const OverlayLoadingPicture *picture, const LoadingStrings *strings)
{
    overlay_fill_rectangle(surface, (OverlayRect){0, 0, surface->width, surface->height}, loading_color(COLOR_BACKGROUND));
    draw_splash(surface, picture->splash);
    int width = surface->width;
    int left = scaled(LAYOUT_MARGIN, width);
    int top = scaled(LAYOUT_LOGO_TOP + LAYOUT_LOGO_HEIGHT + LAYOUT_MARGIN, width);
    int text_x = left;
    int cover_size = proportion(width, COVER_PERCENT, 100);
    if (picture->cover && cover_size > 0) {
        draw_image(surface, (OverlayRect){left, top, cover_size, cover_size}, picture->cover,
                   proportion(width, COVER_RADIUS_PER_MILLE, 1000));
        text_x += cover_size + proportion(width, COVER_GAP_PER_MILLE, 1000);
    }
    int max_width = width - text_x - proportion(width, RIGHT_MARGIN_PERCENT, 100);
    int y = top + proportion(width, TITLE_TOP_PER_MILLE, 1000);
    const char *title = picture->title && *picture->title ? picture->title : strings->title;
    y += draw_text(surface, picture->font, title, proportion(width, TITLE_FONT_PER_MILLE, 1000),
                   text_x, y, max_width, COLOR_TITLE) + proportion(width, TITLE_GAP_PER_MILLE, 1000);
    draw_hints(surface, picture, strings);
    return (OverlayRect){text_x, y, max_width, 0};
}

static void restore_region(OverlaySurface *target, const OverlaySurface *base, OverlayRect region)
{
    if (region.x >= target->width || region.y >= target->height)
        return;
    size_t bytes = (size_t)(target->width - region.x) * RGBA_BYTES;
    int rows = target->height - region.y;
    if (rows > region.height)
        rows = region.height;
    for (int row = 0; row < rows; ++row) {
        size_t offset = (size_t)(region.y + row) * base->stride + (size_t)region.x * RGBA_BYTES;
        memcpy(target->pixels + offset, base->pixels + offset, bytes);
    }
}

RuntimeStatus overlay_paint_loading_layers(OverlaySurface *surface, OverlaySurface *base,
                                           const OverlayLoadingPicture *picture, OverlayRect *status,
                                           bool rebuild_base, bool redraw_status)
{
    if (!overlay_surface_valid(surface) || (unsigned)picture->step > OVERLAY_LOADING_COMPLETE ||
        (picture->cover && !overlay_surface_valid(picture->cover)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (rebuild_base || redraw_status) {
        size_t locale = locale_index(picture->language);
        overlay_font_select_language(picture->font, locales[locale].tag);
        const LoadingStrings *strings = locales[locale].strings;
        if (rebuild_base) {
            *status = draw_base(base ? base : surface, picture, strings);
            if (base)
                memcpy(surface->pixels, base->pixels, base->capacity);
        } else {
            restore_region(surface, base, *status);
        }
        int y = draw_steps(surface, picture, strings, status->x, status->y, status->width);
        int bottom = draw_details(surface, picture, strings, status->x, y, status->width);
        status->height = bottom - status->y;
    }
    uint64_t movie_ms = picture->elapsed_ms - picture->elapsed_ms % OVERLAY_LOADING_MOVIE_STEP_MS;
    draw_movie(surface, picture->movie, movie_ms);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus overlay_paint_loading(OverlaySurface *surface, const OverlayLoadingPicture *picture)
{
    OverlayRect status;
    return overlay_paint_loading_layers(surface, NULL, picture, &status, true, true);
}

RuntimeStatus overlay_render_loading_step(OverlaySurface *surface, OverlayLoadingStep step,
                                          const char *title, const char *language,
                                          const OverlaySurface *cover, OverlayFont *font)
{
    OverlayLoadingPicture picture = {.step = step, .title = title, .language = language, .cover = cover, .font = font};
    return overlay_paint_loading(surface, &picture);
}

RuntimeStatus overlay_render_loading(OverlaySurface *surface, const char *title, const char *status, uint32_t progress)
{
    if (!overlay_surface_valid(surface) || !title || !status || progress > OVERLAY_PROGRESS_COMPLETE)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RuntimeContext *runtime = overlay_active_loading_runtime();
    if (runtime) {
        RuntimeStatus result = overlay_render_runtime_loading(runtime, surface);
        if (result != RUNTIME_STATUS_NOT_FOUND)
            return result;
    }
    OverlayLoadingStep step = (OverlayLoadingStep)(progress * STEP_COUNT / OVERLAY_PROGRESS_COMPLETE);
    OverlayLoadingPicture picture = {.step = step, .title = title, .status_override = status};
    return overlay_paint_loading(surface, &picture);
}
