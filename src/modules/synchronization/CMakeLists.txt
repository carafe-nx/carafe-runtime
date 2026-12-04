carafe_add_module(NAME carafe_module_synchronization SOURCES
    module.c
    internal/event.c
    internal/mutex.c
    internal/semaphore.c
    internal/timer.c
    internal/futex.c
    internal/keyed_event.c
    internal/objects.c
    internal/wait_engine.c
)
if(NOT CARAFE_SWITCH)
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_module_synchronization PUBLIC Threads::Threads)
    set_property(SOURCE internal/wait_engine.c APPEND PROPERTY COMPILE_OPTIONS
        "$<$<C_COMPILER_ID:GNU,Clang>:-fexceptions>")
endif()
target_compile_definitions(carafe_module_synchronization PRIVATE _GNU_SOURCE)
