add_executable(test_named_pipes test_named_pipes.c)
target_link_libraries(test_named_pipes PRIVATE
    carafe_module_named_pipes
    carafe_module_async_io
    carafe_module_synchronization
    carafe_core
)
add_test(NAME carafe_named_pipes COMMAND test_named_pipes)
set_tests_properties(carafe_named_pipes PROPERTIES TIMEOUT 20)
