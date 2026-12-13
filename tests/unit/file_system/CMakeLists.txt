add_executable(test_file_system test_file_system.c test_game_pak.c)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(save_worker_dir "${PROJECT_SOURCE_DIR}/src/modules/file_system/internal")
    set(native_lookup_dir "${PROJECT_SOURCE_DIR}/src/wine_bridge/internal")
    add_library(test_horizon_entry OBJECT test_horizon_entry.c "${save_worker_dir}/horizon_entry.c"
                "${save_worker_dir}/devoptab_chunk_pool.c" "${save_worker_dir}/devoptab_read_cache.c"
                "${save_worker_dir}/devoptab_handle_io.c" "${save_worker_dir}/devoptab_stat_cache.c"
                "${save_worker_dir}/devoptab_device.c" "${save_worker_dir}/sd_write_window.c"
                "${PROJECT_SOURCE_DIR}/src/modules/memory/internal/switch_backing_heap.c"
                "${save_worker_dir}/title_save.c"
                "${native_lookup_dir}/native_file_lookup.c")
    target_include_directories(test_horizon_entry PRIVATE platform ../wine_bridge/platform "${native_lookup_dir}")
    target_compile_definitions(test_horizon_entry PRIVATE __SWITCH__ _POSIX_C_SOURCE=200809L _FILE_OFFSET_BITS=64)
    target_link_libraries(test_horizon_entry PRIVATE carafe_module_file_system carafe_module_logging carafe_module_memory carafe_core)
    target_link_libraries(test_file_system PRIVATE test_horizon_entry)
    set(display_abi_dir "${PROJECT_SOURCE_DIR}/src/wine_bridge/internal/switch_abi")
    target_sources(test_file_system PRIVATE test_save_lifecycle.c "${save_worker_dir}/save_worker.c"
                   "${display_abi_dir}/display_restart_abi.c")
    target_include_directories(test_file_system PRIVATE platform "${save_worker_dir}" "${display_abi_dir}")
    target_compile_definitions(test_file_system PRIVATE CARAFE_TEST_SAVE_LIFECYCLE=1 CARAFE_ENABLE_OVERLAY=1)
    target_link_options(test_file_system PRIVATE
        "LINKER:--wrap=opendir" "LINKER:--wrap=rename" "LINKER:--wrap=memalign" "LINKER:--wrap=file_system_romfs_entry_type"
        "LINKER:--wrap=pthread_join" "LINKER:--wrap=file_system_commit_save_quiesced"
        "LINKER:--wrap=logging_write" "LINKER:--wrap=logging_flush"
        "LINKER:--wrap=logging_suspend" "LINKER:--wrap=logging_resume" "LINKER:--wrap=file_system_set_exit_lock")
endif()
target_compile_definitions(test_file_system PRIVATE _POSIX_C_SOURCE=200809L _FILE_OFFSET_BITS=64)
target_link_libraries(test_file_system PRIVATE carafe_module_file_system carafe_module_async_io
    carafe_module_logging carafe_module_memory carafe_core)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CARAFE_ENABLE_ORCHESTRATOR)
    add_executable(test_lock_wait ../wine_bridge/test_lock_wait.c "${display_abi_dir}/lock_wait_abi.c")
    target_include_directories(test_lock_wait PRIVATE platform "${display_abi_dir}"
        "$<TARGET_PROPERTY:carafe_wine_bridge,INCLUDE_DIRECTORIES>")
    target_compile_definitions(test_lock_wait PRIVATE CARAFE_ENABLE_ORCHESTRATOR=1 _POSIX_C_SOURCE=200809L)
    add_test(NAME carafe_file_system COMMAND sh -ec [["$1" && exec "$2"]] sh
        $<TARGET_FILE:test_file_system> $<TARGET_FILE:test_lock_wait>)
else()
    add_test(NAME carafe_file_system COMMAND test_file_system)
endif()
set_tests_properties(carafe_file_system PROPERTIES TIMEOUT 20)
