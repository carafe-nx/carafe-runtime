#ifndef CARAFE_OVERLAY_MENU_VIEW_H
#define CARAFE_OVERLAY_MENU_VIEW_H

#include "config.h"
#include "overlay_menu_catalog.h"
#include "overlay_ui.h"
#include "overlay_menu_registry.h"

#define MENU_OPACITY 214
#define LIST_X 72
#define LIST_W 640
#define LIST_TOP 112
#define LIST_TOP_PAGES 152
#define ROW_H 42
#define ROW_GAP 2
#define LIST_BOTTOM 584
#define CARD_X 768
#define CARD_W 440
#define BUTTONS_Y 600
#define BUTTON_H 60
#define MAX_ITEMS 128
#define STRIP_MAX 4
#define MAX_HITS 160
#define TEXT_SIZE 256

typedef enum {
    ItemSetting,
    ItemGroup,
    ItemPreset,
    ItemReset,
    ItemSuggest,
    ItemRegistry,
} ItemKind;

typedef struct {
    ItemKind kind;
    int index;
    int value;
} Item;

typedef enum {
    HitTab,
    HitRow,
    HitPage,
    HitButton,
    HitStrip,
    HitSource,
    HitKey,
    HitRegChip,
    HitRegRow,
    HitRegKey,
    HitRegField,
} HitKind;

typedef enum {
    ButtonRestart,
    ButtonGame,
    ButtonBack,
    ButtonDone,
    ButtonClear,
    ButtonConfirm,
    ButtonLater,
    ButtonUndo,
    ButtonTrial,
    ButtonEditDone,
    ButtonEditCancel,
} ButtonId;

typedef struct {
    HitKind kind;
    int value;
    int x;
    int y;
    int w;
    int h;
} Hit;

typedef struct {
    const char* back;
    const char* restart;
    const char* restart_count;
    const char* to_game;
    const char* to_error;
    const char* change;
    const char* reset;
    const char* open;
    const char* sections;
    const char* pages;
    const char* now;
    const char* after_restart;
    const char* after_restart_error;
    const char* inactive;
    const char* default_mark;
    const char* preset;
    const char* custom;
    const char* preset_hint;
    const char* reset_all;
    const char* reset_all_hint;
    const char* reset_again;
    const char* confirm_title;
    const char* confirm_body;
    const char* trial;
    const char* trial_hint;
    const char* later;
    const char* undo;
    const char* pending[3];
    const char* running;
    const char* failed;
    const char* what_to_try;
    const char* button;
    const char* done;
    const char* clear;
    const char* pick_keys;
    const char* pick_pad;
    const char* toggle;
    const char* choose;
    const char* cancel;
    const char* live_controls;
    const char* gamepad;
    const char* keyboard;
    const char* rows[10][2];
    const char* stick_press;
    const char* none;
    const char* trial_toggle;
} MenuStrings;

typedef struct {
    const char* title;
    const char* item_hint;
    const char* from_app;
    const char* whole;
    const char* computer;
    const char* hive_hint[2];
    const char* key_info;
    const char* empty;
    const char* missing;
    const char* type_names[6];
    const char* type_other;
    const char* tags[3];
    const char* was;
    const char* path;
    const char* writes;
    const char* own_value;
    const char* mode_row;
    const char* mode_value;
    const char* mode_added;
    const char* mode_deleted;
    const char* mode_readonly;
    const char* mode_key;
    const char* mode_empty;
    const char* delete_again;
    const char* open_change;
    const char* new_value;
    const char* undo;
    const char* remove;
    const char* up;
    const char* rows;
    const char* in_key;
    const char* name;
    const char* type;
    const char* value;
    const char* number;
    const char* string;
    const char* decimal;
    const char* hex;
    const char* press;
    const char* erase;
    const char* base;
    const char* field;
    const char* space;
    const char* deleted;
    const char* name_needed;
    const char* too_big;
} RegStrings;

typedef struct {
    int source;
    int column;
    int row;
    const char* mark;
} Cell;

typedef struct {
    int label;
    bool cross;
    Cell cells[5];
    int count;
} MapRow;

enum {
    S_A, S_B, S_X, S_Y, S_L, S_R, S_ZL, S_ZR, S_PLUS, S_MINUS, S_STICKL, S_STICKR,
    S_UP, S_DOWN, S_LEFT, S_RIGHT, S_LUP, S_LDOWN, S_LLEFT, S_LRIGHT, S_RUP, S_RDOWN, S_RLEFT, S_RRIGHT,
};

extern const MapRow overlay_menu_controller_map[2][5];

struct OverlayConsoleMenu {
    CarafeConfig base;
    CarafeConfig start;
    CarafeConfig current;
    CarafeCatalog *catalog;
    OverlayCover *cover;
    unsigned language;
    CarafeFailure failure;
    int tab;
    int focus;
    int scroll;
    int group;
    int page;
    int group_focus;
    int group_scroll;
    int pad_focus;
    bool picker;
    int picker_source;
    bool picker_pad;
    CarafeChord picker_chord;
    int picker_focus;
    bool confirm;
    int confirm_focus;
    bool trial;
    bool reset_armed;
    bool restart_available;
    bool changed_live;
    uint32_t generation;
    unsigned pad_held;
    unsigned pad_repeating;
    uint64_t pad_repeat_at;
    RegistryStore *registry;
    RegistryKey roots[2];
    RegistryKey reg_key;
    char reg_path[CARAFE_REG_PATH];
    int reg_hive;
    int reg_focus;
    int reg_scroll;
    int reg_count;
    bool reg;
    bool reg_missing;
    bool reg_armed;
    bool edit;
    bool edit_new;
    int edit_field;
    uint32_t edit_type;
    int edit_key;
    bool edit_hex;
    bool edit_shift;
    char edit_name[CARAFE_REG_NAME];
    char edit_text[CARAFE_REG_NAME];
    const char *edit_error;
    CarafeRegEntry *reg_entries;
    OverlayRegistryChange *registry_changes;
    int registry_change_count;
    int hit_count;
    Hit hits[MAX_HITS];
    float scale;
    int origin_x;
    int origin_y;
};

