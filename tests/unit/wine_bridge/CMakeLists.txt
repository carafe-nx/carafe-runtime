add_executable(test_wine_bridge test_wine_bridge.c)
carafe_link_modules(test_wine_bridge)
target_link_libraries(test_wine_bridge PRIVATE carafe_wine_bridge)
target_include_directories(test_wine_bridge PRIVATE "${PROJECT_SOURCE_DIR}/src/wine_bridge/internal")
target_compile_definitions(test_wine_bridge PRIVATE _POSIX_C_SOURCE=200809L)
set(CARAFE_TEST_WINE_INCLUDE_DIRS "" CACHE STRING "Pinned Wine include directories for host ABI tests")
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND CARAFE_TEST_WINE_INCLUDE_DIRS)
    set(audio_abi_dir "${PROJECT_SOURCE_DIR}/src/wine_bridge/internal/switch_abi")
    target_sources(test_wine_bridge PRIVATE test_audio_abi.c
        "${audio_abi_dir}/unix_calls_audio_abi.c"
        "${audio_abi_dir}/unix_calls_audio_stream_abi.c"
        "${audio_abi_dir}/unix_calls_midi_abi.c")
    set_source_files_properties("${audio_abi_dir}/unix_calls_audio_abi.c" PROPERTIES COMPILE_DEFINITIONS
        "wine_nx_audio_unix_funcs=test_audio_unix_funcs;wine_nx_audio_wow64_unix_funcs=test_audio_wow64_unix_funcs;wine_nx_audio_unix_count=test_audio_unix_count;wine_nx_audio_wow64_unix_count=test_audio_wow64_unix_count")
    target_include_directories(test_wine_bridge PRIVATE "${audio_abi_dir}")
    target_include_directories(test_wine_bridge SYSTEM PRIVATE ${CARAFE_TEST_WINE_INCLUDE_DIRS})
    target_compile_definitions(test_wine_bridge PRIVATE CARAFE_TEST_AUDIO_ABI)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CARAFE_ENABLE_CONFIG AND CARAFE_ENABLE_OVERLAY)
    set(settings_abi "${PROJECT_SOURCE_DIR}/src/wine_bridge/internal/switch_abi/display_settings_abi.c")
    set(config_storage "${PROJECT_SOURCE_DIR}/src/extensions/config/internal/config_storage.c")
    set(title_save "${PROJECT_SOURCE_DIR}/src/modules/file_system/internal/title_save.c")
    target_sources(test_wine_bridge PRIVATE test_settings_save.c "${settings_abi}" "${config_storage}" "${title_save}")
    target_include_directories(test_wine_bridge PRIVATE platform ../file_system/platform
        "${PROJECT_SOURCE_DIR}/src/modules/file_system/internal")
    set_source_files_properties("${settings_abi}" "${config_storage}" PROPERTIES
        COMPILE_DEFINITIONS "__SWITCH__;config_save=test_switch_config_save;config_is_switch_save_path=test_switch_config_is_save_path")
    set_source_files_properties("${title_save}" PROPERTIES COMPILE_DEFINITIONS "__SWITCH__")
    set_property(SOURCE "${settings_abi}" APPEND PROPERTY COMPILE_DEFINITIONS memcpy=test_settings_memcpy)
    target_compile_definitions(test_wine_bridge PRIVATE CARAFE_TEST_SETTINGS_SAVE)
    target_link_options(test_wine_bridge PRIVATE "LINKER:--wrap=rename" "LINKER:--wrap=overlay_settings_menu_render")
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(thread_creation_dir "${PROJECT_SOURCE_DIR}/src/wine_bridge/internal/switch_abi")
    add_executable(test_thread_creation test_thread_creation.c "${thread_creation_dir}/thread_creation_abi.c")
    target_compile_definitions(test_thread_creation PRIVATE __SWITCH__ _POSIX_C_SOURCE=200809L)
    target_include_directories(test_thread_creation PRIVATE "${thread_creation_dir}" ../memory/platform
        thread_creation_platform thread_creation_platform/wine/include
        "${PROJECT_SOURCE_DIR}/src/modules/memory/public")
    target_link_libraries(test_thread_creation PRIVATE carafe_core)
    target_link_options(test_thread_creation PRIVATE "LINKER:--wrap=svcCreateThread" "LINKER:--wrap=pthread_create")
    add_executable(test_guest_exit test_guest_exit.c "${thread_creation_dir}/exit_abi.c"
        "${thread_creation_dir}/transport_abi.c" "${PROJECT_SOURCE_DIR}/src/wine_bridge/internal/display_recovery.c")
    target_include_directories(test_guest_exit PRIVATE ../file_system/platform "${thread_creation_dir}"
        "${PROJECT_SOURCE_DIR}/src/wine_bridge/internal" "$<TARGET_PROPERTY:carafe_wine_bridge,INCLUDE_DIRECTORIES>")
    target_link_libraries(test_guest_exit PRIVATE carafe_core)
    target_compile_definitions(test_guest_exit PRIVATE CARAFE_ENABLE_OVERLAY=1 _POSIX_C_SOURCE=200809L)
    add_test(NAME wine_bridge COMMAND sh -ec [["$1" && "$2" && exec "$3"]] sh
        $<TARGET_FILE:test_wine_bridge> $<TARGET_FILE:test_thread_creation> $<TARGET_FILE:test_guest_exit>)
else()
    add_test(NAME wine_bridge COMMAND test_wine_bridge)
endif()
set_tests_properties(wine_bridge PROPERTIES TIMEOUT 20)
if(CARAFE_ENABLE_CONFIG AND CARAFE_ENABLE_OVERLAY)
    set(display_abi_dir "${PROJECT_SOURCE_DIR}/src/wine_bridge/internal/switch_abi")
    target_sources(test_wine_bridge PRIVATE test_display_recovery.c "${display_abi_dir}/display_recovery_abi.c")
    target_include_directories(test_wine_bridge PRIVATE platform "${display_abi_dir}")
endif()
