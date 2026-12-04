if(NOT TARGET carafe_extension_config)
    return()
endif()

add_executable(test_config test_config.c)
target_link_libraries(test_config PRIVATE carafe_extension_config carafe_core)

set(config_test_directory "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
file(MAKE_DIRECTORY "${config_test_directory}")
add_test(NAME carafe_config COMMAND test_config WORKING_DIRECTORY "${config_test_directory}")
