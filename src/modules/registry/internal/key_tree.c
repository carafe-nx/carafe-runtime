#define _POSIX_C_SOURCE 200809L
#include <string.h>
#include <time.h>

#include "registry_internal.h"

static const uint16_t root_prefix[] = {'\\', 'R', 'e', 'g', 'i', 's', 't', 'r', 'y'};
static const uint16_t link_value_name[] = {'S', 'y', 'm', 'b', 'o', 'l', 'i', 'c', 'L', 'i', 'n', 'k', 'V', 'a', 'l', 'u', 'e'};

static void touch_key(RegistryNode *node)
{
    const uint64_t windows_epoch_offset = UINT64_C(116444736000000000);
    const uint64_t ticks_per_second = UINT64_C(10000000);
    const unsigned int nanoseconds_per_tick = 100;
    struct timespec now;
#ifdef _WIN32
    if (timespec_get(&now, TIME_UTC) != TIME_UTC) {
#else
    if (clock_gettime(CLOCK_REALTIME, &now) != 0) {
#endif
        return;
    }
    uint64_t timestamp = windows_epoch_offset + (uint64_t)now.tv_sec * ticks_per_second +
        (uint64_t)now.tv_nsec / nanoseconds_per_tick;
    if (timestamp > node->last_write_time) {
        node->last_write_time = timestamp;
    }
}

static RegistryWide node_name(const RegistryNode *node)
{
    return (RegistryWide){node->name, node->name_size};
}

static RegistryWide value_name(const RegistryValue *value)
{
    return (RegistryWide){value->name, value->name_size};
}

static void skip_separators(RegistryWide *path)
{
    while (path->size && *path->data == '\\') {
        ++path->data;
        --path->size;
    }
}

static RegistryWide take_component(RegistryWide *path)
{
    RegistryWide component = {path->data, 0};
    while (component.size < path->size && path->data[component.size] != '\\') {
        ++component.size;
    }
    path->data += component.size;
    path->size -= component.size;
    skip_separators(path);
    return component;
}

static size_t child_position(const RegistryNode *parent, RegistryWide name)
{
    size_t first = 0;
    size_t end = parent->child_count;
    while (first < end) {
        size_t middle = first + (end - first) / 2;
        if (registry_compare_names(node_name(parent->children[middle]), name) < 0) {
            first = middle + 1;
        } else {
            end = middle;
        }
    }
    return first;
}

static RegistryNode *find_child(const RegistryNode *parent, RegistryWide name)
{
    size_t position = child_position(parent, name);
    RegistryNode *node = position < parent->child_count ? parent->children[position] : NULL;
    return node && registry_compare_names(node_name(node), name) == 0 ? node : NULL;
}

static size_t value_position(const RegistryNode *node, RegistryWide name)
{
    size_t first = 0;
    size_t end = node->value_count;
    while (first < end) {
        size_t middle = first + (end - first) / 2;
        if (registry_compare_names(value_name(node->values[middle]), name) < 0) {
            first = middle + 1;
        } else {
            end = middle;
        }
    }
    return first;
}

static RegistryValue *find_value(const RegistryNode *node, RegistryWide name)
{
    size_t position = value_position(node, name);
    RegistryValue *value = position < node->value_count ? node->values[position] : NULL;
    return value && registry_compare_names(value_name(value), name) == 0 ? value : NULL;
}

static RuntimeStatus reserve_entry(void *entries, size_t count, size_t *capacity, size_t width, void **grown)
{
    if (count < *capacity) {
        *grown = entries;
        return RUNTIME_STATUS_OK;
    }
    size_t limit = SIZE_MAX / width;
    if (*capacity == limit) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    size_t next = *capacity ? *capacity : 1;
    if (next > limit - *capacity) {
        next = limit - *capacity;
    }
    next += *capacity;
    *grown = realloc(entries, next * width);
    if (!*grown) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    *capacity = next;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus grow_slots(RegistryStore *store)
{
    if (store->slot_count < store->slot_capacity) {
        return RUNTIME_STATUS_OK;
    }
    size_t max_capacity = SIZE_MAX / sizeof(*store->slots);
    if (max_capacity > UINT32_MAX) {
        max_capacity = UINT32_MAX;
    }
    if (store->slot_capacity == max_capacity) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    enum { INITIAL_SLOT_CAPACITY = 64 };
    size_t capacity = store->slot_capacity ? store->slot_capacity : INITIAL_SLOT_CAPACITY;
    size_t additional = max_capacity - store->slot_capacity;
    capacity = store->slot_capacity + (capacity < additional ? capacity : additional);
    RegistrySlot *slots = realloc(store->slots, capacity * sizeof(*slots));
    if (!slots) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    store->slots = slots;
    store->slot_capacity = capacity;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus register_node(RegistryStore *store, RegistryNode *node)
{
    if (store->generation == UINT32_MAX) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    uint32_t slot = store->free_slot;
    if (slot) {
        store->free_slot = store->slots[slot - 1].next_free;
    } else {
        RuntimeStatus status = grow_slots(store);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
        slot = ++store->slot_count;
    }
    store->slots[slot - 1].node = node;
    node->id = ((uint64_t)++store->generation << 32) | slot;
    return RUNTIME_STATUS_OK;
}

RegistryNode *registry_get_node(RegistryStore *store, RegistryKey key)
{
    uint32_t slot = (uint32_t)key;
    if (!slot || slot > store->slot_count) {
        return NULL;
    }
    RegistryNode *node = store->slots[slot - 1].node;
    return node && node->id == key ? node : NULL;
}

RuntimeStatus registry_allocate_node(RegistryStore *store, RegistryNode *parent, RegistryWide name,
                                     uint32_t flags, RegistryNode **out_node)
{
    if (name.size > REGISTRY_MAX_KEY_UNITS || (parent && parent->depth >= REGISTRY_MAX_DEPTH)) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    RegistryNode *node = calloc(1, sizeof(*node) + name.size * sizeof(*node->name));
    if (!node) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    RuntimeStatus status = register_node(store, node);
    if (status != RUNTIME_STATUS_OK) {
        free(node);
        return status;
    }
    node->parent = parent;
    node->depth = parent ? parent->depth + 1 : 0;
    node->flags = flags;
    node->name = node->original_name;
    node->name_size = name.size;
    if (name.size) {
        memcpy(node->name, name.data, name.size * sizeof(*node->name));
    }
    *out_node = node;
    return RUNTIME_STATUS_OK;
}

static void free_value(RegistryValue *value)
{
    free(value->data);
    free(value);
}

void registry_free_node(RegistryStore *store, RegistryNode *node)
{
    for (size_t index = 0; index < node->child_count; ++index) {
        registry_free_node(store, node->children[index]);
    }
    for (size_t index = 0; index < node->value_count; ++index) {
        free_value(node->values[index]);
    }
    registry_end_node_notifications(node);
    if (node->name != node->original_name)
        free(node->name);
    free(node->children);
    free(node->values);
    uint32_t slot = (uint32_t)node->id;
    store->slots[slot - 1] = (RegistrySlot){.next_free = store->free_slot};
    store->free_slot = slot;
    free(node->class_name);
    free(node->hive_name);
    free(node);
}

RuntimeStatus registry_insert_node(RegistryNode *node)
{
    RegistryNode *parent = node->parent;
    size_t position = child_position(parent, node_name(node));
    void *grown;
    RuntimeStatus status = reserve_entry(parent->children, parent->child_count, &parent->child_capacity,
                                         sizeof(*parent->children), &grown);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    parent->children = grown;
    memmove(parent->children + position + 1, parent->children + position,
            (parent->child_count - position) * sizeof(*parent->children));
    parent->children[position] = node;
    ++parent->child_count;
    return RUNTIME_STATUS_OK;
}

void registry_remove_node(RegistryStore *store, RegistryNode *node)
{
    RegistryNode *parent = node->parent;
    size_t position = child_position(parent, node_name(node));
    --parent->child_count;
    memmove(parent->children + position, parent->children + position + 1,
            (parent->child_count - position) * sizeof(*parent->children));
    registry_free_node(store, node);
}

static RuntimeStatus create_child(RegistryStore *store, RegistryNode *parent, RegistryWide name, uint32_t flags,
                                   RegistryNode **child)
{
    RuntimeStatus status = registry_allocate_node(store, parent, name, flags, child);
    if (status == RUNTIME_STATUS_OK) {
        status = registry_insert_node(*child);
        if (status != RUNTIME_STATUS_OK) {
            registry_free_node(store, *child);
        }
    }
    return status;
}

RuntimeStatus registry_make_path(RegistryStore *store, RegistryNode *parent, RegistryWide path,
                                 uint32_t leaf_flags, RegistryNode **out_node)
{
    RegistryNode *first_created = NULL;
    RegistryNode *node = parent;
    skip_separators(&path);
    while (path.size) {
        if (node->flags & REGISTRY_KEY_CREATE_LINK) {
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
        RegistryWide component = take_component(&path);
        RegistryNode *child = find_child(node, component);
        if (!child) {
            uint32_t flags = node->flags & REGISTRY_KEY_VOLATILE;
            if (!path.size) {
                flags |= leaf_flags;
            }
            RuntimeStatus status = create_child(store, node, component, flags, &child);
            if (status != RUNTIME_STATUS_OK) {
                if (first_created) {
                    registry_remove_node(store, first_created);
                }
                return status;
            }
            if (!first_created) {
                first_created = child;
            }
        }
        node = child;
    }
    *out_node = node;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus registry_put_value(RegistryNode *node, RegistryWide name, uint32_t type, const void *data, size_t size)
{
    if (name.size > REGISTRY_MAX_VALUE_NAME_UNITS || size > REGISTRY_MAX_HIVE_BYTES) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    size_t position = value_position(node, name);
    RegistryValue *value = position < node->value_count ? node->values[position] : NULL;
    unsigned char *copy = size ? malloc(size) : NULL;
    if (size && !copy) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    if (size) {
        memcpy(copy, data, size);
    }
    if (!value || registry_compare_names(value_name(value), name) != 0) {
        void *grown;
        RuntimeStatus status = reserve_entry(node->values, node->value_count, &node->value_capacity,
                                             sizeof(*node->values), &grown);
        if (status != RUNTIME_STATUS_OK) {
            free(copy);
            return status;
        }
        node->values = grown;
        value = calloc(1, sizeof(*value) + name.size * sizeof(*value->name));
        if (!value) {
            free(copy);
            return RUNTIME_STATUS_OUT_OF_MEMORY;
        }
        value->name_size = name.size;
        if (name.size) {
            memcpy(value->name, name.data, name.size * sizeof(*value->name));
        }
        memmove(node->values + position + 1, node->values + position,
                (node->value_count - position) * sizeof(*node->values));
        node->values[position] = value;
        ++node->value_count;
    }
    free(value->data);
    value->data = copy;
    value->data_size = size;
    value->type = type;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus registry_remove_value(RegistryNode *node, RegistryWide name)
{
    size_t position = value_position(node, name);
    RegistryValue *value = position < node->value_count ? node->values[position] : NULL;
    if (!value || registry_compare_names(value_name(value), name) != 0) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    --node->value_count;
    memmove(node->values + position, node->values + position + 1,
            (node->value_count - position) * sizeof(*node->values));
    free_value(value);
    return RUNTIME_STATUS_OK;
}

RegistryNode *registry_backing_hive(RegistryNode *node)
{
    while (node && !node->hive_name) {
        node = node->parent;
    }
    return node;
}

void registry_mark_changed(RegistryNode *node)
{
    touch_key(node);
    if (node->flags & REGISTRY_KEY_VOLATILE) {
        return;
    }
    RegistryNode *hive = registry_backing_hive(node);
    if (hive) {
        ++hive->revision;
    }
}

static bool take_absolute_prefix(RegistryWide *path)
{
    const size_t prefix_size = sizeof(root_prefix) / sizeof(*root_prefix);
    if (path->size < prefix_size ||
        registry_compare_names((RegistryWide){path->data, prefix_size},
                               (RegistryWide){root_prefix, prefix_size}) != 0 ||
        (path->size > prefix_size && path->data[prefix_size] != '\\')) {
        return false;
    }
    path->data += prefix_size;
    path->size -= prefix_size;
    return true;
}

static RuntimeStatus read_link_target(const void *data, size_t size, RegistryWide *target, uint16_t **allocation)
{
    if (size % sizeof(uint16_t) || size / sizeof(uint16_t) > REGISTRY_MAX_PATH_UNITS || !size) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    uint16_t *wide = malloc(size);
    if (!wide) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    const unsigned char *bytes = data;
    size_t length = size / sizeof(*wide);
    for (size_t index = 0; index < length; ++index) {
        wide[index] = (uint16_t)(bytes[2 * index] | ((uint16_t)bytes[2 * index + 1] << 8));
    }
    if (!wide[length - 1]) {
        --length;
    }
    *target = (RegistryWide){wide, length};
    if (!registry_wide_valid(*target) || !take_absolute_prefix(target)) {
        free(wide);
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    *allocation = wide;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus locate_path(RegistryStore *store, RegistryNode *node, RegistryWide path, uint32_t options,
                                 unsigned *link_count, RegistryPathLocation *location);

static RuntimeStatus follow_link(RegistryStore *store, RegistryNode *node, unsigned *link_count,
                                 RegistryNode **destination)
{
    if (*link_count == REGISTRY_MAX_LINKS) {
        return RUNTIME_STATUS_CYCLE_DETECTED;
    }
    ++*link_count;
    RegistryWide name = {link_value_name, sizeof(link_value_name) / sizeof(*link_value_name)};
    RegistryValue *value = find_value(node, name);
    if (!value || value->type != REGISTRY_REG_LINK) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    RegistryWide target;
    uint16_t *allocation;
    RuntimeStatus status = read_link_target(value->data, value->data_size, &target, &allocation);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    RegistryPathLocation location;
    status = locate_path(store, store->root, target, 0, link_count, &location);
    free(allocation);
    if (status == RUNTIME_STATUS_OK) {
        if (location.missing.size) {
            return RUNTIME_STATUS_NOT_FOUND;
        }
        *destination = location.node;
    }
    return status;
}

static RuntimeStatus locate_path(RegistryStore *store, RegistryNode *node, RegistryWide path, uint32_t options,
                                 unsigned *link_count, RegistryPathLocation *location)
{
    skip_separators(&path);
    for (;;) {
        if ((node->flags & REGISTRY_KEY_CREATE_LINK) && (path.size || !(options & REGISTRY_KEY_OPEN_LINK))) {
            RuntimeStatus status = follow_link(store, node, link_count, &node);
            if (status != RUNTIME_STATUS_OK) {
                return status;
            }
        }
        if (!path.size) {
            *location = (RegistryPathLocation){.node = node};
            return RUNTIME_STATUS_OK;
        }
        RegistryWide remaining_path = path;
        RegistryWide component = take_component(&path);
        if (component.size > REGISTRY_MAX_KEY_UNITS) {
            return RUNTIME_STATUS_LIMIT_REACHED;
        }
        RegistryNode *child = find_child(node, component);
        if (!child) {
            *location = (RegistryPathLocation){node, component, remaining_path, path.size != 0};
            return RUNTIME_STATUS_OK;
        }
        node = child;
    }
}

RuntimeStatus registry_locate_path(RegistryStore *store, RegistryKey parent, RegistryWide path, uint32_t options,
                                   RegistryPathLocation *location)
{
    RegistryNode *node = store->root;
    if (parent == REGISTRY_ABSOLUTE_PATH) {
        if (!take_absolute_prefix(&path)) {
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
    } else {
        if (path.size && *path.data == '\\') {
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
        node = registry_get_node(store, parent);
        if (!node) {
            return RUNTIME_STATUS_NOT_FOUND;
        }
    }
    unsigned link_count = 0;
    return locate_path(store, node, path, options, &link_count, location);
}

static RuntimeStatus resolve_key(RegistryStore *store, RegistryKey parent, RegistryName name, uint32_t options,
                                 bool create, bool device, const void *class_name, size_t class_bytes, RegistryKeyInfo *info)
{
    if (!store || !info || (class_bytes && !class_name) || class_bytes % sizeof(uint16_t)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RegistryWide path;
    uint16_t *allocation;
    RuntimeStatus status = registry_decode_name(name, REGISTRY_MAX_PATH_UNITS, &path, &allocation);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    uint16_t *class_copy = class_bytes ? malloc(class_bytes) : NULL;
    if (class_bytes && !class_copy) {
        free(allocation);
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    registry_mutex_lock(&store->tree_mutex);
    uint32_t lookup_options = options;
    if (options & REGISTRY_KEY_CREATE_LINK || device) {
        lookup_options |= REGISTRY_KEY_OPEN_LINK;
    }
    RegistryPathLocation location;
    status = registry_locate_path(store, parent, path, lookup_options, &location);
    if (status == RUNTIME_STATUS_OK && !location.missing.size) {
        if ((options & REGISTRY_KEY_CREATE_LINK) || (device && !(location.node->flags & REGISTRY_KEY_VOLATILE))) {
            status = RUNTIME_STATUS_ALREADY_EXISTS;
        } else {
            *info = (RegistryKeyInfo){location.node->id, location.node->flags, false};
        }
    } else if (status == RUNTIME_STATUS_OK) {
        if (!create || (!device && location.missing_ancestors)) {
            status = RUNTIME_STATUS_NOT_FOUND;
        } else if ((location.node->flags & REGISTRY_KEY_VOLATILE) && !(options & REGISTRY_KEY_VOLATILE)) {
            status = RUNTIME_STATUS_INVALID_ARGUMENT;
        } else {
            RegistryNode *node;
            RegistryWide suffix = device ? location.remaining_path : location.missing;
            status = registry_make_path(store, location.node, suffix, options & ~REGISTRY_KEY_OPEN_LINK, &node);
            if (status == RUNTIME_STATUS_OK) {
                registry_notify_change(location.node, REGISTRY_CHANGE_NAME);
                touch_key(node);
                if (!(node->flags & REGISTRY_KEY_VOLATILE) || location.missing_ancestors) {
                    registry_mark_changed(location.node);
                } else {
                    touch_key(location.node);
                }
                *info = (RegistryKeyInfo){node->id, node->flags, true};
            }
        }
    }
    if (status == RUNTIME_STATUS_OK && class_copy) {
        RegistryNode *node = registry_get_node(store, info->key);
        memcpy(class_copy, class_name, class_bytes);
        free(node->class_name);
        node->class_name = class_copy;
        node->class_size = class_bytes / sizeof(uint16_t);
        registry_mark_changed(node);
    } else {
        free(class_copy);
    }
    registry_mutex_unlock(&store->tree_mutex);
    free(allocation);
    return status;
}

RuntimeStatus registry_create_key(RegistryStore *store, RegistryKey parent, RegistryName path,
                                  uint32_t options, RegistryKeyInfo *info)
{
    return registry_create_class_key(store, parent, path, options, NULL, 0, info);
}

RuntimeStatus registry_create_class_key(RegistryStore *store, RegistryKey parent, RegistryName path,
                                       uint32_t options, const void *class_name, size_t class_bytes, RegistryKeyInfo *info)
{
    if (options & ~(REGISTRY_KEY_VOLATILE | REGISTRY_KEY_CREATE_LINK | REGISTRY_KEY_OPEN_LINK)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    return resolve_key(store, parent, path, options, true, false, class_name, class_bytes, info);
}

RuntimeStatus registry_open_key(RegistryStore *store, RegistryKey parent, RegistryName path,
                                uint32_t options, RegistryKeyInfo *info)
{
    if (options & ~REGISTRY_KEY_OPEN_LINK) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    return resolve_key(store, parent, path, options, false, false, NULL, 0, info);
}

RuntimeStatus registry_create_device_key(RegistryStore *store, RegistryKey parent, RegistryName path,
                                         RegistryKeyInfo *info)
{
    return resolve_key(store, parent, path, REGISTRY_KEY_VOLATILE, true, true, NULL, 0, info);
}

static RuntimeStatus rename_node(RegistryNode *node, RegistryWide name)
{
    RegistryNode *parent = node->parent;
    if (!parent || node->protected_key || node->hive_name || find_child(parent, name))
        return RUNTIME_STATUS_ALREADY_EXISTS;
    uint16_t *copy = malloc(name.size * sizeof(*copy));
    if (!copy)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    memcpy(copy, name.data, name.size * sizeof(*copy));
    size_t old = child_position(parent, node_name(node));
    --parent->child_count;
    memmove(parent->children + old, parent->children + old + 1,
            (parent->child_count - old) * sizeof(*parent->children));
    size_t position = child_position(parent, name);
    memmove(parent->children + position + 1, parent->children + position,
            (parent->child_count - position) * sizeof(*parent->children));
    parent->children[position] = node;
    ++parent->child_count;
    if (node->name != node->original_name)
        free(node->name);
    node->name = copy;
    node->name_size = name.size;
    registry_mark_changed(node);
    registry_notify_change(node, REGISTRY_CHANGE_NAME);
    return RUNTIME_STATUS_OK;
}

RuntimeStatus registry_rename_key(RegistryStore *store, RegistryKey key, RegistryName name)
{
    RegistryWide wide;
    uint16_t *decoded;
    RuntimeStatus status = registry_decode_name(name, REGISTRY_MAX_KEY_UNITS, &wide, &decoded);
    if (status == RUNTIME_STATUS_LIMIT_REACHED)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (status != RUNTIME_STATUS_OK)
        return status;
    RegistryWide suffix = wide;
    if (!wide.size || take_component(&suffix).size != wide.size) {
        free(decoded);
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    registry_mutex_lock(&store->tree_mutex);
    RegistryNode *node = registry_get_node(store, key);
    status = node ? rename_node(node, wide) : RUNTIME_STATUS_NOT_FOUND;
    registry_mutex_unlock(&store->tree_mutex);
    free(decoded);
    return status;
}

RuntimeStatus registry_delete_key(RegistryStore *store, RegistryKey key)
{
    if (!store) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    registry_mutex_lock(&store->tree_mutex);
    RegistryNode *node = registry_get_node(store, key);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (node) {
        if (node->child_count || node->protected_key || node->hive_name) {
            status = RUNTIME_STATUS_BUSY;
        } else {
            registry_mark_changed(node);
            touch_key(node->parent);
            registry_notify_change(node->parent, REGISTRY_CHANGE_NAME);
            registry_remove_node(store, node);
            status = RUNTIME_STATUS_OK;
        }
    }
    registry_mutex_unlock(&store->tree_mutex);
    return status;
}

RuntimeStatus registry_enum_key(RegistryStore *store, RegistryKey key, size_t index,
                                RegistryNameBuffer *name, RegistryKeyInfo *info)
{
    if (!store || !name || !info) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    registry_mutex_lock(&store->tree_mutex);
    RegistryNode *node = registry_get_node(store, key);
    RegistryNode *child = node && index < node->child_count ? node->children[index] : NULL;
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (child) {
        *info = (RegistryKeyInfo){child->id, child->flags, false};
        status = registry_copy_name(node_name(child), name);
    }
    registry_mutex_unlock(&store->tree_mutex);
    return status;
}

static void copy_information(unsigned char *payload, size_t capacity, size_t offset, const void *data, size_t size)
{
    if (size && offset < capacity) {
        size_t available = capacity - offset;
        memcpy(payload + offset, data, size < available ? size : available);
    }
}

static size_t copy_absolute_name(const RegistryNode *node, unsigned char *payload, size_t capacity)
{
    const uint16_t separator = '\\';
    size_t bytes = sizeof(root_prefix);
    for (const RegistryNode *component = node; component->parent; component = component->parent) {
        bytes += sizeof(separator) + component->name_size * sizeof(uint16_t);
    }
    size_t offset = bytes;
    for (const RegistryNode *component = node; component->parent; component = component->parent) {
        size_t length = component->name_size * sizeof(uint16_t);
        offset -= length;
        copy_information(payload, capacity, offset, component->name, length);
        offset -= sizeof(separator);
        copy_information(payload, capacity, offset, &separator, sizeof(separator));
    }
    copy_information(payload, capacity, 0, root_prefix, sizeof(root_prefix));
    return bytes;
}

static void describe_key_statistics(const RegistryNode *node, RegistryKeyStatistics *statistics)
{
    for (size_t index = 0; index < node->child_count; ++index) {
        const RegistryNode *child = node->children[index];
        size_t name_bytes = child->name_size * sizeof(uint16_t);
        size_t class_bytes = child->class_size * sizeof(uint16_t);
        if (name_bytes > statistics->longest_subkey) {
            statistics->longest_subkey = name_bytes;
        }
        if (class_bytes > statistics->longest_class) {
            statistics->longest_class = class_bytes;
        }
    }
    for (size_t index = 0; index < node->value_count; ++index) {
        const RegistryValue *value = node->values[index];
        size_t name_bytes = value->name_size * sizeof(uint16_t);
        if (name_bytes > statistics->longest_value) {
            statistics->longest_value = name_bytes;
        }
        if (value->data_size > statistics->largest_data) {
            statistics->largest_data = value->data_size;
        }
    }
}

static void pack_key_information(const RegistryNode *node, RegistryInformation information,
                                 RegistryServerReply *output, unsigned char *payload, size_t capacity)
{
    size_t name_bytes = node->name_size * sizeof(uint16_t);
    size_t class_bytes = node->class_size * sizeof(uint16_t);
    output->statistics = (RegistryKeyStatistics){.last_write_time = node->last_write_time,
        .subkeys = node->child_count, .values = node->value_count};
    switch (information) {
    case REGISTRY_KEY_BASIC_INFORMATION:
    case REGISTRY_KEY_NODE_INFORMATION:
        output->name_size = name_bytes;
        output->information_size = name_bytes;
        copy_information(payload, capacity, 0, node->name, name_bytes);
        if (information == REGISTRY_KEY_NODE_INFORMATION) {
            copy_information(payload, capacity, name_bytes, node->class_name, class_bytes);
            output->information_size += class_bytes;
        }
        break;
    case REGISTRY_KEY_NAME_INFORMATION:
        output->name_size = copy_absolute_name(node, payload, capacity);
        output->information_size = output->name_size;
        break;
    case REGISTRY_KEY_FULL_INFORMATION:
        describe_key_statistics(node, &output->statistics);
        output->information_size = class_bytes;
        copy_information(payload, capacity, 0, node->class_name, class_bytes);
        break;
    case REGISTRY_KEY_CACHED_INFORMATION:
        describe_key_statistics(node, &output->statistics);
        output->name_size = name_bytes;
        break;
    default:
        break;
    }
}

RuntimeStatus registry_describe_key(RegistryStore *store, const RegistryServerRequest *input,
                                     RegistryServerReply *output, unsigned char *payload, size_t capacity)
{
    if (input->information < REGISTRY_KEY_BASIC_INFORMATION || input->information > REGISTRY_KEY_CACHED_INFORMATION) {
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
    registry_mutex_lock(&store->tree_mutex);
    const RegistryNode *node = registry_get_node(store, input->key);
    RuntimeStatus status = RUNTIME_STATUS_INVALID_ARGUMENT;
    if (node) {
        status = RUNTIME_STATUS_NOT_FOUND;
        if (input->index == SIZE_MAX || input->index < node->child_count) {
            const RegistryNode *selected = input->index == SIZE_MAX ? node : node->children[input->index];
            pack_key_information(selected, input->information, output, payload, capacity);
            status = RUNTIME_STATUS_OK;
        }
    }
    registry_mutex_unlock(&store->tree_mutex);
    return status;
}

static RuntimeStatus copy_value(const RegistryValue *source, RegistryValueBuffer *destination)
{
    destination->type = source->type;
    destination->size = source->data_size;
    if (destination->capacity < source->data_size) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }
    if (source->data_size) {
        memcpy(destination->data, source->data, source->data_size);
    }
    return RUNTIME_STATUS_OK;
}

static RegistryValue *indexed_value(RegistryNode *node, size_t index)
{
    return node && index < node->value_count ? node->values[index] : NULL;
}

RuntimeStatus registry_enum_value(RegistryStore *store, RegistryKey key, size_t index,
                                  RegistryNameBuffer *name, RegistryValueBuffer *value)
{
    if (!store || !name || !value || (value->capacity && !value->data)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    registry_mutex_lock(&store->tree_mutex);
    RegistryValue *entry = indexed_value(registry_get_node(store, key), index);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (entry) {
        status = registry_copy_name(value_name(entry), name);
        if (status == RUNTIME_STATUS_OK || status == RUNTIME_STATUS_LIMIT_REACHED) {
            RuntimeStatus value_status = copy_value(entry, value);
            if (status == RUNTIME_STATUS_OK) {
                status = value_status;
            }
        }
    }
    registry_mutex_unlock(&store->tree_mutex);
    return status;
}

static RuntimeStatus pack_entry(const RegistryValue *entry, RegistryEncoding encoding,
                                RegistryServerReply *output, unsigned char *payload, size_t capacity)
{
    size_t width = encoding == REGISTRY_UTF16 ? sizeof(uint16_t) : 1;
    RegistryNameBuffer name = {payload, capacity / width, 0, encoding};
    RuntimeStatus status = registry_copy_name(value_name(entry), &name);
    output->name_size = name.size * width;
    output->value_size = entry->data_size;
    output->value_type = entry->type;
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    RegistryValueBuffer value = {payload + output->name_size, capacity - output->name_size, 0, 0};
    return copy_value(entry, &value);
}

static RuntimeStatus pack_value_information(const RegistryValue *entry, RegistryInformation information,
                                            RegistryServerReply *output, unsigned char *payload, size_t capacity)
{
    if (information < REGISTRY_VALUE_BASIC_INFORMATION || information > REGISTRY_VALUE_PARTIAL_INFORMATION) {
        return RUNTIME_STATUS_NOT_SUPPORTED;
    }
    if (information != REGISTRY_VALUE_PARTIAL_INFORMATION) {
        output->name_size = entry->name_size * sizeof(uint16_t);
        copy_information(payload, capacity, 0, entry->name, output->name_size);
    }
    if (information != REGISTRY_VALUE_BASIC_INFORMATION) {
        output->value_size = entry->data_size;
        copy_information(payload, capacity, output->name_size, entry->data, output->value_size);
    }
    output->value_type = entry->type;
    output->information_size = output->name_size + output->value_size;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus registry_pack_value(RegistryStore *store, const RegistryServerRequest *input,
                                  RegistryServerReply *output, unsigned char *payload, size_t capacity)
{
    registry_mutex_lock(&store->tree_mutex);
    RegistryNode *node = registry_get_node(store, input->key);
    RegistryValue *entry = indexed_value(node, input->index);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (input->information != REGISTRY_ENUMERATION) {
        status = !node ? RUNTIME_STATUS_INVALID_ARGUMENT : RUNTIME_STATUS_NOT_FOUND;
        if (entry) {
            status = pack_value_information(entry, input->information, output, payload, capacity);
        }
    } else if (entry) {
        status = pack_entry(entry, (RegistryEncoding)input->options, output, payload, capacity);
    }
    registry_mutex_unlock(&store->tree_mutex);
    return status;
}

static RuntimeStatus set_node_value(RegistryNode *node, RegistryWide name, uint32_t type, const void *data, size_t size)
{
    if (node->flags & REGISTRY_KEY_CREATE_LINK) {
        RegistryWide target_name = {link_value_name, sizeof(link_value_name) / sizeof(*link_value_name)};
        if (type != REGISTRY_REG_LINK || registry_compare_names(name, target_name) != 0) {
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
        RegistryWide target;
        uint16_t *allocation;
        RuntimeStatus status = read_link_target(data, size, &target, &allocation);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
        free(allocation);
    }
    RuntimeStatus status = registry_put_value(node, name, type, data, size);
    if (status == RUNTIME_STATUS_OK) {
        registry_mark_changed(node);
    }
    return status;
}

typedef enum RegistryValueOperation {
    REGISTRY_VALUE_SET,
    REGISTRY_VALUE_QUERY,
    REGISTRY_VALUE_DELETE
} RegistryValueOperation;

static RuntimeStatus access_value(RegistryStore *store, RegistryKey key, RegistryName name,
                                  RegistryValueOperation operation, RegistryValueBuffer *value, const void *source)
{
    if (!store) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RegistryWide wide;
    uint16_t *allocation;
    RuntimeStatus status = registry_decode_name(name, REGISTRY_MAX_VALUE_NAME_UNITS, &wide, &allocation);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }
    registry_mutex_lock(&store->tree_mutex);
    RegistryNode *node = registry_get_node(store, key);
    status = RUNTIME_STATUS_NOT_FOUND;
    if (node) {
        switch (operation) {
        case REGISTRY_VALUE_SET:
            status = set_node_value(node, wide, value->type, source, value->size);
            break;
        case REGISTRY_VALUE_QUERY: {
            RegistryValue *entry = find_value(node, wide);
            if (entry) {
                status = copy_value(entry, value);
            }
            break;
        }
        case REGISTRY_VALUE_DELETE:
            status = registry_remove_value(node, wide);
            if (status == RUNTIME_STATUS_OK) {
                registry_mark_changed(node);
            }
            break;
        }
        if (status == RUNTIME_STATUS_OK && operation != REGISTRY_VALUE_QUERY)
            registry_notify_change(node, REGISTRY_CHANGE_LAST_SET);
    }
    registry_mutex_unlock(&store->tree_mutex);
    free(allocation);
    return status;
}

RuntimeStatus registry_set_value(RegistryStore *store, RegistryKey key, RegistryName name,
                                 uint32_t type, const void *data, size_t size)
{
    if (size && !data) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    RegistryValueBuffer value = {.size = size, .type = type};
    return access_value(store, key, name, REGISTRY_VALUE_SET, &value, data);
}

RuntimeStatus registry_query_value(RegistryStore *store, RegistryKey key, RegistryName name,
                                   RegistryValueBuffer *value)
{
    if (!value || (value->capacity && !value->data)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    return access_value(store, key, name, REGISTRY_VALUE_QUERY, value, NULL);
}

RuntimeStatus registry_delete_value(RegistryStore *store, RegistryKey key, RegistryName name)
{
    return access_value(store, key, name, REGISTRY_VALUE_DELETE, NULL, NULL);
}
