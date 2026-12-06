if(NOT TARGET carafe_extension_config)
    return()
endif()

add_executable(test_config test_config.c)
target_link_libraries(test_config PRIVATE carafe_extension_config carafe_core)
target_compile_definitions(test_config PRIVATE CARAFE_TEST_PACKAGE="${CMAKE_CURRENT_SOURCE_DIR}/package")

set(config_test_directory "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
file(MAKE_DIRECTORY "${config_test_directory}")
file(MAKE_DIRECTORY "${config_test_directory}/legacy/switch/wine/carafe")
file(MAKE_DIRECTORY "${config_test_directory}/legacy/switch/wine/drive_c/Games/Example Game/bin")
add_test(NAME carafe_config COMMAND test_config WORKING_DIRECTORY "${config_test_directory}")
