#include <string.h>

#include "registry_internal.h"

static const char classes_hive_name[] = "classes.reg";
static const char system_hive_name[] = "system.reg";
static const char user_hive_name[] = "user.reg";
static const char default_user_hive_name[] = "userdef.reg";
static const char machine_defaults[] =
    "WINE REGISTRY Version 2\n"
    "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Explorer\\\\User Shell Folders]\n"
    "\"Common AppData\"=\"C:\\\\ProgramData\"\n"
    "\"Common Desktop\"=\"C:\\\\users\\\\Public\\\\Desktop\"\n"
    "\"Common Documents\"=\"C:\\\\users\\\\Public\\\\Documents\"\n"
    "\"CommonMusic\"=\"C:\\\\users\\\\Public\\\\Music\"\n"
    "\"CommonPictures\"=\"C:\\\\users\\\\Public\\\\Pictures\"\n"
    "\"CommonVideo\"=\"C:\\\\users\\\\Public\\\\Videos\"\n"
    "\"{3D644C9B-1FB8-4f30-9B45-F670235F79C0}\"=\"C:\\\\users\\\\Public\\\\Downloads\"\n"
    "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Explorer\\\\Shell Folders]\n"
    "\"Common AppData\"=\"C:\\\\ProgramData\"\n"
    "\"Common Desktop\"=\"C:\\\\users\\\\Public\\\\Desktop\"\n"
    "\"Common Documents\"=\"C:\\\\users\\\\Public\\\\Documents\"\n"
    "\"CommonMusic\"=\"C:\\\\users\\\\Public\\\\Music\"\n"
    "\"CommonPictures\"=\"C:\\\\users\\\\Public\\\\Pictures\"\n"
    "\"CommonVideo\"=\"C:\\\\users\\\\Public\\\\Videos\"\n"
    "\"{3D644C9B-1FB8-4f30-9B45-F670235F79C0}\"=\"C:\\\\users\\\\Public\\\\Downloads\"\n";
