add_library(carafe_runtime_sdk INTERFACE)
target_include_directories(carafe_runtime_sdk INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_features(carafe_runtime_sdk INTERFACE c_std_11)

add_library(carafe_core STATIC
    hot_path.c
    runtime.c
    server_bus.c
    status.c
)
target_link_libraries(carafe_core PUBLIC carafe_runtime_sdk)
if(NOT CARAFE_SWITCH)
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_core PUBLIC Threads::Threads)
endif()
set_target_properties(carafe_core PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
target_compile_options(carafe_core PRIVATE
    $<$<C_COMPILER_ID:GNU,Clang,AppleClang>:-Wall;-Wextra;-Werror>
    $<$<C_COMPILER_ID:MSVC>:/W4;/WX>
)

set(carafe_module_linker_script "${CMAKE_CURRENT_SOURCE_DIR}/carafe_modules.ld")
if(CMAKE_SYSTEM_NAME STREQUAL "NintendoSwitch")
    set(carafe_module_linker_specs "${CMAKE_CURRENT_BINARY_DIR}/carafe_modules.specs")
    string(REPLACE " " "\\ " carafe_module_specs_script "${carafe_module_linker_script}")
    configure_file(carafe_modules.specs.in "${carafe_module_linker_specs}" @ONLY)
    target_link_options(carafe_core INTERFACE "-specs=${carafe_module_linker_specs}")
    set_property(TARGET carafe_core APPEND PROPERTY INTERFACE_LINK_DEPENDS
        "${carafe_module_linker_script}" "${carafe_module_linker_specs}"
    )
elseif(NOT CARAFE_SWITCH AND CMAKE_EXECUTABLE_FORMAT STREQUAL "ELF")
    target_link_options(carafe_core INTERFACE "LINKER:-T,${carafe_module_linker_script}")
    set_property(TARGET carafe_core APPEND PROPERTY INTERFACE_LINK_DEPENDS "${carafe_module_linker_script}")
endif()
