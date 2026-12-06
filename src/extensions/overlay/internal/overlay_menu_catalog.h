#ifndef CARAFE_OVERLAY_MENU_CATALOG_H
#define CARAFE_OVERLAY_MENU_CATALOG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CARAFE_TEXTS 15
#define CARAFE_SOURCES 24
#define CARAFE_CHORD_MAX 4
#define CARAFE_VALUE_SIZE 64

typedef enum {
    CarafeLanguageRu,
    CarafeLanguageEn,
    CarafeLanguageZhHans,
    CarafeLanguageJa,
    CarafeLanguageKo,
    CarafeLanguageZhHant,
    CarafeLanguageFr,
    CarafeLanguageFrCa,
    CarafeLanguageDe,
    CarafeLanguageIt,
    CarafeLanguageEs,
    CarafeLanguageEs419,
    CarafeLanguageNl,
    CarafeLanguagePt,
    CarafeLanguagePtBr,
    CarafeLanguageCount,
} CarafeLanguage;

typedef enum {
    CarafeFileProgram,
    CarafeFileKeys,
    CarafeFileBox64,
    CarafeFileCount,
} CarafeFile;

typedef enum {
    CarafeWhenAlways,
    CarafeWhenShow,
    CarafeWhenOn,
} CarafeWhenKind;

typedef enum {
    CarafeRowSetting,
    CarafeRowGroup,
} CarafeRowKind;

typedef enum {
    CarafeKindCrash,
    CarafeKindMemory,
    CarafeKindThreads,
    CarafeKindNone,
} CarafeFailure;

typedef struct {
    CarafeWhenKind kind;
    int setting;
    uint32_t values;
} CarafeWhen;

typedef struct {
    const char* text;
    const char* label[CARAFE_TEXTS];
} CarafeValue;

typedef struct {
    const char* id;
    CarafeFile file;
    const char* key;
    bool now;
    bool supported;
    int default_index;
    CarafeWhen when;
    uint32_t api;
    const char* name[CARAFE_TEXTS];
    const char* hint[CARAFE_TEXTS];
    CarafeValue* values;
    int value_count;
    int base;
    int start;
    int current;
    char start_text[CARAFE_VALUE_SIZE];
    char current_text[CARAFE_VALUE_SIZE];
} CarafeSetting;

typedef struct {
    CarafeRowKind kind;
    int index;
} CarafeRow;

typedef struct {
    const char* id;
    const char* name[CARAFE_TEXTS];
    CarafeRow* rows;
    int row_count;
} CarafePage;

typedef struct {
    const char* id;
    CarafeWhen when;
    const char* name[CARAFE_TEXTS];
    CarafePage* pages;
    int page_count;
} CarafeGroup;

typedef struct {
    int setting;
    int value;
} CarafeSet;

typedef struct {
    const char* id;
    const char* name[CARAFE_TEXTS];
    const char* hint[CARAFE_TEXTS];
    CarafeSet* sets;
    int set_count;
} CarafePreset;

typedef struct {
    const char* id;
    const char* name[CARAFE_TEXTS];
    CarafeRow* rows;
    int row_count;
    CarafePreset* presets;
    int preset_count;
} CarafeSection;

typedef struct {
    CarafeFailure kind;
    int setting;
    int value;
    const char* why[CARAFE_TEXTS];
} CarafeSuggest;

typedef struct {
    unsigned int code;
    const char* label[CARAFE_TEXTS];
} CarafeKey;

typedef struct {
    uint16_t code[CARAFE_CHORD_MAX];
    int count;
} CarafeChord;

typedef struct {
    char* text;
    uint32_t api;
    CarafeSection* sections;
    int section_count;
    CarafeSetting* settings;
    int setting_count;
    CarafeGroup* groups;
    int group_count;
    CarafeSuggest* suggests;
    int suggest_count;
    CarafeKey* keys;
    int key_count;
    CarafeKey* pads;
    int pad_count;
    CarafeChord key_start[CARAFE_SOURCES];
    CarafeChord key_current[CARAFE_SOURCES];
    CarafeChord pad_start[CARAFE_SOURCES];
    CarafeChord pad_current[CARAFE_SOURCES];
} CarafeCatalog;

extern const char *const carafe_source_names[CARAFE_SOURCES];

RuntimeStatus overlay_menu_catalog_parse(const char *text, size_t length, CarafeCatalog **catalog);
RuntimeStatus overlay_menu_catalog_load(CarafeCatalog **catalog);
void overlay_menu_catalog_destroy(CarafeCatalog *catalog);
int overlay_menu_catalog_find_key(const CarafeCatalog *catalog, CarafeFile file, const char *key);
const char *overlay_menu_localized(const char *const *texts, unsigned language);
bool overlay_menu_setting_visible(const CarafeCatalog *catalog, const CarafeSetting *setting);
bool overlay_menu_when_holds(const CarafeCatalog *catalog, const CarafeWhen *when, CarafeWhenKind kind);
int overlay_menu_value_index(const CarafeSetting *setting, const char *text, bool present);

#endif
