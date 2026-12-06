add_executable(test_registry test_registry.c)
target_link_libraries(test_registry PRIVATE carafe_core carafe_module_registry)
set(registry_test_directory "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
file(MAKE_DIRECTORY "${registry_test_directory}/save/switch/wine/registry"
                    "${registry_test_directory}/save/switch/wine/carafe"
                    "${registry_test_directory}/romfs/switch/wine/horizon-dlls"
                    "${registry_test_directory}/romfs/carafe")
add_test(NAME registry COMMAND test_registry WORKING_DIRECTORY "${registry_test_directory}")
set_tests_properties(registry PROPERTIES TIMEOUT 20)
