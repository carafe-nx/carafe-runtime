add_executable(test_graphics test_graphics.c)
target_link_libraries(test_graphics PRIVATE
    carafe_core carafe_module_graphics carafe_module_memory
    carafe_module_synchronization carafe_module_logging
)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(graphics_dir "${PROJECT_SOURCE_DIR}/src/modules/graphics")
    add_executable(test_switch_compositor test_switch_compositor.c
        "${graphics_dir}/internal/compositor_switch.c")
    target_compile_definitions(test_switch_compositor PRIVATE __SWITCH__)
    target_include_directories(test_switch_compositor PRIVATE
        platform "${graphics_dir}/internal" "${graphics_dir}/public")
    target_link_libraries(test_switch_compositor PRIVATE carafe_core)
    add_test(NAME carafe_graphics COMMAND "${CMAKE_COMMAND}"
        "-Dnative=$<TARGET_FILE:test_graphics>"
        "-Dswitch_model=$<TARGET_FILE:test_switch_compositor>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/run_graphics_tests.cmake")
else()
    add_test(NAME carafe_graphics COMMAND test_graphics)
endif()
