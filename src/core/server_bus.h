#ifndef CARAFE_CORE_SERVER_BUS_H
#define CARAFE_CORE_SERVER_BUS_H

#include <stddef.h>
#include <stdint.h>

#include "module.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { SERVER_BUS_MAX_OPCODE = 4095 };

typedef struct ServerRequest {
    uint32_t opcode;
    const void *data;
    size_t size;
} ServerRequest;

typedef struct ServerReply {
    void *data;
    size_t capacity;
    size_t size;
} ServerReply;

/* Reads the borrowed request, writes at most reply->capacity bytes and sets reply->size. */
typedef RuntimeStatus (*ServerHandler)(RuntimeContext *context, GuestProcess *process,
                                       const ServerRequest *request, ServerReply *reply);

typedef struct HandleTable HandleTable;
typedef struct ServerObject ServerObject;
typedef uint64_t ServerHandle;
typedef uint32_t ServerObjectType;

enum { SERVER_HANDLE_INVALID = 0, SERVER_OBJECT_TYPE_ANY = 0 };

typedef struct ServerObjectOps {
    /* Called once per closed handle with a live borrowed object. Calls may overlap across tables. */
    void (*close)(ServerObject *object);
    /* Called once at the last release to free object data. */
    void (*destroy)(ServerObject *object);
} ServerObjectOps;

/* Creates a bus with an empty global handle table. */
RuntimeStatus server_bus_create(ServerBus **out_bus);
void server_bus_destroy(ServerBus *bus);
HandleTable *server_bus_global_handles(ServerBus *bus);

/* Mutate registrations only while dispatch is inactive. */
RuntimeStatus server_bus_register_handler(ServerBus *bus, uint32_t opcode, ServerHandler handler);
void server_bus_clear_handlers(ServerBus *bus);
RuntimeStatus server_bus_lookup_handler(const ServerBus *bus, uint32_t opcode,
                                        ServerHandler *out_handler);

/* Process may be NULL for global operations. Missing opcodes return NOT_FOUND. */
RuntimeStatus server_bus_dispatch(const ServerBus *bus, RuntimeContext *context, GuestProcess *process,
                                   const ServerRequest *request, ServerReply *reply);

/* Creates an object with one owned reference and borrows ops until final release.
 * The caller owns data on failure. The destroy callback owns cleanup on success.
 */
RuntimeStatus server_object_create(ServerObjectType type, const ServerObjectOps *operations,
                                   void *data, ServerObject **out_object);
void *server_object_data(const ServerObject *object);
ServerObjectType server_object_type(const ServerObject *object);
size_t server_object_reference_count(const ServerObject *object);

/* References may be retained and released across threads. Retain needs a live reference. */
RuntimeStatus server_object_retain(ServerObject *object);
void server_object_release(ServerObject *object);

/* Creates a table owned by the caller, normally a guest process. The bus owns its global table.
 * Handle operations may share a table across threads. Destroy requires that the
 * caller has stopped all other users and cannot be called from an object callback.
 * Close callbacks run without the table lock. Close-all rejects new handles while draining.
 */
RuntimeStatus handle_table_create(HandleTable **out_table);
void handle_table_destroy(HandleTable *table);
void handle_table_close_all(HandleTable *table);

/* Each handle owns one reference. Lookup returns a separate owned reference.
 * Handles are scoped to a table. ANY accepts all types. A missing or mismatched handle returns NOT_FOUND.
 */
RuntimeStatus handle_table_allocate(HandleTable *table, ServerObject *object, ServerHandle *out_handle);
RuntimeStatus handle_table_lookup(const HandleTable *table, ServerHandle handle, ServerObjectType expected_type,
                                  ServerObject **out_object);
RuntimeStatus handle_table_duplicate(HandleTable *destination, const HandleTable *source,
                                     ServerHandle handle, ServerHandle *out_handle);
RuntimeStatus handle_table_close(HandleTable *table, ServerHandle handle);

#ifdef __cplusplus
}
#endif

#endif
