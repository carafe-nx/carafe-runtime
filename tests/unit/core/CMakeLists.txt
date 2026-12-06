if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.16)
    project(carafe_core_tests LANGUAGES C)
    enable_testing()
    add_subdirectory(../../../src/core "${CMAKE_CURRENT_BINARY_DIR}/core")
endif()

add_executable(test_core test_core.c)
target_link_libraries(test_core PRIVATE carafe_core)
set_target_properties(test_core PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
target_compile_options(test_core PRIVATE
    $<$<C_COMPILER_ID:GNU,Clang,AppleClang>:-Wall;-Wextra;-Werror>
    $<$<C_COMPILER_ID:MSVC>:/W4;/WX>
)
if(CMAKE_EXECUTABLE_FORMAT STREQUAL "ELF")
    target_compile_definitions(test_core PRIVATE CARAFE_TEST_ELF_DISCOVERY)
    target_compile_options(test_core PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(test_core PRIVATE "LINKER:--gc-sections")
endif()
add_test(NAME carafe_core COMMAND test_core)
set_tests_properties(carafe_core PROPERTIES TIMEOUT 20)
