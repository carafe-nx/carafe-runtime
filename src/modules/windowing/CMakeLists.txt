carafe_add_module(NAME carafe_module_windowing SOURCES
    module.c
    internal/station_desktop.c
    internal/window_tree.c
    internal/window_tree_surfaces.c
    internal/window_tree_hit_test.c
    internal/window_tree_paint.c
    internal/user_session.c
    internal/user_session_classes.c
    internal/user_session_handles.c
    internal/user_session_windows.c
    internal/user_session_input.c
    internal/message_queue.c
    internal/message_queue_timers.c
    internal/message_queue_send.c
    internal/input_hid.c
    internal/pad_profile.c
    internal/display_input.c
    internal/floating_keyboard.c
    internal/clipboard_hooks.c
    internal/window_hooks.c
    internal/server_handlers.c
    DEPENDENCIES carafe_module_synchronization carafe_module_processes carafe_module_memory
)
target_link_libraries(carafe_module_windowing PUBLIC m)
if(NOT CARAFE_SWITCH)
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_module_windowing PUBLIC Threads::Threads)
endif()
