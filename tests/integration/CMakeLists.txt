cmake_minimum_required(VERSION 3.20)
project(carafe_integration_host LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
add_compile_options(
    "$<$<C_COMPILER_ID:GNU,Clang,AppleClang>:-Wall;-Wextra;-Werror>"
    "$<$<C_COMPILER_ID:MSVC>:/W4;/WX>"
)

set(runtime_root "${CMAKE_CURRENT_SOURCE_DIR}/../..")
include("${runtime_root}/cmake/CarafeModule.cmake")
add_subdirectory("${runtime_root}/src/core" runtime-core)
add_subdirectory("${runtime_root}/src/modules/logging" runtime-logging)

add_executable(log_budget_test log_budget_test.c)
target_link_libraries(log_budget_test PRIVATE carafe_core carafe_module_logging)
