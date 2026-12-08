#ifndef CARAFE_REGISTRY_H
#define CARAFE_REGISTRY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "module.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RegistryStore RegistryStore;
typedef uint64_t RegistryKey;
typedef struct ServerObject ServerObject;

enum { REGISTRY_ABSOLUTE_PATH = 0 };

/* Returns the borrowed binary SID of the runtime's local registry user and its byte size. */
const uint8_t *registry_local_user_sid(size_t *out_size);

typedef enum RegistryEncoding {
    REGISTRY_UTF8 = 0,
    REGISTRY_UTF16 = 1
} RegistryEncoding;

/* A borrowed name, measured in encoding units and excluding any terminator. */
typedef struct RegistryName {
    const void *data;
    size_t units;
    RegistryEncoding encoding;
} RegistryName;

/* Copies the original spelling, without a terminator. Size receives required encoding units. */
typedef struct RegistryNameBuffer {
    void *data;
    size_t capacity;
    size_t size;
    RegistryEncoding encoding;
} RegistryNameBuffer;

typedef enum RegistryValueType {
    REGISTRY_REG_NONE = 0,
    REGISTRY_REG_SZ = 1,
    REGISTRY_REG_EXPAND_SZ = 2,
    REGISTRY_REG_BINARY = 3,
    REGISTRY_REG_DWORD = 4,
    REGISTRY_REG_LINK = 6,
    REGISTRY_REG_MULTI_SZ = 7,
    REGISTRY_REG_QWORD = 11
} RegistryValueType;

typedef enum RegistryKeyOption {
    REGISTRY_KEY_VOLATILE = 1,
    REGISTRY_KEY_CREATE_LINK = 2,
    REGISTRY_KEY_OPEN_LINK = 8
} RegistryKeyOption;

typedef struct RegistryKeyInfo {
    RegistryKey key;
    uint32_t flags;
    bool created;
} RegistryKeyInfo;

/* Payload bytes are stored verbatim. Windows strings and integers use little-endian data. */
typedef struct RegistryValueBuffer {
    void *data;
    size_t capacity;
    size_t size;
    uint32_t type;
} RegistryValueBuffer;

/* Read returns borrowed text until release. NOT_FOUND skips an optional base hive.
 * Write must replace the named snapshot atomically. Callbacks must not initiate persistence on this store.
 */
typedef struct RegistryPersistenceOps {
    RuntimeStatus (*read)(void *context, const char *scope, const char *name, const void **data, size_t *size);
    void (*release)(void *context, const void *data, size_t size);
    RuntimeStatus (*write)(void *context, const char *scope, const char *name, const void *data, size_t size);
} RegistryPersistenceOps;

/* Scope is copied and passed to the provider. Give isolated stores distinct scopes when using one provider.
 * The callback borrows the fully loaded store and runs once, before creation returns.
 */
typedef struct RegistryStoreOptions {
    const char *scope;
    RegistryPersistenceOps persistence;
    void *persistence_context;
    void (*loaded)(void *context, RegistryStore *store);
    void *loaded_context;
} RegistryStoreOptions;

/* Creates an owned store and loads classes.reg, system.reg, user.reg and userdef.reg in that order.
 * NULL options select an in-memory store. Release drops ownership without implicit I/O.
 */
RuntimeStatus registry_store_create(const RegistryStoreOptions *options, RegistryStore **out_store);
void registry_store_release(RegistryStore *store);

typedef struct RegistryTitlePaths {
    const char *save_root;
    const char *romfs_root;
} RegistryTitlePaths;

/* Opens the title hives and applies the package before exposing the store.
 * NULL paths select save: and romfs:. Alternate roots must name existing directories.
 * Reads switch/wine/registry from the save root before switch/wine/horizon-dlls
 * from the RomFS root. Recovers from .tmp and copies legacy snapshots to the
 * canonical registry directory without removing the originals.
 * Package and pending changes are flushed before their completion markers are written.
 * On failure no store is returned. Serialize opens for the same title.
 */