static const char user_defaults[] =
    "WINE REGISTRY Version 2\n"
    "[Software\\\\Wine\\\\Drivers]\n"
    "\"Audio\"=\"nxaudio\"\n"
    "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Explorer\\\\User Shell Folders]\n"
    "\"AppData\"=\"C:\\\\users\\\\steamuser\\\\AppData\\\\Roaming\"\n"
    "\"Cache\"=\"C:\\\\users\\\\steamuser\\\\AppData\\\\Local\\\\Microsoft\\\\Windows\\\\INetCache\"\n"
    "\"Cookies\"=\"C:\\\\users\\\\steamuser\\\\AppData\\\\Local\\\\Microsoft\\\\Windows\\\\INetCookies\"\n"
    "\"Desktop\"=\"C:\\\\users\\\\steamuser\\\\Desktop\"\n"
    "\"Favorites\"=\"C:\\\\users\\\\steamuser\\\\Favorites\"\n"
    "\"History\"=\"C:\\\\users\\\\steamuser\\\\AppData\\\\Local\\\\Microsoft\\\\Windows\\\\History\"\n"
    "\"Local AppData\"=\"C:\\\\users\\\\steamuser\\\\AppData\\\\Local\"\n"
    "\"My Music\"=\"C:\\\\users\\\\steamuser\\\\Music\"\n"
    "\"My Pictures\"=\"C:\\\\users\\\\steamuser\\\\Pictures\"\n"
    "\"My Video\"=\"C:\\\\users\\\\steamuser\\\\Videos\"\n"
    "\"Personal\"=\"C:\\\\users\\\\steamuser\\\\Documents\"\n"
    "\"Recent\"=\"C:\\\\users\\\\steamuser\\\\Recent\"\n"
    "\"SendTo\"=\"C:\\\\users\\\\steamuser\\\\SendTo\"\n"
    "\"Start Menu\"=\"C:\\\\users\\\\steamuser\\\\Start Menu\"\n"
    "\"Templates\"=\"C:\\\\users\\\\steamuser\\\\Templates\"\n"
    "\"{374DE290-123F-4565-9164-39C4925E467B}\"=\"C:\\\\users\\\\steamuser\\\\Downloads\"\n"
    "\"{4C5C32FF-BB9D-43B0-B5B4-2D72E54EAAA4}\"=\"C:\\\\users\\\\steamuser\\\\Saved Games\"\n"
    "\"{A520A1A4-1780-4FF6-BD18-167343C5AF16}\"=\"C:\\\\users\\\\steamuser\\\\AppData\\\\LocalLow\"\n"
    "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Explorer\\\\Shell Folders]\n"
    "\"AppData\"=\"C:\\\\users\\\\steamuser\\\\AppData\\\\Roaming\"\n"
    "\"Cache\"=\"C:\\\\users\\\\steamuser\\\\AppData\\\\Local\\\\Microsoft\\\\Windows\\\\INetCache\"\n"
    "\"Cookies\"=\"C:\\\\users\\\\steamuser\\\\AppData\\\\Local\\\\Microsoft\\\\Windows\\\\INetCookies\"\n"
    "\"Desktop\"=\"C:\\\\users\\\\steamuser\\\\Desktop\"\n"
    "\"Favorites\"=\"C:\\\\users\\\\steamuser\\\\Favorites\"\n"
    "\"History\"=\"C:\\\\users\\\\steamuser\\\\AppData\\\\Local\\\\Microsoft\\\\Windows\\\\History\"\n"
    "\"Local AppData\"=\"C:\\\\users\\\\steamuser\\\\AppData\\\\Local\"\n"
    "\"My Music\"=\"C:\\\\users\\\\steamuser\\\\Music\"\n"
    "\"My Pictures\"=\"C:\\\\users\\\\steamuser\\\\Pictures\"\n"
    "\"My Video\"=\"C:\\\\users\\\\steamuser\\\\Videos\"\n"
    "\"Personal\"=\"C:\\\\users\\\\steamuser\\\\Documents\"\n"
    "\"Recent\"=\"C:\\\\users\\\\steamuser\\\\Recent\"\n"
    "\"SendTo\"=\"C:\\\\users\\\\steamuser\\\\SendTo\"\n"
    "\"Start Menu\"=\"C:\\\\users\\\\steamuser\\\\Start Menu\"\n"
    "\"Templates\"=\"C:\\\\users\\\\steamuser\\\\Templates\"\n"
    "\"{374DE290-123F-4565-9164-39C4925E467B}\"=\"C:\\\\users\\\\steamuser\\\\Downloads\"\n"
    "\"{4C5C32FF-BB9D-43B0-B5B4-2D72E54EAAA4}\"=\"C:\\\\users\\\\steamuser\\\\Saved Games\"\n"
    "\"{A520A1A4-1780-4FF6-BD18-167343C5AF16}\"=\"C:\\\\users\\\\steamuser\\\\AppData\\\\LocalLow\"\n";

bool registry_mutex_initialize(RegistryMutex *mutex)
{
#ifdef _WIN32
    InitializeSRWLock(mutex);
    return true;
#else
    return pthread_mutex_init(mutex, NULL) == 0;
#endif
}

void registry_mutex_destroy(RegistryMutex *mutex)
{
#ifdef _WIN32
    (void)mutex;
#else
    if (pthread_mutex_destroy(mutex) != 0) {
        abort();
    }
#endif
}

void registry_mutex_lock(RegistryMutex *mutex)
{
#ifdef _WIN32
    AcquireSRWLockExclusive(mutex);
#else
    if (pthread_mutex_lock(mutex) != 0) {
        abort();
    }
#endif
}

void registry_mutex_unlock(RegistryMutex *mutex)
{
#ifdef _WIN32
    ReleaseSRWLockExclusive(mutex);
#else
    if (pthread_mutex_unlock(mutex) != 0) {
        abort();
    }
#endif
}

RuntimeStatus registry_store_retain(RegistryStore *store)
{
    size_t references = atomic_load_explicit(&store->references, memory_order_relaxed);
    do {
        if (references == SIZE_MAX) {
            return RUNTIME_STATUS_LIMIT_REACHED;
        }
    } while (!atomic_compare_exchange_weak_explicit(&store->references, &references, references + 1,
                                                      memory_order_relaxed, memory_order_relaxed));
    return RUNTIME_STATUS_OK;
}

