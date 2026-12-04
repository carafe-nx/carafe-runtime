add_executable(test_graphics test_graphics.c)
target_link_libraries(test_graphics PRIVATE
    carafe_core carafe_module_graphics carafe_module_memory
    carafe_module_synchronization carafe_module_logging
)
add_test(NAME carafe_graphics COMMAND test_graphics)
