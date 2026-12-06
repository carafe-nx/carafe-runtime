#include "registry_title.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

enum {
    PACKAGE_TEXT_LIMIT = 1024 * 1024,
    PACKAGE_STATE_LIMIT = 2 * PACKAGE_TEXT_LIMIT,
    PACKAGE_MAX_STATE_OPERATIONS = 256,
    PACKAGE_INITIAL_OPERATIONS = 16,
    PACKAGE_HASH_LENGTH = 16
};

static const char package_path[] = "carafe/registry.txt";
static const char pending_path[] = "switch/wine/carafe/registry-pending.txt";
static const char removed_path[] = "switch/wine/carafe/registry-removed.txt";
static const char applied_path[] = "switch/wine/carafe/registry-applied";
static const char package_header[] = "carafe-registry\t1";
static const char pending_header[] = "carafe-registry-pending\t1";
static const char removed_header[] = "carafe-registry-removed\t1";

typedef enum RegistryPackageAction {
    PACKAGE_SET,
    PACKAGE_DELETE,
    PACKAGE_DELETE_KEY,
    PACKAGE_RESTORE,
    PACKAGE_RESTORE_KEY
} RegistryPackageAction;

typedef enum RegistryPackageKind {
    PACKAGE_DEFAULTS,
    PACKAGE_PENDING,
    PACKAGE_REMOVED
} RegistryPackageKind;

typedef struct RegistryPackageEntry {
    RegistryPackageAction action;
    RegistryTitleHive hive;
    const char *path;
    const char *name;
    RegistryWide wide_path;
    RegistryWide wide_name;
    uint16_t *path_storage;
    uint16_t *name_storage;
    uint32_t type;
    const void *data;
    size_t size;
} RegistryPackageEntry;

typedef struct RegistryPackageDocument {
    char *text;
    RegistryPackageEntry *entries;
    size_t count;
    size_t capacity;
    bool always;
    char hash[PACKAGE_HASH_LENGTH + 1];
} RegistryPackageDocument;

typedef struct RegistryRemovalList {
    const RegistryPackageEntry **entries;
    size_t count;
    bool dirty;
} RegistryRemovalList;

static void release_entry(RegistryPackageEntry *entry)
{
    free(entry->path_storage);
    free(entry->name_storage);
}

static void release_document(RegistryPackageDocument *document)
{
    for (size_t index = 0; index < document->count; ++index)
        release_entry(&document->entries[index]);
    free(document->entries);
    free(document->text);
    *document = (RegistryPackageDocument){0};
}

static bool hive_name_matches(const char *text, const char *upper)
{
    for (; *text && *upper; ++text, ++upper) {
        char character = *text >= 'a' && *text <= 'z' ? (char)(*text - ('a' - 'A')) : *text;
        if (character != *upper)
            return false;
    }
    return *text == *upper;
}

static bool parse_hive(const char *text, RegistryTitleHive *hive)
{
    if (hive_name_matches(text, "HKLM") || hive_name_matches(text, "HKEY_LOCAL_MACHINE"))
        *hive = REGISTRY_TITLE_MACHINE;
    else if (hive_name_matches(text, "HKCU") || hive_name_matches(text, "HKEY_CURRENT_USER"))
        *hive = REGISTRY_TITLE_USER;
    else
        return false;
    return true;
}

static size_t split_fields(char *line, char **fields, size_t capacity)
{
    size_t count = 0;
    while (line && count < capacity) {
        fields[count++] = line;
        char *tab = strchr(line, '\t');
        if (tab)
            *tab++ = '\0';
        line = tab;
    }
    return count + (line != NULL);
}

static void normalize_key_path(char *path)
{
    char *start = path;
    while (*start == '\\')
        ++start;
    char *output = path;
    for (; *start; ++start) {
        if (*start != '\\' || (start[1] && start[1] != '\\'))
            *output++ = *start;
    }
    *output = '\0';
}

static bool parse_payload(RegistryPackageEntry *entry, const char *type, char *hexadecimal)
{
    if (!*type)
        return false;
    for (; *type; ++type) {
        if (*type < '0' || *type > '9' || entry->type > (UINT32_MAX - (unsigned)(*type - '0')) / 10)
            return false;
        entry->type = 10 * entry->type + (unsigned)(*type - '0');
    }
    size_t digits = strlen(hexadecimal);
    if (digits % 2)
        return false;
    unsigned char *data = (unsigned char *)hexadecimal;
    for (size_t index = 0; index < digits; index += 2) {
        int high = registry_hex_digit(data[index]);
        int low = registry_hex_digit(data[index + 1]);
        if (high < 0 || low < 0)
            return false;
        data[index / 2] = (unsigned char)(high << 4 | low);
    }
    entry->data = data;
    entry->size = digits / 2;
    return true;
}

static RuntimeStatus store_entry(RegistryPackageDocument *document, RegistryPackageEntry *entry,
                                  RegistryPackageKind kind)
{
    if (kind == PACKAGE_PENDING && document->count == PACKAGE_MAX_STATE_OPERATIONS)
        return RUNTIME_STATUS_LIMIT_REACHED;
    if (document->count == document->capacity) {
        size_t capacity = document->capacity ? 2 * document->capacity : PACKAGE_INITIAL_OPERATIONS;
        RegistryPackageEntry *entries = realloc(document->entries, capacity * sizeof(*entries));
        if (!entries)
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        document->entries = entries;
        document->capacity = capacity;
    }
    RegistryName path = {entry->path, strlen(entry->path), REGISTRY_UTF8};
    RegistryName name = {entry->name, strlen(entry->name), REGISTRY_UTF8};
    RuntimeStatus status = registry_decode_name(path, REGISTRY_MAX_PATH_UNITS, &entry->wide_path, &entry->path_storage);
    if (status == RUNTIME_STATUS_OK)
        status = registry_decode_name(name, REGISTRY_MAX_VALUE_NAME_UNITS, &entry->wide_name, &entry->name_storage);
    if (status == RUNTIME_STATUS_OK)
        document->entries[document->count++] = *entry;
    else
        release_entry(entry);
    return status;
}

