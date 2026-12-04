carafe_add_module(NAME carafe_module_named_pipes SOURCES
    module.c
    internal/pipe_namespace.c
    internal/pipe_ring.c
    internal/pipe_overlapped.c
    internal/server_handlers.c
    DEPENDENCIES carafe_module_async_io carafe_module_synchronization
)

if(NOT CARAFE_SWITCH)
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_module_named_pipes PUBLIC Threads::Threads)
endif()