RuntimeStatus registry_store_open_title(const RegistryTitlePaths *paths, RegistryStore **out_store);

/* Apply an editor change. A title store persists the change and remembers deletes across package restores.
 * The operations borrow the supplied name and bytes for the call.
 */
RuntimeStatus registry_editor_set_value(RegistryStore *store, RegistryKey key, RegistryName name,
                                        uint32_t type, const void *data, size_t size);
RuntimeStatus registry_editor_delete_value(RegistryStore *store, RegistryKey key, RegistryName name);
RuntimeStatus registry_editor_delete_key(RegistryStore *store, RegistryKey key);

/* Preserve the current HKLM/HKCU and package state before trial edits. An existing snapshot is kept. */
RuntimeStatus registry_trial_snapshot(RegistryStore *store);
/* Restore a trial snapshot and retire it only after persistence succeeds. Missing snapshots are a no-op.
 * Reopen keys below HKLM and HKCU after replacing their contents.
 */
RuntimeStatus registry_trial_rollback(RegistryStore *store);
/* Keep trial changes and retire their snapshot. Missing snapshots are a no-op. */
RuntimeStatus registry_trial_commit(RegistryStore *store);

/* Bind once per process before dispatch. Bind the same store for a shared guest namespace or distinct
 * stores for isolation. A NULL process is an explicit system binding, never a fallback for guests.
 * The runtime retains the store until process exit or runtime shutdown.
 */
RuntimeStatus registry_bind_guest(RuntimeContext *context, GuestProcess *process, RegistryStore *store);

/* From key 0 use an absolute \Registry path. Otherwise use a relative path, or an empty name for the
 * key itself. Create adds only the final component. Keys are store-local IDs invalidated on deletion.
 */
RuntimeStatus registry_create_key(RegistryStore *store, RegistryKey parent, RegistryName path,
                                  uint32_t options, RegistryKeyInfo *info);
RuntimeStatus registry_open_key(RegistryStore *store, RegistryKey parent, RegistryName path,
                                uint32_t options, RegistryKeyInfo *info);

/* Creates missing ancestors of a volatile device key. Only the leaf and descendants of volatile keys
 * become volatile. An existing persistent leaf is left untouched and returns ALREADY_EXISTS.
 */
RuntimeStatus registry_create_device_key(RegistryStore *store, RegistryKey parent, RegistryName path,
                                         RegistryKeyInfo *info);

/* Deletes a leaf. Nonempty and mounted keys cannot be deleted with this operation. */
RuntimeStatus registry_delete_key(RegistryStore *store, RegistryKey key);

/* Indexes are zero-based in case-insensitive name order. NOT_FOUND marks the end.
 * LIMIT_REACHED reports the required buffer size without copying that field.
 */
RuntimeStatus registry_enum_key(RegistryStore *store, RegistryKey key, size_t index,
                                RegistryNameBuffer *name, RegistryKeyInfo *info);
RuntimeStatus registry_enum_value(RegistryStore *store, RegistryKey key, size_t index,
                                  RegistryNameBuffer *name, RegistryValueBuffer *value);

/* An empty value name selects the default value. Set copies names and data.
 * Query returns LIMIT_REACHED and the required size when the output buffer is too small.
 */
RuntimeStatus registry_set_value(RegistryStore *store, RegistryKey key, RegistryName name,
                                 uint32_t type, const void *data, size_t size);
RuntimeStatus registry_query_value(RegistryStore *store, RegistryKey key, RegistryName name,
                                   RegistryValueBuffer *value);
RuntimeStatus registry_delete_value(RegistryStore *store, RegistryKey key, RegistryName name);

/* Loads a relative Wine V2 .reg hive as a new subkey using a logical provider name.
 * Flush saves the key's backing hive. Unload flushes a mounted hive and invalidates its keys.
 * A failed load is not published. Failed or concurrently modified unloads leave the hive mounted.
 */
