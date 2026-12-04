add_executable(test_registry test_registry.c)
target_link_libraries(test_registry PRIVATE carafe_core carafe_module_registry)
add_test(NAME registry COMMAND test_registry)
set_tests_properties(registry PROPERTIES TIMEOUT 20)
