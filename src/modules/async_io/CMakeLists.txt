carafe_add_module(NAME carafe_module_async_io SOURCES
    module.c
    internal/async_queue.c
    internal/completion_port.c
    internal/poller.c
)

if(NOT CARAFE_SWITCH)
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_module_async_io PUBLIC Threads::Threads)
endif()
