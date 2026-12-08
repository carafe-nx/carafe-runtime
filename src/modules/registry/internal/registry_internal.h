#ifndef CARAFE_REGISTRY_INTERNAL_H
#define CARAFE_REGISTRY_INTERNAL_H

#include <stdatomic.h>
#include <stdlib.h>

#include "registry.h"

#define REGISTRY_LOCAL_USER_PATH "User\\S-1-5-21-0-0-0-1000"

#ifdef _WIN32
#include <windows.h>
typedef SRWLOCK RegistryMutex;
#define REGISTRY_MUTEX_INITIALIZER SRWLOCK_INIT
#else
#include <pthread.h>
typedef pthread_mutex_t RegistryMutex;
#define REGISTRY_MUTEX_INITIALIZER PTHREAD_MUTEX_INITIALIZER
#endif

enum {
    REGISTRY_MAX_PATH_UNITS = 32767,
    REGISTRY_MAX_KEY_UNITS = 255,
    REGISTRY_MAX_VALUE_NAME_UNITS = 16383,
    REGISTRY_MAX_DEPTH = 256,
    REGISTRY_MAX_HIVE_BYTES = 16 * 1024 * 1024,
    REGISTRY_MAX_LINKS = 32
};

typedef struct RegistryWide {
    const uint16_t *data;
    size_t size;
} RegistryWide;

typedef struct RegistryValue {
    size_t name_size;
    uint32_t type;
    size_t data_size;
    unsigned char *data;
    uint16_t name[];
} RegistryValue;

typedef struct RegistryNode {
    struct RegistryNode *parent;
    struct RegistryNode *next_mount;
    struct RegistryNode **children;
    RegistryValue **values;
    size_t child_count;
    size_t child_capacity;
    size_t value_count;
    size_t value_capacity;
    RegistryKey id;
    uint64_t revision;
    uint64_t saved_revision;
    char *hive_name;
    uint16_t *class_name;
    size_t class_size;
    uint64_t last_write_time;
    size_t name_size;
    unsigned depth;
    uint32_t flags;
    bool protected_key;
    struct RegistryNotification *notifications;
    uint16_t *name;
    uint16_t original_name[];
} RegistryNode;

typedef struct RegistrySlot {
    RegistryNode *node;
    uint32_t next_free;
} RegistrySlot;

typedef struct RegistryPathLocation {
    RegistryNode *node;
    RegistryWide missing;
    RegistryWide remaining_path;
    bool missing_ancestors;
} RegistryPathLocation;

struct RegistryStore {
    RegistryMutex tree_mutex;
    RegistryMutex persistence_mutex;
    atomic_size_t references;
    RegistryNode *root;
    RegistryNode *hives;
    RegistrySlot *slots;
    size_t slot_capacity;
    uint32_t slot_count;
    uint32_t free_slot;
    uint32_t generation;
    char *scope;
    RegistryPersistenceOps persistence;
    void *persistence_context;
    void *owned_persistence_context;
};

bool registry_mutex_initialize(RegistryMutex *mutex);
void registry_mutex_destroy(RegistryMutex *mutex);
void registry_mutex_lock(RegistryMutex *mutex);
void registry_mutex_unlock(RegistryMutex *mutex);
RuntimeStatus registry_store_retain(RegistryStore *store);
RuntimeStatus registry_store_flush_all(RegistryStore *store);
RuntimeStatus registry_save_hive_locked(RegistryStore *store, RegistryNode *hive);

RuntimeStatus registry_decode_name(RegistryName name, size_t limit, RegistryWide *wide, uint16_t **allocation);
bool registry_wide_valid(RegistryWide text);
int registry_compare_names(RegistryWide left, RegistryWide right);
RuntimeStatus registry_copy_name(RegistryWide text, RegistryNameBuffer *output);
RuntimeStatus registry_decode_utf8(const unsigned char **cursor, size_t available, uint32_t *character);
size_t registry_encode_utf16(uint32_t character, uint16_t *destination);
int registry_hex_digit(unsigned char character);

RuntimeStatus registry_allocate_node(RegistryStore *store, RegistryNode *parent, RegistryWide name,
                                     uint32_t flags, RegistryNode **out_node);
RuntimeStatus registry_insert_node(RegistryNode *node);
void registry_free_node(RegistryStore *store, RegistryNode *node);
void registry_remove_node(RegistryStore *store, RegistryNode *node);
RuntimeStatus registry_make_path(RegistryStore *store, RegistryNode *parent, RegistryWide path,
                                 uint32_t leaf_flags, RegistryNode **out_node);
RuntimeStatus registry_put_value(RegistryNode *node, RegistryWide name, uint32_t type, const void *data, size_t size);
RuntimeStatus registry_remove_value(RegistryNode *node, RegistryWide name);
RegistryNode *registry_get_node(RegistryStore *store, RegistryKey key);
RuntimeStatus registry_locate_path(RegistryStore *store, RegistryKey parent, RegistryWide path, uint32_t options,
                                   RegistryPathLocation *location);
RegistryNode *registry_backing_hive(RegistryNode *node);
void registry_mark_changed(RegistryNode *node);

RuntimeStatus registry_parse_hive(RegistryStore *store, RegistryNode *base, const void *data, size_t size);
RuntimeStatus registry_serialize_hive(const RegistryNode *base, char **data, size_t *size);
RuntimeStatus registry_pack_value(RegistryStore *store, const RegistryServerRequest *input,
                                  RegistryServerReply *output, unsigned char *payload, size_t capacity);
RuntimeStatus registry_describe_key(RegistryStore *store, const RegistryServerRequest *input,
                                     RegistryServerReply *output, unsigned char *payload, size_t capacity);
RuntimeStatus registry_create_class_key(RegistryStore *, RegistryKey, RegistryName, uint32_t,
                                        const void *class_name, size_t class_bytes, RegistryKeyInfo *);
RuntimeStatus registry_rename_key(RegistryStore *, RegistryKey, RegistryName);
enum { REGISTRY_CHANGE_NAME = 1, REGISTRY_CHANGE_LAST_SET = 4 };
void registry_notify_change(RegistryNode *, uint32_t filter);
void registry_end_node_notifications(RegistryNode *);
void registry_end_guest_notifications(RegistryStore *, GuestProcess *);
RuntimeStatus registry_register_handlers(ServerBus *bus);
RuntimeStatus registry_acquire_guest(RuntimeContext *context, GuestProcess *process, RegistryStore **out_store);

#endif
