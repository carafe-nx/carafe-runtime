add_executable(test_windowing test_windowing.c)
target_link_libraries(test_windowing PRIVATE carafe_core carafe_module_windowing carafe_module_synchronization
                                             carafe_module_memory)
target_include_directories(test_windowing PRIVATE $<TARGET_PROPERTY:carafe_module_processes,INTERFACE_INCLUDE_DIRECTORIES>)
add_test(NAME windowing COMMAND test_windowing)
set_tests_properties(windowing PROPERTIES TIMEOUT 20)
