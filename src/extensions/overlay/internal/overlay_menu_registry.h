#ifndef CARAFE_OVERLAY_MENU_REGISTRY_H
#define CARAFE_OVERLAY_MENU_REGISTRY_H

#include "overlay.h"
#include "registry.h"

enum {
    CARAFE_REG_PATH = 512, CARAFE_REG_NAME = 256, CARAFE_REG_DATA = 1024, CARAFE_REG_HIVE_MACHINE = 0,
    CARAFE_REG_HIVE_USER = 1, REG_MAX_ENTRIES = 192, REG_MAX_PENDING = 32, REG_LIST_TOP = 194,
    REG_TEXT_MAX = 200, REG_EDIT_W = 880, REG_LINE = 1024
};

typedef enum CarafeRegState {
    CarafeRegLive, CarafeRegChanged, CarafeRegDeleted, CarafeRegAdded
} CarafeRegState;

typedef struct CarafeRegEntry {
    bool key;
    bool truncated;
    RegistryKey key_id;
    char name[CARAFE_REG_NAME];
    uint32_t type;
    uint8_t data[CARAFE_REG_DATA];
    uint32_t size;
    CarafeRegState state;
    uint32_t live_type;
    uint8_t live_data[CARAFE_REG_DATA];
    uint32_t live_size;
} CarafeRegEntry;

typedef struct OverlayRegistryChange {
    RegistryKey parent;
    RegistryKey key;
    char name[CARAFE_REG_NAME];
    uint8_t data[CARAFE_REG_DATA];
    uint32_t type;
    uint32_t size;
    bool deleted;
} OverlayRegistryChange;

typedef struct OverlayConsoleMenu OverlayConsoleMenu;

const char *overlay_registry_hive_name(int hive);
RuntimeStatus overlay_registry_open(OverlayConsoleMenu *menu);
void overlay_registry_close(OverlayConsoleMenu *menu);
RuntimeStatus overlay_registry_descend(OverlayConsoleMenu *menu, const CarafeRegEntry *entry, int hive);
RuntimeStatus overlay_registry_ascend(OverlayConsoleMenu *menu);
RuntimeStatus overlay_registry_refresh(OverlayConsoleMenu *menu);
RuntimeStatus overlay_registry_stage(OverlayConsoleMenu *menu, const char *name, uint32_t type,
                                      const uint8_t *data, size_t size, bool deleted);
RuntimeStatus overlay_registry_stage_key_removal(OverlayConsoleMenu *menu, const CarafeRegEntry *entry);
RuntimeStatus overlay_registry_remove_pending(OverlayConsoleMenu *menu, const CarafeRegEntry *entry);
RuntimeStatus overlay_registry_apply(OverlayConsoleMenu *menu);
bool overlay_registry_editable(const CarafeRegEntry *entry);
bool overlay_registry_number(uint32_t type);
void overlay_registry_format(uint32_t type, const uint8_t *data, uint32_t size, char *out, size_t out_size);
size_t overlay_registry_string_bytes(const char *text, uint8_t *out, size_t capacity);
RuntimeStatus overlay_registry_input(OverlayConsoleMenu *menu, OverlayMenuCommand command);
RuntimeStatus overlay_registry_touch(OverlayConsoleMenu *menu, int kind, int value);
int overlay_registry_edit_keys(const OverlayConsoleMenu *menu, const char *const **keys, int *columns);
bool overlay_registry_edit_on_type(const OverlayConsoleMenu *menu);

#endif