void registry_store_release(RegistryStore *store)
{
    if (!store || atomic_fetch_sub_explicit(&store->references, 1, memory_order_acq_rel) != 1) {
        return;
    }
    if (store->root) {
        registry_free_node(store, store->root);
    }
    free(store->slots);
    free(store->scope);
    free(store->owned_persistence_context);
    registry_mutex_destroy(&store->persistence_mutex);
    registry_mutex_destroy(&store->tree_mutex);
    free(store);
}

static char *copy_text(const char *text)
{
    size_t size = strlen(text) + 1;
    char *copy = malloc(size);
    if (copy) {
        memcpy(copy, text, size);
    }
    return copy;
}

static RuntimeStatus read_base_hive(RegistryStore *store, RegistryNode *base, const char *name)
{
    if (!store->persistence.read) {
        return RUNTIME_STATUS_OK;
    }
    const void *data = NULL;
    size_t size = 0;
    RuntimeStatus status = store->persistence.read(store->persistence_context, store->scope, name, &data, &size);
    if (status == RUNTIME_STATUS_NOT_FOUND) {
        return RUNTIME_STATUS_OK;
    }
    if (status == RUNTIME_STATUS_OK) {
        status = registry_parse_hive(store, base, data, size);
        store->persistence.release(store->persistence_context, data, size);
    }
    return status;
}

static RuntimeStatus make_base_path(RegistryStore *store, const char *path, const char *hive_name,
                                    RegistryNode **node)
{
    RegistryWide wide_path;
    uint16_t *allocation;
    RegistryName name = {path, strlen(path), REGISTRY_UTF8};
    RuntimeStatus status = registry_decode_name(name, REGISTRY_MAX_PATH_UNITS, &wide_path, &allocation);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    status = registry_make_path(store, store->root, wide_path, 0, node);
    free(allocation);
    if (status == RUNTIME_STATUS_OK && hive_name) {
        (*node)->hive_name = copy_text(hive_name);
        if (!(*node)->hive_name) {
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        }
        (*node)->protected_key = true;
        (*node)->next_mount = store->hives;
        store->hives = *node;
    }
    return status;
}

const uint8_t *registry_local_user_sid(size_t *out_size)
{
    static const uint8_t local_user_sid[] = {
        1, 5, 0, 0, 0, 0, 0, 5,
        21, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xe8, 0x03, 0, 0
    };
    if (out_size)
        *out_size = sizeof(local_user_sid);
    return local_user_sid;
}

static RuntimeStatus load_base_hives(RegistryStore *store)
{
    RegistryNode *machine;
    RegistryNode *user;
    RegistryNode *default_user;
    RegistryNode *base_path;
    RuntimeStatus status = make_base_path(store, "Machine", system_hive_name, &machine);
    if (status == RUNTIME_STATUS_OK) {
        status = make_base_path(store, REGISTRY_LOCAL_USER_PATH, user_hive_name, &user);
    }
    if (status == RUNTIME_STATUS_OK) {
        status = make_base_path(store, "User\\.Default", default_user_hive_name, &default_user);
    }
    if (status == RUNTIME_STATUS_OK) {
        status = make_base_path(store, "Machine\\Software\\Classes", NULL, &base_path);
    }
    if (status == RUNTIME_STATUS_OK) {
        status = make_base_path(store, "Machine\\System\\CurrentControlSet", NULL, &base_path);
    }
    if (status == RUNTIME_STATUS_OK) {
        status = make_base_path(store, REGISTRY_LOCAL_USER_PATH "\\Software", NULL, &base_path);
    }
    if (status == RUNTIME_STATUS_OK) {
        status = registry_parse_hive(store, machine, machine_defaults, sizeof(machine_defaults) - 1);
    }
    if (status == RUNTIME_STATUS_OK) {
        status = read_base_hive(store, machine, classes_hive_name);
    }
    if (status == RUNTIME_STATUS_OK) {
        status = read_base_hive(store, machine, system_hive_name);
    }
    if (status == RUNTIME_STATUS_OK) {
        status = registry_parse_hive(store, user, user_defaults, sizeof(user_defaults) - 1);
    }
    if (status == RUNTIME_STATUS_OK) {
        status = read_base_hive(store, user, user_hive_name);
    }
    if (status == RUNTIME_STATUS_OK) {
        status = registry_parse_hive(store, default_user, user_defaults, sizeof(user_defaults) - 1);
    }
    if (status == RUNTIME_STATUS_OK) {
        status = read_base_hive(store, default_user, default_user_hive_name);
    }
    return status;
}

