#include "server_bus.h"

#include <stdbool.h>
#include <stdatomic.h>
#include <stdlib.h>

#ifdef _WIN32
#include <windows.h>
typedef SRWLOCK HandleTableMutex;
#else
#include <pthread.h>
typedef pthread_mutex_t HandleTableMutex;
#endif

enum { HANDLE_TABLE_INITIAL_CAPACITY = 16, HANDLE_INDEX_BITS = 32 };

struct ServerObject {
    atomic_size_t reference_count;
    ServerObjectType type;
    const ServerObjectOps *operations;
    void *data;
};

typedef struct HandleEntry {
    ServerObject *object;
    uint32_t generation;
    uint32_t next_free;
} HandleEntry;

struct HandleTable {
    HandleTableMutex mutex;
    HandleEntry *entries;
    size_t capacity;
    uint32_t free_head;
    bool closing;
};

static RuntimeStatus initialize_handle_table(HandleTable *table)
{
    *table = (HandleTable){0};
#ifdef _WIN32
    InitializeSRWLock(&table->mutex);
    return RUNTIME_STATUS_OK;
#else
    return pthread_mutex_init(&table->mutex, NULL) == 0 ?
           RUNTIME_STATUS_OK : RUNTIME_STATUS_INTERNAL_ERROR;
#endif
}

static void lock_handle_table(HandleTableMutex *mutex)
{
#ifdef _WIN32
    AcquireSRWLockExclusive(mutex);
#else
    if (pthread_mutex_lock(mutex) != 0)
        abort();
#endif
}

static void unlock_handle_table(HandleTableMutex *mutex)
{
#ifdef _WIN32
    ReleaseSRWLockExclusive(mutex);
#else
    if (pthread_mutex_unlock(mutex) != 0)
        abort();
#endif
}

static void dispose_handle_table(HandleTable *table);
static bool drain_handle_table(HandleTable *table, bool disposing);

struct ServerBus {
    ServerHandler handlers[SERVER_BUS_MAX_OPCODE + 1];
    HandleTable global_handles;
};

size_t server_object_reference_count(const ServerObject *object)
{
    return object ? atomic_load_explicit(&object->reference_count, memory_order_relaxed) : 0;
}

RuntimeStatus server_bus_create(ServerBus **out_bus)
{
    if (!out_bus) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }

    ServerBus *bus = malloc(sizeof(*bus));
    if (!bus) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }

    server_bus_clear_handlers(bus);
    RuntimeStatus status = initialize_handle_table(&bus->global_handles);
    if (status != RUNTIME_STATUS_OK) {
        free(bus);
        return status;
    }
    *out_bus = bus;
    return RUNTIME_STATUS_OK;
}

void server_bus_destroy(ServerBus *bus)
{
    if (!bus) {
        return;
    }

    if (drain_handle_table(&bus->global_handles, true)) {
        dispose_handle_table(&bus->global_handles);
        free(bus);
    }
}

HandleTable *server_bus_global_handles(ServerBus *bus)
{
    return bus ? &bus->global_handles : NULL;
}

RuntimeStatus server_bus_register_handler(ServerBus *bus, uint32_t opcode, ServerHandler handler)
{
    if (!bus || opcode > SERVER_BUS_MAX_OPCODE || !handler) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    if (bus->handlers[opcode]) {
        return RUNTIME_STATUS_ALREADY_EXISTS;
    }

    bus->handlers[opcode] = handler;
    return RUNTIME_STATUS_OK;
}

void server_bus_clear_handlers(ServerBus *bus)
{
    for (size_t opcode = 0; opcode <= SERVER_BUS_MAX_OPCODE; ++opcode) {
        bus->handlers[opcode] = NULL;
    }
}

RuntimeStatus server_bus_lookup_handler(const ServerBus *bus, uint32_t opcode,
                                        ServerHandler *out_handler)
{
    if (!bus || opcode > SERVER_BUS_MAX_OPCODE || !out_handler) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }

    ServerHandler handler = bus->handlers[opcode];
    if (!handler) {
        return RUNTIME_STATUS_NOT_FOUND;
    }

    *out_handler = handler;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus server_bus_dispatch(const ServerBus *bus, RuntimeContext *context, GuestProcess *process,
                                   const ServerRequest *request, ServerReply *reply)
{
    if (!context || !request || !reply || (request->size && !request->data)
        || (reply->capacity && !reply->data)) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }

    reply->size = 0;
    ServerHandler handler;
    RuntimeStatus status = server_bus_lookup_handler(bus, request->opcode, &handler);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }

    return handler(context, process, request, reply);
}

