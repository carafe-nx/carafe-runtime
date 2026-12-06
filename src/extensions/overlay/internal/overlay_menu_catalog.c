#include "overlay.h"
#include "overlay_menu_catalog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define MENU_FILE "romfs:/carafe/menu.txt"
#define MENU_LIMIT (1024 * 1024)
#define KEY_SIZE 64
#define MAX_SECTIONS 8
#define MAX_SETTINGS 320
#define MAX_GROUPS 32
#define MAX_PAGES 12
#define MAX_ROWS 96
#define MAX_PRESETS 8
#define MAX_SETS 32
#define MAX_SUGGESTS 48
#define MAX_KEYS 192
#define MAX_PADS 32
#define MAX_VALUES 24

typedef struct PendingWhen {
    char when[96];
} PendingWhen;

const char* const carafe_source_names[CARAFE_SOURCES] = {
    "A", "B", "X", "Y", "L", "R", "ZL", "ZR", "PLUS", "MINUS", "STICKL", "STICKR",
    "UP", "DOWN", "LEFT", "RIGHT", "LUP", "LDOWN", "LLEFT", "LRIGHT", "RUP", "RDOWN", "RLEFT", "RRIGHT",
};

static const char* const FILE_NAMES[CarafeFileCount] = { "program", "keys", "box64" };
static bool file_from_name(const char* name, CarafeFile* file) {
    for (int i = 0; i < CarafeFileCount; i++) {
        if (strcmp(name, FILE_NAMES[i]) == 0) {
            *file = (CarafeFile)i;
            return true;
        }
    }
    return false;
}

static char* next_field(char** cursor) {
    char* start = *cursor;
    if (start == NULL) {
        return NULL;
    }
    char* tab = strchr(start, '\t');
    if (tab != NULL) {
        *tab = '\0';
        *cursor = tab + 1;
    } else {
        *cursor = NULL;
    }
    return start;
}

static uint32_t api_mask(const char* text) {
    static const char* const NAMES[] = { "d3d8", "d3d9", "d3d10", "d3d11", "d3d12" };
    if (text == NULL || strcmp(text, "-") == 0) {
        return 0;
    }
    uint32_t mask = 0;
    for (size_t i = 0; i < sizeof(NAMES) / sizeof(NAMES[0]); i++) {
        const char* at = text;
        size_t length = strlen(NAMES[i]);
        while ((at = strstr(at, NAMES[i])) != NULL) {
            if ((at == text || at[-1] == ',') && (at[length] == '\0' || at[length] == ',')) {
                mask |= 1u << i;
            }
            at += length;
        }
    }
    return mask;
}

static CarafeFailure failure_from_name(const char* name) {
    if (strcmp(name, "crash") == 0) {
        return CarafeKindCrash;
    }
    if (strcmp(name, "memory") == 0) {
        return CarafeKindMemory;
    }
    if (strcmp(name, "threads") == 0) {
        return CarafeKindThreads;
    }
    return CarafeKindNone;
}

static int find_setting(const CarafeCatalog* catalog, const char* id) {
    for (int i = 0; i < catalog->setting_count; i++) {
        if (strcmp(catalog->settings[i].id, id) == 0) {
            return i;
        }
    }
    return -1;
}

int overlay_menu_catalog_find_key(const CarafeCatalog* catalog, CarafeFile file, const char* key) {
    for (int i = 0; i < catalog->setting_count; i++) {
        if (catalog->settings[i].file == file && strcasecmp(catalog->settings[i].key, key) == 0) {
            return i;
        }
    }
    return -1;
}