RuntimeStatus registry_store_create(const RegistryStoreOptions *options, RegistryStore **out_store)
{
    if (!out_store) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    *out_store = NULL;
    if (options && options->persistence.read && !options->persistence.release) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RegistryStore *store = calloc(1, sizeof(*store));
    if (!store) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    if (!registry_mutex_initialize(&store->tree_mutex)) {
        free(store);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    if (!registry_mutex_initialize(&store->persistence_mutex)) {
        registry_mutex_destroy(&store->tree_mutex);
        free(store);
        return RUNTIME_STATUS_INTERNAL_ERROR;
    }
    atomic_init(&store->references, 1);
    if (options) {
        store->persistence = options->persistence;
        store->persistence_context = options->persistence_context;
    }
    store->scope = copy_text(options && options->scope ? options->scope : "");
    RuntimeStatus status = RUNTIME_STATUS_OUT_OF_MEMORY;
    if (store->scope) {
        status = registry_allocate_node(store, NULL, (RegistryWide){0}, 0, &store->root);
    }
    if (status == RUNTIME_STATUS_OK) {
        store->root->protected_key = true;
        status = load_base_hives(store);
    }
    if (status != RUNTIME_STATUS_OK) {
        registry_store_release(store);
        return status;
    }
    if (options && options->loaded) {
        options->loaded(options->loaded_context, store);
    }
    *out_store = store;
    return RUNTIME_STATUS_OK;
}

static char lowercase_ascii(char character)
{
    return character >= 'A' && character <= 'Z' ? (char)(character + ('a' - 'A')) : character;
}

static bool same_hive_name(const char *left, const char *right)
{
    while (*left && lowercase_ascii(*left) == lowercase_ascii(*right)) {
        ++left;
        ++right;
    }
    return lowercase_ascii(*left) == lowercase_ascii(*right);
}

static bool valid_hive_name(const char *name)
{
    if (!name || !*name || !strcmp(name, ".") || !strcmp(name, "..")) {
        return false;
    }
    for (const char *cursor = name; *cursor; ++cursor) {
        char character = lowercase_ascii(*cursor);
        if ((character < 'a' || character > 'z') && (character < '0' || character > '9') &&
            character != '_' && character != '-' && character != '.') {
            return false;
        }
    }
    return true;
}

static bool hive_in_use(const RegistryStore *store, const char *name)
{
    if (same_hive_name(name, classes_hive_name) || same_hive_name(name, system_hive_name) ||
        same_hive_name(name, user_hive_name) || same_hive_name(name, default_user_hive_name)) {
        return true;
    }
    for (const RegistryNode *node = store->hives; node; node = node->next_mount) {
        if (same_hive_name(name, node->hive_name)) {
            return true;
        }
    }
    return false;
}

static RuntimeStatus mount_hive(RegistryStore *store, RegistryKey parent, RegistryWide path,
                                const char *name, const void *data, size_t size, RegistryKeyInfo *info)
{
    RegistryPathLocation location;
    RuntimeStatus status = registry_locate_path(store, parent, path, REGISTRY_KEY_OPEN_LINK, &location);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    if (!location.missing.size) {
        return RUNTIME_STATUS_ALREADY_EXISTS;
    }
    if (location.missing_ancestors) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    RegistryNode *backing = registry_backing_hive(location.node);
    if ((location.node->flags & REGISTRY_KEY_VOLATILE) || (backing && !backing->protected_key)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RegistryNode *node;
    status = registry_allocate_node(store, location.node, location.missing, 0, &node);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    node->hive_name = copy_text(name);
    status = node->hive_name ? registry_parse_hive(store, node, data, size) : RUNTIME_STATUS_OUT_OF_MEMORY;
    if (status == RUNTIME_STATUS_OK) {
        status = registry_insert_node(node);
    }
    if (status != RUNTIME_STATUS_OK) {
        registry_free_node(store, node);
        return status;
    }
    node->next_mount = store->hives;
    store->hives = node;
    *info = (RegistryKeyInfo){node->id, node->flags, true};
    return RUNTIME_STATUS_OK;
}

RuntimeStatus registry_load_key(RegistryStore *store, RegistryKey parent, RegistryName name,
                                const char *hive_name, RegistryKeyInfo *info)
{
    if (!store || !info || !valid_hive_name(hive_name)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (!store->persistence.read) {
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
    RegistryWide path;
    uint16_t *allocation;
    RuntimeStatus status = registry_decode_name(name, REGISTRY_MAX_PATH_UNITS, &path, &allocation);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    registry_mutex_lock(&store->persistence_mutex);
    if (hive_in_use(store, hive_name)) {
        status = RUNTIME_STATUS_ALREADY_EXISTS;
    } else {
        const void *data = NULL;
        size_t size = 0;
        status = store->persistence.read(store->persistence_context, store->scope, hive_name, &data, &size);
        if (status == RUNTIME_STATUS_OK) {
            registry_mutex_lock(&store->tree_mutex);
            status = mount_hive(store, parent, path, hive_name, data, size, info);
            registry_mutex_unlock(&store->tree_mutex);
            store->persistence.release(store->persistence_context, data, size);
        }
    }
    registry_mutex_unlock(&store->persistence_mutex);
    free(allocation);
    return status;
}

RuntimeStatus registry_save_hive_locked(RegistryStore *store, RegistryNode *hive)
{
    if (hive->revision == hive->saved_revision) {
        return RUNTIME_STATUS_OK;
    }
    if (!store->persistence.write) {
        return store->persistence.read ? RUNTIME_STATUS_NOT_SUPPORTED : RUNTIME_STATUS_OK;
    }
    size_t size;
    char *data;
    RuntimeStatus status = registry_serialize_hive(hive, &data, &size);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    uint64_t revision = hive->revision;
    registry_mutex_unlock(&store->tree_mutex);
    status = store->persistence.write(store->persistence_context, store->scope, hive->hive_name, data, size);
    free(data);
    registry_mutex_lock(&store->tree_mutex);
    if (status == RUNTIME_STATUS_OK) {
        hive->saved_revision = revision;
    }
    return status;
}

RuntimeStatus registry_flush_key(RegistryStore *store, RegistryKey key)
{
    if (!store) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    registry_mutex_lock(&store->persistence_mutex);
    registry_mutex_lock(&store->tree_mutex);
    RegistryNode *node = registry_get_node(store, key);
    RegistryNode *hive = registry_backing_hive(node);
    RuntimeStatus status = node ? RUNTIME_STATUS_OK : RUNTIME_STATUS_NOT_FOUND;
    if (hive && !(node->flags & REGISTRY_KEY_VOLATILE)) {
        status = registry_save_hive_locked(store, hive);
    }
    registry_mutex_unlock(&store->tree_mutex);
    registry_mutex_unlock(&store->persistence_mutex);
    return status;
}

RuntimeStatus registry_store_flush_all(RegistryStore *store)
{
    registry_mutex_lock(&store->persistence_mutex);
    registry_mutex_lock(&store->tree_mutex);
    RuntimeStatus status = RUNTIME_STATUS_OK;
    for (RegistryNode *hive = store->hives; hive; hive = hive->next_mount) {
        RuntimeStatus saved = registry_save_hive_locked(store, hive);
        if (status == RUNTIME_STATUS_OK)
            status = saved;
    }
    registry_mutex_unlock(&store->tree_mutex);
    registry_mutex_unlock(&store->persistence_mutex);
    return status;
}

RuntimeStatus registry_unload_key(RegistryStore *store, RegistryKey key)
{
    if (!store) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    registry_mutex_lock(&store->persistence_mutex);
    registry_mutex_lock(&store->tree_mutex);
    RegistryNode *node = registry_get_node(store, key);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (node) {
        if (!node->hive_name || node->protected_key) {
            status = RUNTIME_STATUS_INVALID_ARGUMENT;
        } else {
        status = registry_save_hive_locked(store, node);
            if (status == RUNTIME_STATUS_OK && node->revision != node->saved_revision) {
                status = RUNTIME_STATUS_BUSY;
            }
            if (status == RUNTIME_STATUS_OK) {
                RegistryNode **mount = &store->hives;
                while (*mount != node) {
                    mount = &(*mount)->next_mount;
                }
                *mount = node->next_mount;
                registry_remove_node(store, node);
            }
        }
    }
    registry_mutex_unlock(&store->tree_mutex);
    registry_mutex_unlock(&store->persistence_mutex);
    return status;
}
