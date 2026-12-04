carafe_add_module(NAME carafe_module_windowing SOURCES
    module.c
    internal/station_desktop.c
    internal/window_tree.c
    internal/message_queue.c
    internal/input_hid.c
    internal/clipboard_hooks.c
    internal/server_handlers.c
    DEPENDENCIES carafe_module_synchronization carafe_module_processes
)
if(NOT CARAFE_SWITCH)
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_module_windowing PUBLIC Threads::Threads)
endif()