static void parse_when(const CarafeCatalog* catalog, const char* text, CarafeWhen* when) {
    when->kind = CarafeWhenAlways;
    when->setting = -1;
    when->values = 0;
    if (text == NULL || strcmp(text, "-") == 0) {
        return;
    }
    CarafeWhenKind kind = strncmp(text, "show:", 5) == 0 ? CarafeWhenShow : strncmp(text, "on:", 3) == 0 ? CarafeWhenOn
                                                                                                           : CarafeWhenAlways;
    if (kind == CarafeWhenAlways) {
        return;
    }
    const char* body = strchr(text, ':') + 1;
    const char* equals = strchr(body, '=');
    if (equals == NULL) {
        return;
    }
    char id[KEY_SIZE];
    snprintf(id, sizeof(id), "%.*s", (int)(equals - body), body);
    int setting = find_setting(catalog, id);
    if (setting < 0) {
        return;
    }
    uint32_t values = 0;
    for (const char* at = equals + 1; *at != '\0';) {
        char* end = NULL;
        long index = strtol(at, &end, 10);
        if (end == at) {
            break;
        }
        if (index >= 0 && index < 32) {
            values |= 1u << index;
        }
        at = *end == ',' ? end + 1 : end;
    }
    when->kind = kind;
    when->setting = setting;
    when->values = values;
}

int overlay_menu_value_index(const CarafeSetting* setting, const char* text, bool present) {
    for (int i = 0; i < setting->value_count; i++) {
        const char* value = setting->values[i].text;
        if (!present ? strcmp(value, "-") == 0 : strcasecmp(value, text) == 0) {
            return i;
        }
    }
    if (!present) {
        return setting->default_index >= 0 && setting->default_index < setting->value_count ? setting->default_index : 0;
    }
    return -1;
}

static void* grow(void* array, int count, size_t size, int capacity) {
    if (count >= capacity) {
        return NULL;
    }
    return (char*)array + (size_t)count * size;
}

static CarafeRow* add_row(CarafeRow* rows, int* count, CarafeRowKind kind, int index) {
    CarafeRow* row = grow(rows, *count, sizeof(CarafeRow), MAX_ROWS);
    if (row != NULL) {
        row->kind = kind;
        row->index = index;
        (*count)++;
    }
    return row;
}

static void texts(char **cursor, const char **out)
{
    for (size_t index = 0; index < CARAFE_TEXTS; ++index) {
        const char *field = next_field(cursor);
        out[index] = field ? field : "";
    }
}

const char *overlay_menu_localized(const char *const *texts, unsigned language)
{
    return language < CARAFE_TEXTS && texts[language] && *texts[language] ? texts[language] :
        texts[CarafeLanguageEn] ? texts[CarafeLanguageEn] : "";
}

static int read_index(const char *text)
{
    if (!text)
        return 0;
    char *end;
    long index = strtol(text, &end, 10);
    return end != text && *end == '\0' && index >= 0 && index < MAX_VALUES ? (int)index : 0;
}

static bool languages_match(char* line) {
    static const char* const CODES[CarafeLanguageCount] = {
        "ru", "en", "zh-Hans", "ja", "ko", "zh-Hant", "fr", "fr-CA", "de", "it", "es", "es-419", "nl", "pt", "pt-BR",
    };
    char* cursor = line;
    const char* kind = next_field(&cursor);
    if (kind == NULL || strcmp(kind, "languages") != 0) {
        return false;
    }
    for (int i = 0; i < CarafeLanguageCount; i++) {
        const char* code = next_field(&cursor);
        if (code == NULL || strcmp(code, CODES[i]) != 0) {
            return false;
        }
    }
    return cursor == NULL;
}