static RuntimeStatus parse_entry(RegistryPackageDocument *document, RegistryPackageKind kind, char *line)
{
    static const char *const operations[] = {"set", "delete", "deletekey", "restore", "restorekey"};
    enum { PAYLOAD_FIELDS = 6, VALUE_FIELDS = 4, KEY_FIELDS = 3 };
    char *fields[PAYLOAD_FIELDS];
    size_t count = split_fields(line, fields, PAYLOAD_FIELDS);
    if (kind == PACKAGE_DEFAULTS && strcmp(fields[0], "mode") == 0) {
        if (count != 2 || (strcmp(fields[1], "once") != 0 && strcmp(fields[1], "always") != 0))
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        document->always = strcmp(fields[1], "always") == 0;
        return RUNTIME_STATUS_OK;
    }
    size_t action = 0;
    while (action < sizeof(operations) / sizeof(operations[0]) && strcmp(fields[0], operations[action]) != 0)
        ++action;
    if (action == sizeof(operations) / sizeof(operations[0]))
        return RUNTIME_STATUS_OK;
    bool payload = action == PACKAGE_SET || action == PACKAGE_RESTORE;
    bool key = action == PACKAGE_DELETE_KEY || action == PACKAGE_RESTORE_KEY;
    RegistryPackageEntry entry = {.action = (RegistryPackageAction)action};
    if (count != (payload ? PAYLOAD_FIELDS : key ? KEY_FIELDS : VALUE_FIELDS) ||
        !parse_hive(fields[1], &entry.hive) ||
        (kind == PACKAGE_REMOVED && action != PACKAGE_DELETE && action != PACKAGE_DELETE_KEY) ||
        (kind == PACKAGE_PENDING && (action == PACKAGE_RESTORE || action == PACKAGE_RESTORE_KEY)))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    normalize_key_path(fields[2]);
    entry.path = fields[2];
    entry.name = key ? "" : fields[3];
    if ((action == PACKAGE_DELETE_KEY && !*entry.path) ||
        (payload && !parse_payload(&entry, fields[4], fields[5])))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return store_entry(document, &entry, kind);
}

static char *take_line(char **remaining)
{
    char *line = *remaining;
    char *next = strchr(line, '\n');
    char *end = next ? next : line + strlen(line);
    *remaining = next ? next + 1 : NULL;
    if (end != line && end[-1] == '\r')
        --end;
    *end = '\0';
    return line;
}

static void hash_package(RegistryPackageDocument *document, size_t size)
{
    uint64_t hash = UINT64_C(1469598103934665603);
    for (size_t index = 0; index < size; ++index) {
        hash ^= (unsigned char)document->text[index];
        hash *= UINT64_C(1099511628211);
    }
    snprintf(document->hash, sizeof(document->hash), "%016" PRIx64, hash);
}

static RuntimeStatus read_document(RegistryTitleStorage *storage, RegistryPackageKind kind,
                                   RegistryPackageDocument *document)
{
    static const char *const paths[] = {package_path, pending_path, removed_path};
    static const char *const headers[] = {package_header, pending_header, removed_header};
    bool bundled = kind == PACKAGE_DEFAULTS;
    size_t size;
    RuntimeStatus status = registry_title_read(storage, bundled, paths[kind],
        bundled ? PACKAGE_TEXT_LIMIT : PACKAGE_STATE_LIMIT, &document->text, &size);
    if (status != RUNTIME_STATUS_OK)
        return status == RUNTIME_STATUS_NOT_FOUND ? RUNTIME_STATUS_OK : status;
    if (memchr(document->text, '\0', size))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (bundled)
        hash_package(document, size);
    char *remaining = document->text;
    if (strcmp(take_line(&remaining), headers[kind]) != 0)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    while (remaining && status == RUNTIME_STATUS_OK)
        status = parse_entry(document, kind, take_line(&remaining));
    return status;
}

static bool under_path(RegistryWide ancestor, RegistryWide path)
{
    return ancestor.size <= path.size &&
        (ancestor.size == path.size || path.data[ancestor.size] == '\\') &&
        registry_compare_names(ancestor, (RegistryWide){path.data, ancestor.size}) == 0;
}

static bool same_value(const RegistryPackageEntry *left, const RegistryPackageEntry *right)
{
    return registry_compare_names(left->wide_path, right->wide_path) == 0 &&
           registry_compare_names(left->wide_name, right->wide_name) == 0;
}

static bool removal_covers(const RegistryPackageEntry *removal, const RegistryPackageEntry *entry, bool key)
{
    if (removal->hive != entry->hive)
        return false;
    return removal->action == PACKAGE_DELETE_KEY ? under_path(removal->wide_path, entry->wide_path) :
                                                 !key && same_value(removal, entry);
}

static bool removed_entry(const RegistryRemovalList *removals, const RegistryPackageEntry *entry, bool key)
{
    for (size_t index = 0; index < removals->count; ++index) {
        if (removal_covers(removals->entries[index], entry, key))
            return true;
    }
    return false;
}