RuntimeStatus server_object_create(ServerObjectType type, const ServerObjectOps *operations,
                                   void *data, ServerObject **out_object)
{
    if (type == SERVER_OBJECT_TYPE_ANY || !operations || !out_object) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }

    ServerObject *object = malloc(sizeof(*object));
    if (!object) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }

    atomic_init(&object->reference_count, 1);
    object->type = type;
    object->operations = operations;
    object->data = data;
    *out_object = object;
    return RUNTIME_STATUS_OK;
}

void *server_object_data(const ServerObject *object)
{
    return object ? object->data : NULL;
}

ServerObjectType server_object_type(const ServerObject *object)
{
    return object ? object->type : SERVER_OBJECT_TYPE_ANY;
}

RuntimeStatus server_object_retain(ServerObject *object)
{
    if (!object) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }

    size_t reference_count = atomic_load_explicit(&object->reference_count, memory_order_relaxed);
    do {
        if (reference_count == SIZE_MAX) {
            return RUNTIME_STATUS_LIMIT_REACHED;
        }
    } while (!atomic_compare_exchange_weak_explicit(&object->reference_count, &reference_count,
                                                      reference_count + 1, memory_order_relaxed,
                                                      memory_order_relaxed));

    return RUNTIME_STATUS_OK;
}

void server_object_release(ServerObject *object)
{
    if (!object || atomic_fetch_sub_explicit(&object->reference_count, 1, memory_order_acq_rel) != 1) {
        return;
    }

    if (object->operations->destroy) {
        object->operations->destroy(object);
    }
    free(object);
}

RuntimeStatus handle_table_create(HandleTable **out_table)
{
    if (!out_table) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }

    HandleTable *table = malloc(sizeof(*table));
    if (!table) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }

    RuntimeStatus status = initialize_handle_table(table);
    if (status != RUNTIME_STATUS_OK) {
        free(table);
        return status;
    }
    *out_table = table;
    return RUNTIME_STATUS_OK;
}

static ServerObject *detach_handle_entry(HandleTable *table, size_t index)
{
    HandleEntry *entry = &table->entries[index];
    ServerObject *object = entry->object;
    entry->object = NULL;
    if (entry->generation != UINT32_MAX) {
        ++entry->generation;
        entry->next_free = table->free_head;
        table->free_head = (uint32_t)(index + 1);
    }

    return object;
}

static void close_handle_object(ServerObject *object)
{
    if (object->operations->close) {
        object->operations->close(object);
    }
    server_object_release(object);
}

static bool drain_handle_table(HandleTable *table, bool disposing)
{
    lock_handle_table(&table->mutex);
    if (table->closing) {
        unlock_handle_table(&table->mutex);
        return false;
    }

    table->closing = true;
    for (size_t index = 0; index < table->capacity; ++index) {
        if (table->entries[index].object) {
            ServerObject *object = detach_handle_entry(table, index);
            unlock_handle_table(&table->mutex);
            close_handle_object(object);
            lock_handle_table(&table->mutex);
        }
    }
    table->closing = disposing;
    unlock_handle_table(&table->mutex);
    return true;
}

void handle_table_close_all(HandleTable *table)
{
    if (table) {
        drain_handle_table(table, false);
    }
}

static void dispose_handle_table(HandleTable *table)
{
#ifndef _WIN32
    if (pthread_mutex_destroy(&table->mutex) != 0)
        abort();
#endif
    free(table->entries);
}

void handle_table_destroy(HandleTable *table)
{
    if (table && drain_handle_table(table, true)) {
        dispose_handle_table(table);
        free(table);
    }
}

