#ifndef CARAFE_WINE_PROTOCOL_USER_INTERNAL_H
#define CARAFE_WINE_PROTOCOL_USER_INTERNAL_H

#include "protocol_internal.h"
#include "windowing.h"

#define WIRE_STATUS_INVALID_WINDOW_HANDLE UINT32_C(0xc0010578)

WineBridgeNtStatus wire_user_caret_request(WireFrame *frame, bool set_window);
WineBridgeNtStatus wire_user_change_cursor(WireFrame *frame);
WineBridgeNtStatus wire_user_class_registration(WireFrame *frame, bool create);
WineBridgeNtStatus wire_user_class_value(WireFrame *frame, bool set);
WineBridgeNtStatus wire_user_clipboard_request(WireFrame *frame);
WineBridgeNtStatus wire_user_close_scope(WireFrame *frame, uint32_t cookie, WireHandleKind kind);
WineBridgeNtStatus wire_user_create_window(WireFrame *frame);
WineBridgeNtStatus wire_user_destroy_window(WireFrame *frame);
RuntimeStatus wire_user_export_window(WireFrame *frame, WindowingHandle window, uint32_t *out_cookie);
WineBridgeNtStatus wire_user_get_message(WireFrame *frame);
WineBridgeNtStatus wire_user_get_queue_handle(WireFrame *frame);
WineBridgeNtStatus wire_user_get_rawinput_buffer(WireFrame *frame);
WineBridgeNtStatus wire_user_get_scope(WireFrame *frame, bool desktop);
WineBridgeNtStatus wire_user_get_visible_region(WireFrame *frame);
WineBridgeNtStatus wire_user_get_window_list(WireFrame *frame);
WineBridgeNtStatus wire_user_get_window_rectangles(WireFrame *frame);
WineBridgeNtStatus wire_user_get_window_region(WireFrame *frame);
WineBridgeNtStatus wire_user_get_window_text(WireFrame *frame);
WineBridgeNtStatus wire_user_get_window_tree(WireFrame *frame);
WineBridgeNtStatus wire_user_get_windows_at_point(WireFrame *frame);
WineBridgeNtStatus wire_user_get_windows_offset(WireFrame *frame);
WineBridgeNtStatus wire_user_initialize_window(WireFrame *frame);
WineBridgeNtStatus wire_user_named_scope(WireFrame *frame, bool station, bool create);
RuntimeStatus wire_user_optional_window(WireFrame *frame, uint32_t cookie, WindowingHandle *out_window);
WineBridgeNtStatus wire_user_position_window(WireFrame *frame);
WineBridgeNtStatus wire_user_send_message(WireFrame *frame);
WineBridgeNtStatus wire_user_reply_message(WireFrame *frame);
WineBridgeNtStatus wire_user_get_message_result(WireFrame *frame);
typedef enum WireQueueDeadline {
    WIRE_QUEUE_WAIT_ORIGINAL,
    WIRE_QUEUE_WAIT_TIMER,
    WIRE_QUEUE_WAIT_SEND
} WireQueueDeadline;

uint64_t wire_user_clock_ms(void);
RuntimeStatus wire_user_advance_timers(RuntimeContext *runtime);
RuntimeStatus wire_user_limit_queue_wait(WireFrame *frame, uint64_t *timeout_ns, WireQueueDeadline *deadline);
WineBridgeNtStatus wire_user_queue_status(WireFrame *frame, bool set);
WineBridgeNtStatus wire_user_redraw_window(WireFrame *frame);
WineBridgeNtStatus wire_user_send_hardware_message(WireFrame *frame);
WineBridgeNtStatus wire_user_set_capture_window(WireFrame *frame);
WineBridgeNtStatus wire_user_set_foreground_window(WireFrame *frame);
WineBridgeNtStatus wire_user_set_scope(WireFrame *frame, uint32_t cookie, bool desktop);
WineBridgeNtStatus wire_user_set_window_region(WireFrame *frame);
WineBridgeNtStatus wire_user_set_window_text(WireFrame *frame);
WineBridgeNtStatus wire_user_shared_thread_object(WireFrame *frame, bool input);
WineBridgeNtStatus wire_user_update_rawinput_devices(WireFrame *frame);
WineBridgeNtStatus wire_user_update_region(WireFrame *frame);
WineBridgeNtStatus wire_user_object_info(WireFrame *frame);
WineBridgeNtStatus wire_user_window_layered_info(WireFrame *frame, bool set);
WineBridgeNtStatus wire_user_window_property(WireFrame *frame, WindowingPropertyOperation operation);
WineBridgeNtStatus wire_user_window_search(WireFrame *frame, bool classes);
WineBridgeNtStatus wire_user_window_value(WireFrame *frame, bool set);
WineBridgeNtStatus wire_user_atom_handle(WireFrame *frame, bool remove, bool user);
WineBridgeNtStatus wire_user_atom_name(WireFrame *frame, bool find, bool user);

#endif
