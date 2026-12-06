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

static RuntimeStatus delete_entry(RegistryStore *store, RegistryNode *node, const RegistryPackageEntry *entry)
{
    if (!node)
        return RUNTIME_STATUS_OK;
    if (entry->action == PACKAGE_DELETE_KEY) {
        if (node->protected_key)
            return RUNTIME_STATUS_PERMISSION_DENIED;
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
