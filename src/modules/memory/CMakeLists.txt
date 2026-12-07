carafe_add_module(NAME carafe_module_memory SOURCES
    module.c
    internal/address_space.c
    internal/free_range.c
    internal/low_window.c
    internal/mapping.c
    internal/native_heap.c
    internal/pe_image.c
    internal/section.c
    internal/server.c
)
target_compile_definitions(carafe_module_memory PRIVATE _POSIX_C_SOURCE=200809L _FILE_OFFSET_BITS=64)

if(CARAFE_SWITCH)
    target_sources(carafe_module_memory PRIVATE internal/mapping_descriptor_switch.c internal/platform_switch.c
        internal/switch_backing_heap.c)
    target_link_options(carafe_module_memory INTERFACE
        "LINKER:--wrap=virtmemFindAslr" "LINKER:--wrap=virtmemFindStack" "LINKER:--wrap=virtmemFindCodeMemory")
else()
    find_package(Threads REQUIRED)
    target_sources(carafe_module_memory PRIVATE internal/platform_linux.c)
    target_link_libraries(carafe_module_memory PUBLIC Threads::Threads)
endif()