static bool parse_catalog(CarafeCatalog* catalog, PendingWhen* pending, char** group_when) {
    char* line = catalog->text;
    char* end = strchr(line, '\n');
    if (end == NULL || strncmp(line, "carafe-menu\t2", 13) != 0 || (line[13] != '\n' && line[13] != '\r')) {
        return false;
    }
    line = end + 1;
    end = strchr(line, '\n');
    if (end == NULL) {
        return false;
    }
    *end = '\0';
    line[strcspn(line, "\r")] = '\0';
    if (!languages_match(line)) {
        return false;
    }
    int section = -1;
    int group = -1;
    int last_setting = -1;
    int last_preset = -1;
    line = end + 1;
    while (*line != '\0') {
        end = strchr(line, '\n');
        if (end != NULL) {
            *end = '\0';
        }
        line[strcspn(line, "\r")] = '\0';
        char* cursor = line;
        char* kind = next_field(&cursor);
        if (kind == NULL || *kind == '\0') {
        } else if (strcmp(kind, "api") == 0) {
            catalog->api |= api_mask(next_field(&cursor));
        } else if (strcmp(kind, "section") == 0 && catalog->section_count < MAX_SECTIONS) {
            CarafeSection* s = &catalog->sections[catalog->section_count];
            s->id = next_field(&cursor);
            texts(&cursor,s->name);
            section = catalog->section_count++;
            s->rows = calloc(MAX_ROWS, sizeof(CarafeRow));
            s->presets = calloc(MAX_PRESETS, sizeof(CarafePreset));
            if (s->id == NULL || s->rows == NULL || s->presets == NULL) {
                return false;
            }
            group = -1;
            last_preset = -1;
            last_setting = -1;
        } else if (strcmp(kind, "group") == 0 && section >= 0 && catalog->group_count < MAX_GROUPS) {
            CarafeGroup* g = &catalog->groups[catalog->group_count];
            g->id = next_field(&cursor);
            group_when[catalog->group_count] = next_field(&cursor);
            texts(&cursor,g->name);
            group = catalog->group_count++;
            g->pages = calloc(MAX_PAGES, sizeof(CarafePage));
            if (g->id == NULL || g->pages == NULL) {
                return false;
            }
            add_row(catalog->sections[section].rows, &catalog->sections[section].row_count, CarafeRowGroup, group);
        } else if (strcmp(kind, "page") == 0 && group >= 0) {
            CarafeGroup* g = &catalog->groups[group];
            if (g->page_count < MAX_PAGES) {
                CarafePage* p = &g->pages[g->page_count++];
                p->id = next_field(&cursor);
                texts(&cursor,p->name);
                p->rows = calloc(MAX_ROWS, sizeof(CarafeRow));
                if (p->rows == NULL) {
                    return false;
                }
            }
        } else if (strcmp(kind, "end") == 0) {
            group = -1;
        } else if (strcmp(kind, "setting") == 0 && section >= 0 && catalog->setting_count < MAX_SETTINGS) {
            CarafeSetting* s = &catalog->settings[catalog->setting_count];
            s->id = next_field(&cursor);
            const char* file = next_field(&cursor);
            s->key = next_field(&cursor);
            const char* apply = next_field(&cursor);
            const char* index = next_field(&cursor);
            const char* when = next_field(&cursor);
            const char* api = next_field(&cursor);
            texts(&cursor,s->name);
            texts(&cursor,s->hint);
            if (s->id == NULL || file == NULL || s->key == NULL || !file_from_name(file, &s->file)) {
                last_setting = -1;
                goto next;
            }
            s->now = apply != NULL && strcmp(apply, "now") == 0;
            s->default_index = read_index(index);
            s->api = api_mask(api);
            s->values = calloc(MAX_VALUES, sizeof(CarafeValue));
            if (s->values == NULL) {
                return false;
            }
            snprintf(pending[catalog->setting_count].when, sizeof(pending[0].when), "%s", when != NULL ? when : "-");
            last_setting = catalog->setting_count++;
            if (group >= 0) {
                CarafeGroup* g = &catalog->groups[group];
                if (g->page_count == 0) {
                    g->pages[0].id = g->id;
                    memcpy(g->pages[0].name, g->name, sizeof(g->name));
                    g->pages[0].rows = calloc(MAX_ROWS, sizeof(CarafeRow));
                    if (g->pages[0].rows == NULL) {
                        return false;
                    }
                    g->page_count = 1;
                }
                CarafePage* p = &g->pages[g->page_count - 1];
                add_row(p->rows, &p->row_count, CarafeRowSetting, last_setting);
            } else {
                add_row(catalog->sections[section].rows, &catalog->sections[section].row_count, CarafeRowSetting,
                    last_setting);
            }
        } else if (strcmp(kind, "value") == 0 && last_setting >= 0) {
            CarafeSetting* s = &catalog->settings[last_setting];
            if (s->value_count < MAX_VALUES) {
                CarafeValue* v = &s->values[s->value_count++];
                const char* text = next_field(&cursor);
                v->text = text != NULL ? text : "-";
                texts(&cursor,v->label);
            }
        } else if (strcmp(kind, "preset") == 0 && section >= 0) {
            CarafeSection* s = &catalog->sections[section];
            if (s->preset_count < MAX_PRESETS) {
                CarafePreset* p = &s->presets[s->preset_count];
                p->id = next_field(&cursor);
                texts(&cursor,p->name);
                texts(&cursor,p->hint);
                p->sets = calloc(MAX_SETS, sizeof(CarafeSet));
                if (p->sets == NULL) {
                    return false;
                }
                last_preset = s->preset_count++;
            }
        } else if (strcmp(kind, "set") == 0 && section >= 0 && last_preset >= 0) {
            CarafePreset* p = &catalog->sections[section].presets[last_preset];
            const char* id = next_field(&cursor);
            const char* value = next_field(&cursor);
            int setting = id != NULL ? find_setting(catalog, id) : -1;
            if (setting >= 0 && value != NULL && read_index(value) < catalog->settings[setting].value_count &&
                p->set_count < MAX_SETS) {
                p->sets[p->set_count].setting = setting;
                p->sets[p->set_count].value = read_index(value);
                p->set_count++;
            }
        } else if (strcmp(kind, "suggest") == 0 && catalog->suggest_count < MAX_SUGGESTS) {
            const char* which = next_field(&cursor);
            const char* id = next_field(&cursor);
            const char* value = next_field(&cursor);
            int setting = id != NULL ? find_setting(catalog, id) : -1;
            if (which != NULL && setting >= 0 && value != NULL && read_index(value) < catalog->settings[setting].value_count) {
                CarafeSuggest* s = &catalog->suggests[catalog->suggest_count++];
                s->kind = failure_from_name(which);
                s->setting = setting;
                s->value = read_index(value);
                texts(&cursor,s->why);
            }
        } else if ((strcmp(kind, "key") == 0 && catalog->key_count < MAX_KEYS)
            || (strcmp(kind, "pad") == 0 && catalog->pad_count < MAX_PADS)) {
            bool pad = kind[0] == 'p';
            CarafeKey* k = pad ? &catalog->pads[catalog->pad_count++] : &catalog->keys[catalog->key_count++];
            const char* code = next_field(&cursor);
            k->code = code != NULL ? (unsigned int)strtoul(code, NULL, 0) : 0;
            texts(&cursor,k->label);
        }
    next:
        if (end == NULL) {
            break;
        }
        line = end + 1;
    }
    return catalog->section_count > 0;
}

