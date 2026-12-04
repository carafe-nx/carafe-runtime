#ifndef CARAFE_CORE_RUNTIME_H
#define CARAFE_CORE_RUNTIME_H

#include "hot_path.h"
#include "server_bus.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Creates an inactive runtime. Serialize lifecycle calls and do not call them from hooks. */
RuntimeStatus runtime_create(RuntimeContext **out_context);

/* Borrows the descriptor, its name and dependencies until the runtime is destroyed. */
RuntimeStatus runtime_register_module(RuntimeContext *context, const RuntimeModule *module);

/* Adds linked descriptors. Repeat calls are no-ops. Without an ELF section, use explicit registration. */
RuntimeStatus runtime_discover_modules(RuntimeContext *context);

/* Starts modules in dependency order. A failure rolls back all successfully initialized modules. */
RuntimeStatus runtime_initialize(RuntimeContext *context);

/* Delivers an event for a borrowed process while the runtime is active.
 * Creation uses dependency order and exit uses reverse dependency order.
 */
RuntimeStatus runtime_notify_process_created(RuntimeContext *context, GuestProcess *process);
RuntimeStatus runtime_notify_process_exited(RuntimeContext *context, GuestProcess *process);

/* After dispatch and guest processes are quiescent, closes global handles and shuts down modules.
 * Leaves an inactive runtime that can be initialized again.
 */
RuntimeStatus runtime_shutdown(RuntimeContext *context);

/* Shuts down and frees the runtime. Accepts NULL. */
RuntimeStatus runtime_destroy(RuntimeContext *context);

/* Returns a borrowed bus or direct-call table for the runtime's lifetime. */
ServerBus *runtime_server_bus(RuntimeContext *context);
HotPath *runtime_hot_path(RuntimeContext *context);

#ifdef __cplusplus
}
#endif

#endif