static RuntimeStatus grow_handle_table(HandleTable *table)
{
    const size_t storage_limit = SIZE_MAX / sizeof(*table->entries);
    const size_t capacity_limit = storage_limit < UINT32_MAX ? storage_limit : UINT32_MAX;
    if (table->capacity == capacity_limit) {
        return RUNTIME_STATUS_LIMIT_REACHED;
    }

    size_t growth = table->capacity ? table->capacity : HANDLE_TABLE_INITIAL_CAPACITY;
    if (growth > capacity_limit - table->capacity) {
        growth = capacity_limit - table->capacity;
    }

    size_t capacity = table->capacity + growth;
    HandleEntry *entries = realloc(table->entries, capacity * sizeof(*entries));
    if (!entries) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }

    for (size_t index = capacity; index > table->capacity; --index) {
        entries[index - 1] = (HandleEntry){.generation = 1, .next_free = table->free_head};
        table->free_head = (uint32_t)index;
    }

    table->entries = entries;
    table->capacity = capacity;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus allocate_handle_locked(HandleTable *table, ServerObject *object, ServerHandle *out_handle)
{
    if (table->closing) {
        return RUNTIME_STATUS_BUSY;
    }
    if (!table->free_head) {
        RuntimeStatus status = grow_handle_table(table);
        if (status != RUNTIME_STATUS_OK) {
            return status;
        }
    }

    RuntimeStatus status = server_object_retain(object);
    if (status != RUNTIME_STATUS_OK) {
        return status;
    }

    uint32_t slot = table->free_head;
    HandleEntry *entry = &table->entries[slot - 1];
    table->free_head = entry->next_free;
    entry->object = object;
    *out_handle = (ServerHandle)entry->generation << HANDLE_INDEX_BITS | slot;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus handle_table_allocate(HandleTable *table, ServerObject *object, ServerHandle *out_handle)
{
    if (!table || !object || !out_handle) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }

    lock_handle_table(&table->mutex);
    RuntimeStatus status = allocate_handle_locked(table, object, out_handle);
    unlock_handle_table(&table->mutex);
    return status;
}

static ServerObject *find_handle_object(const HandleTable *table, ServerHandle handle)
{
    uint32_t slot = (uint32_t)handle;
    if (table->closing || !slot || slot > table->capacity) {
        return NULL;
    }

    const HandleEntry *entry = &table->entries[slot - 1];
    return entry->generation == (uint32_t)(handle >> HANDLE_INDEX_BITS) ? entry->object : NULL;
}

RuntimeStatus handle_table_lookup(const HandleTable *table, ServerHandle handle, ServerObjectType expected_type,
                                  ServerObject **out_object)
{
    if (!table || !out_object) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }

    HandleTableMutex *mutex = (HandleTableMutex *)&table->mutex;
    lock_handle_table(mutex);
    ServerObject *object = find_handle_object(table, handle);
    RuntimeStatus status = RUNTIME_STATUS_NOT_FOUND;
    if (object && (expected_type == SERVER_OBJECT_TYPE_ANY || expected_type == object->type)) {
        status = server_object_retain(object);
    }
    if (status == RUNTIME_STATUS_OK) {
        *out_object = object;
    }
    unlock_handle_table(mutex);
    return status;
}

RuntimeStatus handle_table_duplicate(HandleTable *destination, const HandleTable *source,
                                     ServerHandle handle, ServerHandle *out_handle)
{
    if (!destination || !source || !out_handle) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }

    HandleTableMutex *first = &destination->mutex;
    HandleTableMutex *second = (HandleTableMutex *)&source->mutex;
    if ((uintptr_t)first > (uintptr_t)second) {
        HandleTableMutex *previous_first = first;
        first = second;
        second = previous_first;
    }
    lock_handle_table(first);
    if (first != second) {
        lock_handle_table(second);
    }

    ServerObject *object = find_handle_object(source, handle);
    RuntimeStatus status = object ? allocate_handle_locked(destination, object, out_handle) :
                                    RUNTIME_STATUS_NOT_FOUND;
    if (first != second) {
        unlock_handle_table(second);
    }
    unlock_handle_table(first);
    return status;
}

RuntimeStatus handle_table_close(HandleTable *table, ServerHandle handle)
{
    if (!table) {
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    }
    lock_handle_table(&table->mutex);
    if (!find_handle_object(table, handle)) {
        unlock_handle_table(&table->mutex);
        return RUNTIME_STATUS_NOT_FOUND;
    }

    ServerObject *object = detach_handle_entry(table, (uint32_t)handle - 1);
    unlock_handle_table(&table->mutex);
    close_handle_object(object);
    return RUNTIME_STATUS_OK;
}