static void record_pending_removal(RegistryRemovalList *removals, const RegistryPackageEntry *entry)
{
    if (entry->action == PACKAGE_SET) {
        for (size_t index = 0; index < removals->count;) {
            if (removal_covers(removals->entries[index], entry, false)) {
                --removals->count;
                memmove(&removals->entries[index], &removals->entries[index + 1],
                        (removals->count - index) * sizeof(removals->entries[0]));
                removals->dirty = true;
            } else {
                ++index;
            }
        }
    } else if (!removed_entry(removals, entry, entry->action == PACKAGE_DELETE_KEY)) {
        removals->entries[removals->count++] = entry;
        removals->dirty = true;
    }
}

static bool value_exists(const RegistryNode *node, RegistryWide name)
{
    for (size_t index = 0; index < node->value_count; ++index) {
        const RegistryValue *value = node->values[index];
        int comparison = registry_compare_names((RegistryWide){value->name, value->name_size}, name);
        if (comparison >= 0)
            return comparison == 0;
    }
    return false;
}

static bool contains_mount(const RegistryStore *store, const RegistryNode *node)
{
    for (const RegistryNode *mount = store->hives; mount; mount = mount->next_mount) {
        for (const RegistryNode *ancestor = mount->parent; ancestor; ancestor = ancestor->parent)
            if (ancestor == node)
                return true;
    }
    return false;
}

static RuntimeStatus delete_entry(RegistryStore *store, RegistryNode *node, const RegistryPackageEntry *entry)
{
    if (!node)
        return RUNTIME_STATUS_OK;
    if (entry->action == PACKAGE_DELETE_KEY) {
        if (node->protected_key)
            return RUNTIME_STATUS_PERMISSION_DENIED;
        if (contains_mount(store, node))
            return RUNTIME_STATUS_BUSY;
        registry_mark_changed(node);
        registry_remove_node(store, node);
        return RUNTIME_STATUS_OK;
    }
    RuntimeStatus status = registry_remove_value(node, entry->wide_name);
    if (status == RUNTIME_STATUS_OK)
        registry_mark_changed(node);
    return status == RUNTIME_STATUS_NOT_FOUND ? RUNTIME_STATUS_OK : status;
}

