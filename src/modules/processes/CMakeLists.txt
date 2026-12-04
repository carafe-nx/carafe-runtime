carafe_add_module(NAME carafe_module_processes SOURCES
    module.c
    internal/process_table.c
    internal/thread_table.c
    internal/handle_inheritance.c
    internal/server_handlers.c
    DEPENDENCIES carafe_module_memory carafe_module_synchronization carafe_module_logging
)

if(NOT CARAFE_SWITCH)
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_module_processes PUBLIC Threads::Threads)
endif()
