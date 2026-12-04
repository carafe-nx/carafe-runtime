add_executable(test_processes test_processes.c)
target_link_libraries(test_processes PRIVATE
    carafe_core
    carafe_module_processes
    carafe_module_memory
    carafe_module_synchronization
    carafe_module_logging
)
add_test(NAME processes COMMAND test_processes)
set_tests_properties(processes PROPERTIES TIMEOUT 20)