void overlay_menu_catalog_destroy(CarafeCatalog* catalog) {
    if (catalog == NULL) {
        return;
    }
    for (int i = 0; catalog->sections != NULL && i < catalog->section_count; i++) {
        for (int p = 0; p < catalog->sections[i].preset_count; p++) {
            free(catalog->sections[i].presets[p].sets);
        }
        free(catalog->sections[i].rows);
        free(catalog->sections[i].presets);
    }
    for (int i = 0; catalog->groups != NULL && i < catalog->group_count; i++) {
        for (int p = 0; p < catalog->groups[i].page_count; p++) {
            free(catalog->groups[i].pages[p].rows);
        }
        free(catalog->groups[i].pages);
    }
    for (int i = 0; catalog->settings != NULL && i < catalog->setting_count; i++) {
        free(catalog->settings[i].values);
    }
    free(catalog->sections);
    free(catalog->settings);
    free(catalog->groups);
    free(catalog->suggests);
    free(catalog->keys);
    free(catalog->pads);
    free(catalog->text);
    free(catalog);
}

bool overlay_menu_when_holds(const CarafeCatalog* catalog, const CarafeWhen* when, CarafeWhenKind kind) {
    if (when->kind != kind || when->setting < 0) {
        return true;
    }
    int value = catalog->settings[when->setting].current;
    return value >= 0 && value < 32 && (when->values & (1u << value)) != 0;
}

