carafe_add_module(
    NAME carafe_module_graphics
    SOURCES module.c internal/surface_manager.c internal/vulkan_bridge.c
            internal/display.c internal/compositor_switch.c
            internal/opengl_bridge.c internal/dxvk_config.c internal/backend_switch.c
    DEPENDENCIES carafe_module_memory carafe_module_synchronization carafe_module_logging
)

if(CARAFE_SWITCH)
    target_link_libraries(carafe_module_graphics PUBLIC
        "-Wl,--start-group" EGL GL glapi vulkan mesa_util_c11 blake3 mesa_util
        mesa_util_simd xmlconfig expat zstd z "-Wl,--end-group" stdc++ nx m
    )
else()
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_module_graphics PUBLIC Threads::Threads)
endif()
