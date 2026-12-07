#include "overlay_menu_view.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

const char *overlay_registry_hive_name(int hive)
{
    return hive == CARAFE_REG_HIVE_MACHINE ? "HKEY_LOCAL_MACHINE" : "HKEY_CURRENT_USER";
}

static RegistryName name_of(const char *name)
{
    return (RegistryName){name, strlen(name), REGISTRY_UTF8};
}

static int pending_index(const OverlayConsoleMenu *menu, RegistryKey key, const char *name)
{
    for (int index = 0; index < menu->registry_change_count; ++index) {
        const OverlayRegistryChange *change = &menu->registry_changes[index];
        if (change->parent == menu->reg_key && change->key == key && (key || strcasecmp(change->name, name) == 0))
            return index;
    }
    return -1;
}

static RuntimeStatus enumerate_children(OverlayConsoleMenu *menu)
{
    for (size_t index = 0; menu->reg_count < REG_MAX_ENTRIES; ++index) {
        CarafeRegEntry *entry = &menu->reg_entries[menu->reg_count];
        *entry = (CarafeRegEntry){.key = true};
        RegistryKeyInfo info;
        RegistryNameBuffer name = {entry->name, sizeof(entry->name) - 1, 0, REGISTRY_UTF8};
        RuntimeStatus status = registry_enum_key(menu->registry, menu->reg_key, index, &name, &info);
        if (status == RUNTIME_STATUS_LIMIT_REACHED)
            continue;
        if (status == RUNTIME_STATUS_NOT_FOUND)
            return RUNTIME_STATUS_OK;
        if (status != RUNTIME_STATUS_OK)
            return status;
        entry->name[name.size] = '\0';
        entry->key_id = info.key;
        if (pending_index(menu, info.key, entry->name) >= 0)
            entry->state = CarafeRegDeleted;
        ++menu->reg_count;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus enumerate_values(OverlayConsoleMenu *menu)
{
    for (size_t index = 0; menu->reg_count < REG_MAX_ENTRIES; ++index) {
        CarafeRegEntry *entry = &menu->reg_entries[menu->reg_count];
        *entry = (CarafeRegEntry){0};
        RegistryNameBuffer name = {entry->name, sizeof(entry->name) - 1, 0, REGISTRY_UTF8};
        RegistryValueBuffer value = {entry->data, sizeof(entry->data), 0, 0};
        RuntimeStatus status = registry_enum_value(menu->registry, menu->reg_key, index, &name, &value);
        if (status == RUNTIME_STATUS_NOT_FOUND)
            return RUNTIME_STATUS_OK;
        if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_LIMIT_REACHED)
            return status;
        if (name.size >= sizeof(entry->name))
            continue;
        entry->name[name.size] = '\0';
        entry->truncated = value.size > sizeof(entry->data);
        entry->size = entry->truncated ? 0 : (uint32_t)value.size;
        entry->type = value.type;
        ++menu->reg_count;
    }
    return RUNTIME_STATUS_OK;
}

static CarafeRegEntry *find_value(const OverlayConsoleMenu *menu, const char *name)
{
    for (int index = 0; index < menu->reg_count; ++index) {
        CarafeRegEntry *entry = &menu->reg_entries[index];
        if (!entry->key && strcasecmp(entry->name, name) == 0)
            return entry;
    }
    return NULL;
}

static void merge_changes(OverlayConsoleMenu *menu)
{
    for (int index = 0; index < menu->registry_change_count; ++index) {
        const OverlayRegistryChange *change = &menu->registry_changes[index];
        if (change->parent != menu->reg_key || change->key)
            continue;
        CarafeRegEntry *entry = find_value(menu, change->name);
        if (!entry) {
            if (change->deleted || menu->reg_count == REG_MAX_ENTRIES)
                continue;
            entry = &menu->reg_entries[menu->reg_count++];
            *entry = (CarafeRegEntry){.state = CarafeRegAdded};
            snprintf(entry->name, sizeof(entry->name), "%s", change->name);
        } else {
            entry->state = change->deleted ? CarafeRegDeleted : CarafeRegChanged;
            entry->live_type = entry->type;
            entry->live_size = entry->size;
            memcpy(entry->live_data, entry->data, entry->size);
        }
        if (!change->deleted) {
            entry->type = change->type;
            entry->size = change->size;
            entry->truncated = false;
            memcpy(entry->data, change->data, change->size);
        }
    }
}

RuntimeStatus overlay_registry_refresh(OverlayConsoleMenu *menu)
{
    ++menu->generation;
    menu->reg_count = 0;
    if (menu->reg_hive < 0)
        return RUNTIME_STATUS_OK;
    RuntimeStatus status = enumerate_children(menu);
    if (status == RUNTIME_STATUS_OK)
        status = enumerate_values(menu);
    merge_changes(menu);
    menu->reg_missing = status != RUNTIME_STATUS_OK;
    return status;
}

RuntimeStatus overlay_registry_open(OverlayConsoleMenu *menu)
{
    if (!menu->registry)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    if (!menu->reg_entries)
        menu->reg_entries = calloc(REG_MAX_ENTRIES, sizeof(*menu->reg_entries));
    if (!menu->reg_entries)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    menu->reg = true;
    menu->reg_hive = -1;
    menu->reg_focus = menu->reg_scroll = 0;
    menu->reg_count = 0;
    menu->reg_path[0] = '\0';
    menu->reg_armed = false;
    return RUNTIME_STATUS_OK;
}

void overlay_registry_close(OverlayConsoleMenu *menu)
{
    menu->reg = menu->edit = false;
    free(menu->reg_entries);
    menu->reg_entries = NULL;
}

RuntimeStatus overlay_registry_descend(OverlayConsoleMenu *menu, const CarafeRegEntry *entry, int hive)
{
    if (!entry) {
        menu->reg_hive = hive;
        menu->reg_key = menu->roots[hive];
        menu->reg_path[0] = '\0';
    } else {
        size_t used = strlen(menu->reg_path);
        size_t length = strlen(entry->name);
        if (used + length + (used != 0) >= sizeof(menu->reg_path))
            return RUNTIME_STATUS_LIMIT_REACHED;
        if (used)
            menu->reg_path[used++] = '\\';
        memcpy(menu->reg_path + used, entry->name, length + 1);
        menu->reg_key = entry->key_id;
    }
    menu->reg_focus = menu->reg_scroll = 0;
    return overlay_registry_refresh(menu);
}

RuntimeStatus overlay_registry_ascend(OverlayConsoleMenu *menu)
{
    if (menu->reg_hive < 0) {
        overlay_registry_close(menu);
        return RUNTIME_STATUS_OK;
    }
    menu->reg_armed = false;
    menu->reg_focus = menu->reg_scroll = 0;
    if (!*menu->reg_path) {
        menu->reg_focus = menu->reg_hive;
        menu->reg_hive = -1;
        return RUNTIME_STATUS_OK;
    }
    char *slash = strrchr(menu->reg_path, '\\');
    if (slash)
        *slash = '\0';
    else
        menu->reg_path[0] = '\0';
    RegistryKeyInfo info;
    RuntimeStatus status = registry_open_key(menu->registry, menu->roots[menu->reg_hive], name_of(menu->reg_path), 0,
                                             &info);
    if (status != RUNTIME_STATUS_OK)
        return status;
    menu->reg_key = info.key;
    return overlay_registry_refresh(menu);
}

static RuntimeStatus stage_change(OverlayConsoleMenu *menu, RegistryKey key, const char *name, uint32_t type,
                                  const uint8_t *data, size_t size, bool deleted)
{
    int index = pending_index(menu, key, name);
    if (size > CARAFE_REG_DATA)
        return RUNTIME_STATUS_LIMIT_REACHED;
    if (!menu->registry_changes)
        menu->registry_changes = calloc(REG_MAX_PENDING, sizeof(*menu->registry_changes));
    if (!menu->registry_changes)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    if (index < 0) {
        if (menu->registry_change_count == REG_MAX_PENDING)
            return RUNTIME_STATUS_LIMIT_REACHED;
        index = menu->registry_change_count++;
    }
    OverlayRegistryChange *change = &menu->registry_changes[index];
    change->parent = menu->reg_key;
    change->key = key;
    change->type = type;
    change->size = (uint32_t)size;
    change->deleted = deleted;
    snprintf(change->name, sizeof(change->name), "%s", name);
    if (size)
        memcpy(change->data, data, size);
    return overlay_registry_refresh(menu);
}

RuntimeStatus overlay_registry_stage(OverlayConsoleMenu *menu, const char *name, uint32_t type,
                                      const uint8_t *data, size_t size, bool deleted)
{
    return stage_change(menu, 0, name, type, data, size, deleted);
}

RuntimeStatus overlay_registry_stage_key_removal(OverlayConsoleMenu *menu, const CarafeRegEntry *entry)
{
    return stage_change(menu, entry->key_id, entry->name, 0, NULL, 0, true);
}

static void drop_change(OverlayConsoleMenu *menu, int index)
{
    --menu->registry_change_count;
    memmove(&menu->registry_changes[index], &menu->registry_changes[index + 1],
            (size_t)(menu->registry_change_count - index) * sizeof(*menu->registry_changes));
}

RuntimeStatus overlay_registry_remove_pending(OverlayConsoleMenu *menu, const CarafeRegEntry *entry)
{
    int index = pending_index(menu, entry->key_id, entry->name);
    if (index < 0)
        return RUNTIME_STATUS_OK;
    drop_change(menu, index);
    return overlay_registry_refresh(menu);
}

RuntimeStatus overlay_registry_apply(OverlayConsoleMenu *menu)
{
    while (menu->registry_change_count > 0) {
        const OverlayRegistryChange *change = &menu->registry_changes[0];
        RegistryName name = name_of(change->name);
        RuntimeStatus status = change->key ? registry_editor_delete_key(menu->registry, change->key) :
            change->deleted ? registry_editor_delete_value(menu->registry, change->parent, name) :
            registry_editor_set_value(menu->registry, change->parent, name, change->type, change->data, change->size);
        if (status != RUNTIME_STATUS_OK && !(change->deleted && status == RUNTIME_STATUS_NOT_FOUND))
            return status;
        drop_change(menu, 0);
    }
    return menu->reg ? overlay_registry_refresh(menu) : RUNTIME_STATUS_OK;
}

bool overlay_registry_number(uint32_t type)
{
    return type == REGISTRY_REG_DWORD || type == REGISTRY_REG_QWORD;
}

bool overlay_registry_editable(const CarafeRegEntry *entry)
{
    return !entry->key && !entry->truncated && (overlay_registry_number(entry->type) ||
        entry->type == REGISTRY_REG_SZ || entry->type == REGISTRY_REG_EXPAND_SZ);
}

static bool append_utf8(char *out, size_t capacity, size_t *used, uint32_t point)
{
    size_t units = point < 0x80 ? 1 : point < 0x800 ? 2 : point < 0x10000 ? 3 : 4;
    if (*used + units >= capacity)
        return false;
    static const uint8_t starts[] = {0, 0, 0xc0, 0xe0, 0xf0};
    for (size_t index = units - 1; index > 0; --index) {
        out[*used + index] = (char)(0x80u | (point & 0x3fu));
        point >>= 6;
    }
    out[*used] = (char)(starts[units] | point);
    *used += units;
    return true;
}

static void format_string(const uint8_t *data, uint32_t size, bool multiple, char *out, size_t capacity)
{
    size_t used = 0;
    for (uint32_t offset = 0; offset + 1 < size; offset += 2) {
        uint32_t point = (uint32_t)data[offset] | (uint32_t)data[offset + 1] << 8;
        if (point == 0) {
            if (!multiple || offset + 3 >= size || (data[offset + 2] == 0 && data[offset + 3] == 0))
                break;
            point = ' ';
        } else if (point >= 0xd800 && point < 0xdc00 && offset + 3 < size) {
            uint32_t low = (uint32_t)data[offset + 2] | (uint32_t)data[offset + 3] << 8;
            if (low >= 0xdc00 && low < 0xe000) {
                point = 0x10000 + ((point - 0xd800) << 10) + low - 0xdc00;
                offset += 2;
            }
        }
        if (point >= 0xd800 && point < 0xe000)
            point = 0xfffd;
        if (!append_utf8(out, capacity, &used, point))
            break;
    }
    out[used] = '\0';
}

void overlay_registry_format(uint32_t type, const uint8_t *data, uint32_t size, char *out, size_t capacity)
{
    if (!capacity)
        return;
    if (overlay_registry_number(type) && size >= 4 && size <= 8) {
        uint64_t number = 0;
        for (uint32_t index = 0; index < size; ++index)
            number |= (uint64_t)data[index] << (8 * index);
        snprintf(out, capacity, "%" PRIu64, number);
    } else if (type == REGISTRY_REG_SZ || type == REGISTRY_REG_EXPAND_SZ || type == REGISTRY_REG_MULTI_SZ) {
        format_string(data, size, type == REGISTRY_REG_MULTI_SZ, out, capacity);
    } else {
        out[0] = '\0';
        size_t used = 0;
        for (uint32_t index = 0; index < size && used + 3 < capacity; ++index)
            used += (size_t)snprintf(out + used, capacity - used, "%s%02X", index ? " " : "", data[index]);
    }
}

size_t overlay_registry_string_bytes(const char *text, uint8_t *out, size_t capacity)
{
    size_t length = 0;
    while (*text) {
        size_t bytes = overlay_ui_character_size(text);
        uint32_t point = (uint8_t)*text & (bytes == 1 ? 0x7fu : bytes == 2 ? 0x1fu : bytes == 3 ? 0xfu : 7u);
        for (size_t index = 1; index < bytes; ++index)
            point = (point << 6) | ((uint8_t)text[index] & 0x3fu);
        text += bytes;
        if (point > 0x10ffff || (point >= 0xd800 && point < 0xe000))
            point = 0xfffd;
        if (length + (point >= 0x10000 ? 6u : 4u) > capacity)
            return 0;
        if (point >= 0x10000) {
            uint32_t high = 0xd800u + ((point - 0x10000u) >> 10);
            out[length++] = (uint8_t)high;
            out[length++] = (uint8_t)(high >> 8);
            point = 0xdc00u + (point & 0x3ffu);
        }
        out[length++] = (uint8_t)point;
        out[length++] = (uint8_t)(point >> 8);
    }
    if (length + 2 > capacity)
        return 0;
    out[length++] = 0;
    out[length++] = 0;
    return length;
}