RuntimeStatus registry_load_key(RegistryStore *store, RegistryKey parent, RegistryName path,
                                const char *hive_name, RegistryKeyInfo *info);
RuntimeStatus registry_flush_key(RegistryStore *store, RegistryKey key);
/* Saves all dirty hives bound to this guest, returning the first persistence error. */
RuntimeStatus registry_flush_all(RuntimeContext *context, GuestProcess *process);
RuntimeStatus registry_unload_key(RegistryStore *store, RegistryKey key);

typedef RuntimeStatus (*RegistryChangeEvent)(ServerObject *, bool signaled);

/* Arms a one-shot event on this key or its subtree. The store retains the event until delivery. */
RuntimeStatus registry_watch_key(RuntimeContext *, GuestProcess *, RegistryKey, uint32_t handle,
                                 ServerObject *event, RegistryChangeEvent change_event, bool subtree, uint32_t filter);
void registry_key_handle_closed(RuntimeContext *, GuestProcess *, RegistryKey, uint32_t handle);

typedef enum RegistryOpcode {
    REGISTRY_OPCODE_CREATE_KEY = 86,
    REGISTRY_OPCODE_OPEN_KEY = 87,
    REGISTRY_OPCODE_DELETE_KEY = 88,
    REGISTRY_OPCODE_ENUM_KEY = 90,
    REGISTRY_OPCODE_SET_VALUE = 91,
    REGISTRY_OPCODE_QUERY_VALUE = 92,
    REGISTRY_OPCODE_ENUM_VALUE = 93,
    REGISTRY_OPCODE_DELETE_VALUE = 94,
    REGISTRY_OPCODE_RENAME_KEY = 99,
    REGISTRY_OPCODE_FLUSH_KEY = 544,
    REGISTRY_OPCODE_LOAD_KEY = 545,
    REGISTRY_OPCODE_UNLOAD_KEY = 546
} RegistryOpcode;

typedef enum RegistryInformation {
    REGISTRY_ENUMERATION,
    REGISTRY_KEY_BASIC_INFORMATION,
    REGISTRY_KEY_NODE_INFORMATION,
    REGISTRY_KEY_FULL_INFORMATION,
    REGISTRY_KEY_NAME_INFORMATION,
    REGISTRY_KEY_CACHED_INFORMATION,
    REGISTRY_VALUE_BASIC_INFORMATION,
    REGISTRY_VALUE_FULL_INFORMATION,
    REGISTRY_VALUE_PARTIAL_INFORMATION
} RegistryInformation;

typedef struct RegistryKeyStatistics {
    uint64_t last_write_time;
    size_t subkeys;
    size_t longest_subkey;
    size_t longest_class;
    size_t values;
    size_t longest_value;
    size_t largest_data;
} RegistryKeyStatistics;

/* In-process ServerBus request. key is a parent for create/open/load and the target otherwise.
 * name is a path for create/open/load and a value name for set/query/delete-value.
 * options supplies key options or enumeration output encoding. Data is borrowed until dispatch returns.
 * Information queries use UTF-16. SIZE_MAX selects the target key itself instead of a subkey.
 */
typedef struct RegistryServerRequest {
    RegistryKey key;
    RegistryName name;
    const void *data;
    size_t data_size;
    const char *hive_name;
    size_t index;
    uint32_t options;
    uint32_t type;
    RegistryInformation information;
} RegistryServerRequest;

/* Create/open/load return this header. Enumeration appends name bytes, then value bytes for enum-value.
 * Query-value appends value bytes only. name_size and value_size count bytes, without a name terminator.
 * LIMIT_REACHED returns the header with required sizes if the reply can hold it.
 * Information queries return the bounded payload prefix, the full information_size and key statistics.
 */
typedef struct RegistryServerReply {
    RegistryKeyInfo key;
    size_t name_size;
    size_t value_size;
    uint32_t value_type;
    size_t information_size;
    RegistryKeyStatistics statistics;
} RegistryServerReply;

extern const RuntimeModule registry_module;

#ifdef __cplusplus
}
#endif

#endif
