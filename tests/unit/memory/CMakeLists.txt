add_executable(test_memory test_memory.c)
target_link_libraries(test_memory PRIVATE carafe_core carafe_module_memory)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(memory_dir "${PROJECT_SOURCE_DIR}/src/modules/memory")
    add_executable(test_switch_memory test_switch_memory.c
        "${memory_dir}/internal/free_range.c"
        "${memory_dir}/internal/low_window.c"
        "${memory_dir}/internal/native_heap.c"
        "${memory_dir}/internal/switch_backing_heap.c"
        "${memory_dir}/internal/platform_switch.c")
    target_include_directories(test_switch_memory PRIVATE platform "${memory_dir}/internal"
        "${memory_dir}/public")
    target_compile_definitions(test_switch_memory PRIVATE __SWITCH__ _POSIX_C_SOURCE=200809L _FILE_OFFSET_BITS=64)
    target_compile_options(test_switch_memory PRIVATE -ffunction-sections -fdata-sections)
    target_link_libraries(test_switch_memory PRIVATE carafe_core)
    target_link_options(test_switch_memory PRIVATE "LINKER:--gc-sections" "LINKER:--wrap=memalign"
        "LINKER:--wrap=virtmemFindAslr" "LINKER:--wrap=virtmemFindStack" "LINKER:--wrap=virtmemFindCodeMemory")
    add_test(NAME carafe_memory COMMAND "${CMAKE_COMMAND}"
        "-Dnative=$<TARGET_FILE:test_memory>" "-Dswitch_model=$<TARGET_FILE:test_switch_memory>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/run_memory_tests.cmake")
else()
    add_test(NAME carafe_memory COMMAND test_memory)
endif()
