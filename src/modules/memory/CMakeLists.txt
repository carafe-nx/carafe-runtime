carafe_add_module(NAME carafe_module_memory SOURCES
    module.c
    internal/address_space.c
    internal/free_range.c
    internal/low_window.c
    internal/native_heap.c
    internal/section.c
    internal/server.c
)

if(CARAFE_SWITCH)
    target_sources(carafe_module_memory PRIVATE internal/platform_switch.c)
else()
    find_package(Threads REQUIRED)
    target_sources(carafe_module_memory PRIVATE internal/platform_linux.c)
    target_link_libraries(carafe_module_memory PUBLIC Threads::Threads)
endif()