static RuntimeStatus apply_entry(RegistryStore *store, RegistryKey hive, const RegistryPackageEntry *entry)
{
    RegistryPathLocation location = {0};
    RuntimeStatus status = registry_locate_path(store, hive, entry->wide_path, REGISTRY_KEY_OPEN_LINK, &location);
    if (status != RUNTIME_STATUS_NOT_FOUND && status != RUNTIME_STATUS_OK)
        return status;
    RegistryNode *node = status == RUNTIME_STATUS_OK && !location.missing.size ? location.node : NULL;
    if (entry->action == PACKAGE_DELETE || entry->action == PACKAGE_DELETE_KEY)
        return delete_entry(store, node, entry);
    if (node && (entry->action == PACKAGE_RESTORE_KEY ||
        (entry->action == PACKAGE_RESTORE && value_exists(node, entry->wide_name))))
        return RUNTIME_STATUS_OK;
    if (!node) {
        status = registry_make_path(store, registry_get_node(store, hive), entry->wide_path, 0, &node);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    if (entry->action != PACKAGE_RESTORE_KEY) {
        status = registry_put_value(node, entry->wide_name, entry->type, entry->data, entry->size);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    registry_mark_changed(node);
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus read_package_marker(RegistryTitleStorage *storage, const char *hash, bool *matches)
{
    char *text;
    size_t size;
    RuntimeStatus status = registry_title_read(storage, false, applied_path, PACKAGE_TEXT_LIMIT, &text, &size);
    if (status == RUNTIME_STATUS_OK) {
        *matches = (size == PACKAGE_HASH_LENGTH && memcmp(text, hash, PACKAGE_HASH_LENGTH) == 0);
        free(text);
    }
    return status == RUNTIME_STATUS_NOT_FOUND ? RUNTIME_STATUS_OK : status;
}

static RuntimeStatus package_hive_roots(RegistryStore *store, RegistryKey *hives)
{
    static const char *const names[] = {"\\Registry\\Machine", "\\Registry\\" REGISTRY_LOCAL_USER_PATH};
    for (size_t index = 0; index < sizeof(names) / sizeof(names[0]); ++index) {
        RegistryKeyInfo info;
        RegistryName name = {names[index], strlen(names[index]), REGISTRY_UTF8};
        RuntimeStatus status = registry_open_key(store, REGISTRY_ABSOLUTE_PATH, name, 0, &info);
        if (status != RUNTIME_STATUS_OK)
            return status;
        hives[index] = info.key;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus apply_documents(RegistryTitleStorage *storage, RegistryStore *store, const RegistryKey *hives,
                                      const RegistryPackageDocument *package, const RegistryPackageDocument *pending,
                                      RegistryRemovalList *removals, bool matched)
{
    RuntimeStatus status = RUNTIME_STATUS_OK;
    for (size_t index = 0; index < package->count && status == RUNTIME_STATUS_OK; ++index) {
        const RegistryPackageEntry *entry = &package->entries[index];
        if (entry->action != PACKAGE_RESTORE && entry->action != PACKAGE_RESTORE_KEY &&
            (package->always || !matched || !registry_title_hive_loaded(storage, entry->hive)))
            status = apply_entry(store, hives[entry->hive], entry);
    }
    for (size_t index = 0; index < pending->count && status == RUNTIME_STATUS_OK; ++index) {
        const RegistryPackageEntry *entry = &pending->entries[index];
        status = apply_entry(store, hives[entry->hive], entry);
        if (status == RUNTIME_STATUS_OK)
            record_pending_removal(removals, entry);
    }
    for (size_t index = 0; index < package->count && status == RUNTIME_STATUS_OK; ++index) {
        const RegistryPackageEntry *entry = &package->entries[index];
        if ((entry->action == PACKAGE_RESTORE || entry->action == PACKAGE_RESTORE_KEY) &&
            !removed_entry(removals, entry, entry->action == PACKAGE_RESTORE_KEY))
            status = apply_entry(store, hives[entry->hive], entry);
    }
    return status;
}

static int format_removal_line(char *output, size_t capacity, const RegistryPackageEntry *entry)
{
    const char *hive = entry->hive == REGISTRY_TITLE_MACHINE ? "HKLM" : "HKCU";
    return entry->action == PACKAGE_DELETE_KEY ? snprintf(output, capacity, "deletekey\t%s\t%s\n", hive, entry->path) :
        snprintf(output, capacity, "delete\t%s\t%s\t%s\n", hive, entry->path, entry->name);
}

static RuntimeStatus save_removals(RegistryTitleStorage *storage, const RegistryRemovalList *removals)
{
    size_t length = sizeof(removed_header);
    for (size_t index = 0; index < removals->count; ++index) {
        int row_size = format_removal_line(NULL, 0, removals->entries[index]);
        if (row_size < 0 || (size_t)row_size > PACKAGE_STATE_LIMIT - length)
            return RUNTIME_STATUS_LIMIT_REACHED;
        length += (size_t)row_size;
    }
    char *text = malloc(length + 1);
    if (!text)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    memcpy(text, removed_header, sizeof(removed_header) - 1);
    text[sizeof(removed_header) - 1] = '\n';
    size_t offset = sizeof(removed_header);
    for (size_t index = 0; index < removals->count; ++index)
        offset += (size_t)format_removal_line(text + offset, length + 1 - offset, removals->entries[index]);
    RuntimeStatus status = registry_title_write(storage, removed_path, text, length);
    free(text);
    return status;
}

static RuntimeStatus apply_package(RegistryTitleStorage *storage, RegistryStore *store,
                                   const RegistryPackageDocument *package, const RegistryPackageDocument *pending,
                                   const RegistryPackageDocument *removed)
{
    if (!package->text && !pending->count)
        return RUNTIME_STATUS_OK;
    bool matched = false;
    RuntimeStatus status = package->text ? read_package_marker(storage, package->hash, &matched) : RUNTIME_STATUS_OK;
    RegistryKey hives[REGISTRY_TITLE_HIVE_COUNT];
    if (status == RUNTIME_STATUS_OK)
        status = package_hive_roots(store, hives);
    RegistryRemovalList removals = {.count = removed->count};
    size_t removal_capacity = removed->count + pending->count;
    if (status == RUNTIME_STATUS_OK && removal_capacity) {
        removals.entries = malloc(removal_capacity * sizeof(*removals.entries));
        if (!removals.entries)
            status = RUNTIME_STATUS_OUT_OF_MEMORY;
        else {
            for (size_t index = 0; index < removed->count; ++index)
                removals.entries[index] = &removed->entries[index];
        }
    }
    if (status == RUNTIME_STATUS_OK)
        status = apply_documents(storage, store, hives, package, pending, &removals, matched);
    if (status == RUNTIME_STATUS_OK)
        status = registry_store_flush_all(store);
    if (status == RUNTIME_STATUS_OK && removals.dirty)
        status = save_removals(storage, &removals);
    if (status == RUNTIME_STATUS_OK && package->text && !matched)
        status = registry_title_write(storage, applied_path, package->hash, PACKAGE_HASH_LENGTH);
    if (status == RUNTIME_STATUS_OK && pending->count)
        status = registry_title_write(storage, pending_path, pending_header, sizeof(pending_header) - 1);
    free(removals.entries);
    return status;
}

RuntimeStatus registry_title_apply_package(RegistryTitleStorage *storage, RegistryStore *store)
{
    RegistryPackageDocument package = {0}, pending = {0}, removed = {0};
    RuntimeStatus status = read_document(storage, PACKAGE_DEFAULTS, &package);
    if (status == RUNTIME_STATUS_INVALID_ARGUMENT || status == RUNTIME_STATUS_LIMIT_REACHED) {
        fprintf(stderr, "carafe registry: ignoring invalid package %s (status %d)\n", package_path, status);
        release_document(&package);
        status = RUNTIME_STATUS_OK;
    }
    if (status == RUNTIME_STATUS_OK)
        status = read_document(storage, PACKAGE_PENDING, &pending);
    if (status == RUNTIME_STATUS_OK)
        status = read_document(storage, PACKAGE_REMOVED, &removed);
    if (status == RUNTIME_STATUS_OK)
        status = apply_package(storage, store, &package, &pending, &removed);
    release_document(&removed);
    release_document(&pending);
    release_document(&package);
    return status;
}

static RuntimeStatus editor_path(RegistryNode *node, RegistryNode *hive, RegistryPackageEntry *entry)
{
    size_t units = 0;
    for (RegistryNode *part = node; part != hive; part = part->parent)
        units += part->name_size + (part->parent != hive);
    if (units > REGISTRY_MAX_PATH_UNITS)
        return RUNTIME_STATUS_LIMIT_REACHED;
    uint16_t *path = units ? malloc(units * sizeof(*path)) : NULL;
    if (units && !path)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    entry->path_storage = path;
    entry->wide_path = (RegistryWide){path, units};
    for (RegistryNode *part = node; part != hive; part = part->parent) {
        units -= part->name_size;
        memcpy(path + units, part->name, part->name_size * sizeof(*path));
        if (units)
            path[--units] = '\\';
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus editor_utf8(RegistryWide wide, char **text)
{
    RegistryNameBuffer buffer = {.encoding = REGISTRY_UTF8};
    RuntimeStatus status = registry_copy_name(wide, &buffer);
    if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_LIMIT_REACHED)
        return status;
    *text = malloc(buffer.size + 1);
    if (!*text)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    buffer.data = *text;
    buffer.capacity = buffer.size;
    status = registry_copy_name(wide, &buffer);
    (*text)[buffer.size] = '\0';
    if (status == RUNTIME_STATUS_OK && strpbrk(*text, "\t\r\n"))
        status = RUNTIME_STATUS_INVALID_ARGUMENT;
    return status;
}

static RuntimeStatus journal_editor_entry(RegistryTitleStorage *storage, const RegistryPackageEntry *entry)
{
    const char *hive = entry->hive == REGISTRY_TITLE_MACHINE ? "HKLM" : "HKCU";
    size_t prefix_size = sizeof(pending_header) + strlen(entry->path) + strlen(entry->name) + 32;
    if (prefix_size > PACKAGE_STATE_LIMIT || entry->size > (PACKAGE_STATE_LIMIT - prefix_size) / 2)
        return RUNTIME_STATUS_LIMIT_REACHED;
    size_t capacity = prefix_size + entry->size * 2;
    char *text = malloc(capacity);
    if (!text)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    size_t length = (size_t)snprintf(text, capacity, "%s\n", pending_header);
    if (entry->action == PACKAGE_SET) {
        static const char digits[] = "0123456789abcdef";
        const unsigned char *data = entry->data;
        length += (size_t)snprintf(text + length, capacity - length, "set\t%s\t%s\t%s\t%" PRIu32 "\t",
                                   hive, entry->path, entry->name, entry->type);
        for (size_t index = 0; index < entry->size; ++index) {
            text[length++] = digits[data[index] >> 4];
            text[length++] = digits[data[index] & 15];
        }
        text[length++] = '\n';
    } else {
        length += (size_t)format_removal_line(text + length, capacity - length, entry);
    }
    RuntimeStatus status = registry_title_write(storage, pending_path, text, length);
    free(text);
    return status;
}

static RuntimeStatus editor_persist(RegistryStore *store, RegistryTitleStorage *storage, RegistryNode *hive,
                                     const RegistryPackageEntry *entry)
{
    RegistryPackageDocument pending = {0}, removed = {0};
    RuntimeStatus status = read_document(storage, PACKAGE_PENDING, &pending);
    if (status == RUNTIME_STATUS_OK && pending.count)
        status = RUNTIME_STATUS_BUSY;
    if (status == RUNTIME_STATUS_OK)
        status = read_document(storage, PACKAGE_REMOVED, &removed);
    RegistryRemovalList removals = {.count = removed.count};
    if (status == RUNTIME_STATUS_OK) {
        removals.entries = malloc((removed.count + 1) * sizeof(*removals.entries));
        if (!removals.entries)
            status = RUNTIME_STATUS_OUT_OF_MEMORY;
        else
            for (size_t index = 0; index < removed.count; ++index)
                removals.entries[index] = &removed.entries[index];
    }
    if (status == RUNTIME_STATUS_OK)
        status = journal_editor_entry(storage, entry);
    if (status == RUNTIME_STATUS_OK)
        status = apply_entry(store, hive->id, entry);
    if (status == RUNTIME_STATUS_OK) {
        record_pending_removal(&removals, entry);
        if (removals.dirty)
            status = save_removals(storage, &removals);
    }
    if (status == RUNTIME_STATUS_OK)
        status = registry_save_hive_locked(store, hive);
    if (status == RUNTIME_STATUS_OK)
        status = registry_title_write(storage, pending_path, pending_header, sizeof(pending_header) - 1);
    free(removals.entries);
    release_document(&removed);
    release_document(&pending);
    return status;
}

static RuntimeStatus registry_editor_change(RegistryStore *store, RegistryKey key, RegistryName name,
                                            RegistryPackageEntry entry)
{
    if (!store || !store->owned_persistence_context)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RuntimeStatus status = registry_decode_name(name, REGISTRY_MAX_VALUE_NAME_UNITS,
                                                &entry.wide_name, &entry.name_storage);
    if (status != RUNTIME_STATUS_OK)
        return status;
    char *path = NULL, *value_name = NULL;
    RegistryKey roots[REGISTRY_TITLE_HIVE_COUNT];
    registry_mutex_lock(&store->persistence_mutex);
    status = package_hive_roots(store, roots);
    registry_mutex_lock(&store->tree_mutex);
    RegistryNode *node = status == RUNTIME_STATUS_OK ? registry_get_node(store, key) : NULL;
    RegistryNode *hive = registry_backing_hive(node);
    if (status == RUNTIME_STATUS_OK) {
        if (!node)
            status = RUNTIME_STATUS_NOT_FOUND;
        else if (!hive || (hive->id != roots[REGISTRY_TITLE_MACHINE] && hive->id != roots[REGISTRY_TITLE_USER]) ||
                 (node->flags & REGISTRY_KEY_VOLATILE) ||
                 (entry.action == PACKAGE_DELETE_KEY && node->protected_key))
            status = RUNTIME_STATUS_PERMISSION_DENIED;
        else if (entry.action == PACKAGE_DELETE_KEY && contains_mount(store, node))
            status = RUNTIME_STATUS_BUSY;
    }
    if (status == RUNTIME_STATUS_OK)
        status = editor_path(node, hive, &entry);
    if (status == RUNTIME_STATUS_OK)
        status = editor_utf8(entry.wide_path, &path);
    if (status == RUNTIME_STATUS_OK)
        status = editor_utf8(entry.wide_name, &value_name);
    if (status == RUNTIME_STATUS_OK) {
        entry.path = path;
        entry.name = value_name;
        entry.hive = hive->id == roots[REGISTRY_TITLE_MACHINE] ? REGISTRY_TITLE_MACHINE : REGISTRY_TITLE_USER;
        status = editor_persist(store, store->owned_persistence_context, hive, &entry);
    }
    registry_mutex_unlock(&store->tree_mutex);
    registry_mutex_unlock(&store->persistence_mutex);
    free(path);
    free(value_name);
    release_entry(&entry);
    return status;
}

RuntimeStatus registry_editor_set_value(RegistryStore *store, RegistryKey key, RegistryName name,
                                        uint32_t type, const void *data, size_t size)
{
    if (!data && size)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (store && !store->owned_persistence_context)
        return registry_set_value(store, key, name, type, data, size);
    return registry_editor_change(store, key, name,
        (RegistryPackageEntry){.action = PACKAGE_SET, .type = type, .data = data, .size = size});
}

RuntimeStatus registry_editor_delete_value(RegistryStore *store, RegistryKey key, RegistryName name)
{
    if (store && !store->owned_persistence_context)
        return registry_delete_value(store, key, name);
    return registry_editor_change(store, key, name, (RegistryPackageEntry){.action = PACKAGE_DELETE});
}

RuntimeStatus registry_editor_delete_key(RegistryStore *store, RegistryKey key)
{
    if (store && !store->owned_persistence_context)
        return registry_delete_key(store, key);
    return registry_editor_change(store, key, (RegistryName){0},
                                  (RegistryPackageEntry){.action = PACKAGE_DELETE_KEY});
}

static const char rollback_path[] = "switch/wine/carafe/registry-rollback.txt";
static const char retired_rollback_path[] = "switch/wine/carafe/registry-legacy-rollback-retired";
static const char rollback_header[] = "carafe-registry-rollback\t2\n";

enum {
    TRIAL_HIVE_COUNT = 2,
    TRIAL_METADATA_COUNT = 3,
    TRIAL_SECTION_COUNT = TRIAL_HIVE_COUNT + TRIAL_METADATA_COUNT,
    TRIAL_LENGTH_CAPACITY = 16,
    TRIAL_TEXT_LIMIT = TRIAL_HIVE_COUNT * REGISTRY_MAX_HIVE_BYTES +
                       TRIAL_METADATA_COUNT * PACKAGE_STATE_LIMIT + TRIAL_SECTION_COUNT * TRIAL_LENGTH_CAPACITY + 64
};

static const char *const trial_metadata_paths[TRIAL_METADATA_COUNT] = {pending_path, removed_path, applied_path};

typedef struct RegistryTrialSection {
    char *data;
    size_t size;
} RegistryTrialSection;

static bool legacy_rollback_unavailable(RuntimeStatus status)
{
    return status == RUNTIME_STATUS_PERMISSION_DENIED || status == RUNTIME_STATUS_IO_ERROR;
}

static RuntimeStatus read_trial(RegistryTitleStorage *storage, char **data, size_t *size, bool *from_legacy_storage)
{
    if (from_legacy_storage)
        *from_legacy_storage = false;
    RuntimeStatus status = registry_title_read(storage, false, rollback_path, TRIAL_TEXT_LIMIT, data, size);
    if (status != RUNTIME_STATUS_NOT_FOUND)
        return status;
    char *marker;
    size_t marker_size;
    status = registry_title_read(storage, false, retired_rollback_path, 0, &marker, &marker_size);
    free(marker);
    if (status == RUNTIME_STATUS_OK)
        return RUNTIME_STATUS_NOT_FOUND;
    if (status != RUNTIME_STATUS_NOT_FOUND)
        return status;
    status = registry_title_read_legacy_rollback(storage, PACKAGE_STATE_LIMIT, data, size);
    if (from_legacy_storage)
        *from_legacy_storage = status == RUNTIME_STATUS_OK;
    return legacy_rollback_unavailable(status) ? RUNTIME_STATUS_NOT_FOUND : status;
}

static RuntimeStatus gather_trial_sections(RegistryStore *store, RegistryTitleStorage *storage,
                                           RegistryTrialSection *sections)
{
    RegistryKey roots[REGISTRY_TITLE_HIVE_COUNT];
    RuntimeStatus status = package_hive_roots(store, roots);
    registry_mutex_lock(&store->tree_mutex);
    for (size_t index = 0; index < TRIAL_HIVE_COUNT && status == RUNTIME_STATUS_OK; ++index) {
        RegistryNode *hive = registry_get_node(store, roots[index]);
        if (!hive)
            status = RUNTIME_STATUS_NOT_FOUND;
        else
            status = registry_serialize_hive(hive, &sections[index].data, &sections[index].size);
    }
    registry_mutex_unlock(&store->tree_mutex);
    for (size_t index = 0; index < TRIAL_METADATA_COUNT && status == RUNTIME_STATUS_OK; ++index) {
        RegistryTrialSection *section = &sections[TRIAL_HIVE_COUNT + index];
        status = registry_title_read(storage, false, trial_metadata_paths[index], PACKAGE_STATE_LIMIT,
                                     &section->data, &section->size);
        if (status == RUNTIME_STATUS_NOT_FOUND)
            status = RUNTIME_STATUS_OK;
    }
    return status;
}

static RuntimeStatus write_trial(RegistryTitleStorage *storage, const RegistryTrialSection *sections)
{
    size_t capacity = sizeof(rollback_header) + TRIAL_SECTION_COUNT * TRIAL_LENGTH_CAPACITY;
    for (size_t index = 0; index < TRIAL_SECTION_COUNT; ++index)
        capacity += sections[index].size;
    char *data = malloc(capacity);
    if (!data)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    size_t offset = sizeof(rollback_header) - 1;
    memcpy(data, rollback_header, offset);
    for (size_t index = 0; index < TRIAL_SECTION_COUNT; ++index) {
        const RegistryTrialSection *section = &sections[index];
        if (!section->data) {
            memcpy(data + offset, "-\n", 2);
            offset += 2;
        } else {
            offset += (size_t)snprintf(data + offset, capacity - offset, "%zu\n", section->size);
            memcpy(data + offset, section->data, section->size);
            offset += section->size;
        }
    }
    RuntimeStatus status = registry_title_write(storage, rollback_path, data, offset);
    free(data);
    return status;
}

static RuntimeStatus parse_trial(char *data, size_t size, RegistryTrialSection *sections)
{
    const size_t header_size = sizeof(rollback_header) - 1;
    if (size < header_size || memcmp(data, rollback_header, header_size))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    char *cursor = data + header_size;
    char *end = data + size;
    for (size_t index = 0; index < TRIAL_SECTION_COUNT; ++index) {
        size_t limit = index < TRIAL_HIVE_COUNT ? REGISTRY_MAX_HIVE_BYTES : PACKAGE_STATE_LIMIT;
        if (index >= TRIAL_HIVE_COUNT && end - cursor >= 2 && cursor[0] == '-' && cursor[1] == '\n') {
            cursor += 2;
            continue;
        }
        if (cursor == end || *cursor < '0' || *cursor > '9')
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        size_t length = 0;
        for (; cursor != end && *cursor >= '0' && *cursor <= '9'; ++cursor) {
            size_t digit = (size_t)(*cursor - '0');
            if (length > (limit - digit) / 10)
                return RUNTIME_STATUS_INVALID_ARGUMENT;
            length = length * 10 + digit;
        }
        if (cursor == end || *cursor++ != '\n' || (size_t)(end - cursor) < length)
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        sections[index] = (RegistryTrialSection){cursor, length};
        cursor += length;
    }
    return cursor == end ? RUNTIME_STATUS_OK : RUNTIME_STATUS_INVALID_ARGUMENT;
}

static bool legacy_trial_header(const char *data, size_t size)
{
    const size_t length = sizeof(pending_header) - 1;
    return size >= length && !memcmp(data, pending_header, length) &&
        (size == length || data[length] == '\n' ||
         (size > length + 1 && data[length] == '\r' && data[length + 1] == '\n'));
}

RuntimeStatus registry_trial_snapshot(RegistryStore *store)
{
    if (!store || !store->owned_persistence_context)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RegistryTitleStorage *storage = store->owned_persistence_context;
    RegistryTrialSection sections[TRIAL_SECTION_COUNT] = {0};
    char *existing;
    size_t size;
    bool from_legacy_storage;
    registry_mutex_lock(&store->persistence_mutex);
    RuntimeStatus status = read_trial(storage, &existing, &size, &from_legacy_storage);
    if (status == RUNTIME_STATUS_OK && !legacy_trial_header(existing, size))
        status = parse_trial(existing, size, sections);
    if (status == RUNTIME_STATUS_OK && from_legacy_storage)
        status = registry_title_write(storage, rollback_path, existing, size);
    free(existing);
    if (status == RUNTIME_STATUS_NOT_FOUND) {
        status = gather_trial_sections(store, storage, sections);
        if (status == RUNTIME_STATUS_OK)
            status = write_trial(storage, sections);
        for (size_t index = 0; index < TRIAL_SECTION_COUNT; ++index)
            free(sections[index].data);
    }
    registry_mutex_unlock(&store->persistence_mutex);
    return status;
}

static void replace_hive_contents(RegistryNode *hive, RegistryNode *staged)
{
    RegistryNode original = *hive;
    hive->children = staged->children;
    hive->child_count = staged->child_count;
    hive->child_capacity = staged->child_capacity;
    hive->values = staged->values;
    hive->value_count = staged->value_count;
    hive->value_capacity = staged->value_capacity;
    hive->class_name = staged->class_name;
    hive->class_size = staged->class_size;
    hive->last_write_time = staged->last_write_time;
    hive->flags = staged->flags;
    ++hive->revision;
    for (size_t index = 0; index < hive->child_count; ++index)
        hive->children[index]->parent = hive;
    staged->children = original.children;
    staged->child_count = original.child_count;
    staged->values = original.values;
    staged->value_count = original.value_count;
    staged->class_name = original.class_name;
}

static RuntimeStatus restore_trial_hives(RegistryStore *store, const RegistryTrialSection *sections)
{
    RegistryKey roots[REGISTRY_TITLE_HIVE_COUNT];
    RegistryNode *hives[TRIAL_HIVE_COUNT] = {0}, *staged[TRIAL_HIVE_COUNT] = {0};
    RuntimeStatus status = package_hive_roots(store, roots);
    registry_mutex_lock(&store->tree_mutex);
    for (size_t index = 0; index < TRIAL_HIVE_COUNT && status == RUNTIME_STATUS_OK; ++index) {
        hives[index] = registry_get_node(store, roots[index]);
        if (!hives[index])
            status = RUNTIME_STATUS_NOT_FOUND;
        else if (contains_mount(store, hives[index]))
            status = RUNTIME_STATUS_BUSY;
        else
            status = registry_allocate_node(store, hives[index]->parent, (RegistryWide){0}, 0, &staged[index]);
        if (status == RUNTIME_STATUS_OK)
            status = registry_parse_hive(store, staged[index], sections[index].data, sections[index].size);
    }
    if (status == RUNTIME_STATUS_OK)
        for (size_t index = 0; index < TRIAL_HIVE_COUNT; ++index)
            replace_hive_contents(hives[index], staged[index]);
    for (size_t index = 0; index < TRIAL_HIVE_COUNT; ++index)
        if (staged[index])
            registry_free_node(store, staged[index]);
    for (size_t index = 0; index < TRIAL_HIVE_COUNT && status == RUNTIME_STATUS_OK; ++index)
        status = registry_save_hive_locked(store, hives[index]);
    registry_mutex_unlock(&store->tree_mutex);
    return status;
}

static RuntimeStatus restore_trial(RegistryStore *store, RegistryTitleStorage *storage, char *data, size_t size)
{
    RegistryTrialSection sections[TRIAL_SECTION_COUNT] = {0};
    RuntimeStatus status = parse_trial(data, size, sections);
    if (status == RUNTIME_STATUS_OK)
        status = restore_trial_hives(store, sections);
    for (size_t index = 0; index < TRIAL_METADATA_COUNT && status == RUNTIME_STATUS_OK; ++index) {
        const RegistryTrialSection *section = &sections[TRIAL_HIVE_COUNT + index];
        status = section->data ? registry_title_write(storage, trial_metadata_paths[index], section->data,
                                                       section->size) :
                                 registry_title_remove(storage, trial_metadata_paths[index]);
    }
    return status;
}

static RuntimeStatus flush_trial_roots_locked(RegistryStore *store, const RegistryKey *roots)
{
    for (size_t index = 0; index < TRIAL_HIVE_COUNT; ++index) {
        RegistryNode *hive = registry_get_node(store, roots[index]);
        if (!hive)
            return RUNTIME_STATUS_NOT_FOUND;
        RuntimeStatus status = registry_save_hive_locked(store, hive);
        if (status != RUNTIME_STATUS_OK)
            return status;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus restore_legacy_trial(RegistryStore *store, RegistryTitleStorage *storage,
                                           char *text, size_t size)
{
    if (memchr(text, '\0', size))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RegistryPackageDocument pending = {0}, removed = {0};
    char *remaining = text;
    (void)take_line(&remaining);
    RuntimeStatus status = RUNTIME_STATUS_OK;
    while (remaining && status == RUNTIME_STATUS_OK)
        status = parse_entry(&pending, PACKAGE_PENDING, take_line(&remaining));
    if (status == RUNTIME_STATUS_OK)
        status = read_document(storage, PACKAGE_REMOVED, &removed);
    RegistryKey roots[REGISTRY_TITLE_HIVE_COUNT];
    if (status == RUNTIME_STATUS_OK)
        status = package_hive_roots(store, roots);
    RegistryRemovalList removals = {.count = removed.count};
    if (status == RUNTIME_STATUS_OK) {
        removals.entries = calloc(removed.count + pending.count + 1, sizeof(*removals.entries));
        if (!removals.entries)
            status = RUNTIME_STATUS_OUT_OF_MEMORY;
        else
            for (size_t index = 0; index < removed.count; ++index)
                removals.entries[index] = &removed.entries[index];
    }
    registry_mutex_lock(&store->tree_mutex);
    for (size_t index = 0; index < pending.count && status == RUNTIME_STATUS_OK; ++index) {
        const RegistryPackageEntry *entry = &pending.entries[index];
        status = apply_entry(store, roots[entry->hive], entry);
        if (status == RUNTIME_STATUS_OK)
            record_pending_removal(&removals, entry);
    }
    if (status == RUNTIME_STATUS_OK)
        status = flush_trial_roots_locked(store, roots);
    registry_mutex_unlock(&store->tree_mutex);
    if (status == RUNTIME_STATUS_OK && removals.dirty)
        status = save_removals(storage, &removals);
    free(removals.entries);
    release_document(&pending);
    release_document(&removed);
    return status;
}

static RuntimeStatus clear_trial(RegistryTitleStorage *storage)
{
    RuntimeStatus status = registry_title_remove_legacy_rollback(storage);
    if (legacy_rollback_unavailable(status))
        status = registry_title_write(storage, retired_rollback_path, "", 0);
    return status == RUNTIME_STATUS_OK ? registry_title_remove(storage, rollback_path) : status;
}

RuntimeStatus registry_trial_rollback(RegistryStore *store)
{
    if (!store || !store->owned_persistence_context)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RegistryTitleStorage *storage = store->owned_persistence_context;
    char *data;
    size_t size;
    registry_mutex_lock(&store->persistence_mutex);
    RuntimeStatus status = read_trial(storage, &data, &size, NULL);
    if (status == RUNTIME_STATUS_OK) {
        status = legacy_trial_header(data, size) ? restore_legacy_trial(store, storage, data, size) :
                                                   restore_trial(store, storage, data, size);
        if (status == RUNTIME_STATUS_OK)
            status = clear_trial(storage);
    } else if (status == RUNTIME_STATUS_NOT_FOUND) {
        status = RUNTIME_STATUS_OK;
    }
    free(data);
    registry_mutex_unlock(&store->persistence_mutex);
    return status;
}

RuntimeStatus registry_trial_commit(RegistryStore *store)
{
    if (!store || !store->owned_persistence_context)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RegistryTitleStorage *storage = store->owned_persistence_context;
    RegistryPackageDocument pending = {0};
    registry_mutex_lock(&store->persistence_mutex);
    RuntimeStatus status = read_document(storage, PACKAGE_PENDING, &pending);
    if (status == RUNTIME_STATUS_OK && pending.count)
        status = RUNTIME_STATUS_BUSY;
    RegistryKey roots[REGISTRY_TITLE_HIVE_COUNT];
    if (status == RUNTIME_STATUS_OK)
        status = package_hive_roots(store, roots);
    if (status == RUNTIME_STATUS_OK) {
        registry_mutex_lock(&store->tree_mutex);
        status = flush_trial_roots_locked(store, roots);
        registry_mutex_unlock(&store->tree_mutex);
    }
    if (status == RUNTIME_STATUS_OK)
        status = clear_trial(storage);
    release_document(&pending);
    registry_mutex_unlock(&store->persistence_mutex);
    return status;
}