bool overlay_menu_setting_visible(const CarafeCatalog* catalog, const CarafeSetting* setting) {
    if (catalog->api != 0 && setting->api != 0 && (catalog->api & setting->api) == 0) {
        return false;
    }
    return overlay_menu_when_holds(catalog, &setting->when, CarafeWhenShow);
}

RuntimeStatus overlay_menu_catalog_parse(const char *text, size_t length, CarafeCatalog **out_catalog)
{
    if (!out_catalog || !text || length == 0 || length > MENU_LIMIT || memchr(text, '\0', length))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_catalog = NULL;
    CarafeCatalog *catalog = calloc(1, sizeof(*catalog));
    PendingWhen *pending = calloc(MAX_SETTINGS, sizeof(*pending));
    char **group_when = calloc(MAX_GROUPS, sizeof(*group_when));
    RuntimeStatus status = RUNTIME_STATUS_OUT_OF_MEMORY;
    if (catalog && pending && group_when) {
        catalog->text = malloc(length + 1);
        catalog->sections = calloc(MAX_SECTIONS, sizeof(*catalog->sections));
        catalog->settings = calloc(MAX_SETTINGS, sizeof(*catalog->settings));
        catalog->groups = calloc(MAX_GROUPS, sizeof(*catalog->groups));
        catalog->suggests = calloc(MAX_SUGGESTS, sizeof(*catalog->suggests));
        catalog->keys = calloc(MAX_KEYS, sizeof(*catalog->keys));
        catalog->pads = calloc(MAX_PADS, sizeof(*catalog->pads));
        if (catalog->text && catalog->sections && catalog->settings && catalog->groups && catalog->suggests &&
            catalog->keys && catalog->pads) {
            memcpy(catalog->text, text, length);
            catalog->text[length] = '\0';
            status = parse_catalog(catalog, pending, group_when) ? RUNTIME_STATUS_OK : RUNTIME_STATUS_INVALID_ARGUMENT;
        }
    }
    if (status == RUNTIME_STATUS_OK) {
        for (int index = 0; index < catalog->setting_count; ++index)
            parse_when(catalog, pending[index].when, &catalog->settings[index].when);
        for (int index = 0; index < catalog->group_count; ++index)
            parse_when(catalog, group_when[index], &catalog->groups[index].when);
        *out_catalog = catalog;
    } else {
        overlay_menu_catalog_destroy(catalog);
    }
    free(pending);
    free(group_when);
    return status;
}

RuntimeStatus overlay_menu_catalog_load(CarafeCatalog **out_catalog)
{
    FILE *file = fopen(MENU_FILE, "rb");
    if (!file)
        return RUNTIME_STATUS_NOT_FOUND;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    long length = ftell(file);
    if (length <= 0 || length > MENU_LIMIT || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    char *text = malloc((size_t)length);
    if (!text) {
        fclose(file);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    size_t read = fread(text, 1, (size_t)length, file);
    fclose(file);
    RuntimeStatus status = read == (size_t)length ? overlay_menu_catalog_parse(text, read, out_catalog) :
        RUNTIME_STATUS_INVALID_ARGUMENT;
    free(text);
    return status;
}
