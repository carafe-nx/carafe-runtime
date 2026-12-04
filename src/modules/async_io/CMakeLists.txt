carafe_add_module(NAME carafe_module_async_io SOURCES
    module.c
    internal/async_queue.c
    internal/completion_port.c
    internal/poller.c
)

add_library(carafe_completion_waitable STATIC internal/completion_waitable.c)
target_link_libraries(carafe_completion_waitable PRIVATE carafe_runtime_sdk)
target_include_directories(carafe_completion_waitable PRIVATE
    public $<TARGET_PROPERTY:carafe_module_synchronization,INTERFACE_INCLUDE_DIRECTORIES>)
target_link_libraries(carafe_module_async_io PRIVATE carafe_completion_waitable)

if(NOT CARAFE_SWITCH)
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_module_async_io PUBLIC Threads::Threads)
endif()
