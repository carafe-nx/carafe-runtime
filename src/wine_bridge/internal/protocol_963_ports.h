#ifndef CARAFE_PROTOCOL_963_PORTS_H
#define CARAFE_PROTOCOL_963_PORTS_H

#include "wine_bridge.h"

RuntimeContext *wine_bridge_active_runtime(void);
GuestProcess *wine_bridge_current_process(void);
WineBridgeConnection *wine_bridge_current_connection(void);
RuntimeStatus wine_bridge_bind_current_connection(WineBridgeConnection *connection);
RuntimeStatus wine_bridge_set_bootstrap_descriptor(WineBridgeConnection *connection, int descriptor);
int wine_bridge_take_bootstrap_descriptor(WineBridgeConnection *connection);

RuntimeStatus wine_bridge_attach_thread(uint32_t thread_id, WineBridgeConnection **out_connection);
RuntimeStatus wine_bridge_finish_thread(WineBridgeConnection *connection, uint32_t exit_code);
RuntimeStatus wine_bridge_cancel_thread(uint32_t thread_id, uint32_t exit_code);
RuntimeStatus wine_bridge_protocol_inherit_handles(GuestProcess *parent, GuestProcess *child,
                                                   const uint32_t *cookies, size_t cookie_count);

#endif
