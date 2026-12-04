add_executable(test_memory test_memory.c)
target_link_libraries(test_memory PRIVATE carafe_core carafe_module_memory)
add_test(NAME carafe_memory COMMAND test_memory)