const MenuStrings *overlay_menu_strings(const OverlayConsoleMenu *menu);
const RegStrings *overlay_menu_registry_strings(const OverlayConsoleMenu *menu);
const char *overlay_menu_pick(const OverlayConsoleMenu *menu, const char *const *texts);
int overlay_menu_plural(const OverlayConsoleMenu *menu, int count);
RuntimeStatus overlay_console_menu_create(const CarafeConfig *base, const CarafeConfig *start,
                                           CarafeCatalog *catalog, OverlayMenuFailure failure, bool restart_available,
                                           OverlayConsoleMenu **out_menu);
void overlay_console_menu_destroy(OverlayConsoleMenu *menu);
RuntimeStatus overlay_console_menu_input(OverlayConsoleMenu *menu, OverlayMenuCommand command,
                                          OverlayMenuAction *action);
RuntimeStatus overlay_console_menu_pad(OverlayConsoleMenu *menu, unsigned held, int stick_x, int stick_y,
                                         uint64_t now_ns, OverlayMenuAction *action);
RuntimeStatus overlay_console_menu_touch(OverlayConsoleMenu *menu, int x, int y, OverlayMenuAction *action);
RuntimeStatus overlay_console_menu_render(OverlayConsoleMenu *menu, OverlayFont *font, OverlaySurface *surface);
RuntimeStatus overlay_menu_store_setting(OverlayConsoleMenu *menu, CarafeSetting *setting, int value);
RuntimeStatus overlay_menu_store_binding(OverlayConsoleMenu *menu);
bool overlay_menu_setting_pending(const CarafeSetting *setting);
int overlay_menu_pending_count(const OverlayConsoleMenu *menu);
const char *overlay_menu_value_label(const OverlayConsoleMenu *menu, const CarafeSetting *setting);
int overlay_menu_preset_current(const CarafeCatalog *catalog, const CarafeSection *section);
RuntimeStatus overlay_menu_preset_apply(OverlayConsoleMenu *menu, const CarafePreset *preset);
RuntimeStatus overlay_menu_restore(OverlayConsoleMenu *menu, bool recommended);
void overlay_console_menu_merge_live(const OverlayConsoleMenu *menu, CarafeConfig *config);
int overlay_menu_default_index(const CarafeSetting *setting);
void overlay_menu_chord_label(const OverlayConsoleMenu *menu, bool pad, const CarafeChord *chord, char *out, size_t size);

int overlay_menu_tab_count(const OverlayConsoleMenu *menu);
const CarafeSection *overlay_menu_tab_section(const OverlayConsoleMenu *menu, int tab);
bool overlay_menu_tab_is_try(const OverlayConsoleMenu *menu, int tab);
bool overlay_menu_tab_is_controls(const OverlayConsoleMenu *menu);
bool overlay_menu_setting_active(const OverlayConsoleMenu *menu, const CarafeSetting *setting);
int overlay_menu_build_items(const OverlayConsoleMenu *menu, Item *items);
int *overlay_menu_focus(OverlayConsoleMenu *menu);
int *overlay_menu_scroll(OverlayConsoleMenu *menu);
bool overlay_menu_keyboard_mode(const OverlayConsoleMenu *menu);
int overlay_menu_strip_items(const OverlayConsoleMenu *menu, int *indices);
int overlay_menu_column_sources(int column, int *sources);
const CarafeChord *overlay_menu_chord(const OverlayConsoleMenu *menu, int source, bool pad);
int overlay_menu_picker_count(const OverlayConsoleMenu *menu);
unsigned overlay_menu_picker_code(const OverlayConsoleMenu *menu, int index);

void overlay_menu_add_hit(OverlayConsoleMenu *menu, HitKind kind, int value, int x, int y, int width, int height);
void overlay_menu_draw_glyph(OverlayCanvas *canvas, int x, int y, const char *label, uint32_t fill, uint32_t ink);
void overlay_menu_draw_list(OverlayConsoleMenu *menu, OverlayCanvas *canvas);
void overlay_menu_draw_controls(OverlayConsoleMenu *menu, OverlayCanvas *canvas);
void overlay_menu_draw_picker(OverlayConsoleMenu *menu, OverlayCanvas *canvas);
void overlay_menu_draw_confirm(OverlayConsoleMenu *menu, OverlayCanvas *canvas);

void overlay_menu_draw_registry(OverlayConsoleMenu *menu, OverlayCanvas *canvas);
void overlay_menu_draw_editor(OverlayConsoleMenu *menu, OverlayCanvas *canvas);
int overlay_menu_draw_hint(OverlayCanvas *canvas, int x, int y, const char *key, const char *label);
void overlay_menu_fit_text(const OverlayCanvas *canvas, const char *text, int size, OverlayFontWeight weight,
                           int max, char *out, size_t capacity);
void overlay_menu_registry_short_path(const OverlayConsoleMenu *menu, char *out, size_t size, const char *leaf);
const char *overlay_menu_registry_type_name(const OverlayConsoleMenu *menu, uint32_t type, char *out, size_t size);

#endif
