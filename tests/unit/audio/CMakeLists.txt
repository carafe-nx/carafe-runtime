add_executable(test_audio test_audio.c)
target_link_libraries(test_audio PRIVATE carafe_module_audio carafe_core)
add_test(NAME carafe_audio COMMAND test_audio)
