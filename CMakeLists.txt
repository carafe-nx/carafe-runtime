cmake_minimum_required(VERSION 3.20)
project(carafe_runtime LANGUAGES C)

option(CARAFE_ENABLE_LOADER "Build the NSP loader" OFF)
option(CARAFE_ENABLE_CONFIG "Enable the runtime configuration extension" OFF)
option(CARAFE_ENABLE_OVERLAY "Enable the filesystem overlay extension" OFF)
option(CARAFE_ENABLE_ORCHESTRATOR "Enable the thread placement extension" OFF)
option(CARAFE_ENABLE_DXWRAPPER "Bundle dxwrapper" OFF)
option(CARAFE_ENABLE_MONO "Stage Wine Mono" OFF)
option(CARAFE_ENABLE_WINE_UNIX "Link the pinned Switch Wine Unix frontend" OFF)
option(CARAFE_HOST_TESTS "Build and register native unit tests" OFF)
set(CARAFE_WINE_UNIX_DIR "" CACHE PATH "Directory containing the built Wine Unix archives")
set(CARAFE_EXTERNAL_MODULES_DIR "" CACHE PATH "Directory containing external runtime modules")
set(CARAFE_EXTRA_PATCHES_DIR "" CACHE PATH "Directory containing extra component patches")

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
add_compile_options(
    "$<$<COMPILE_LANG_AND_ID:C,GNU,Clang,AppleClang>:-Wall;-Wextra;-Werror>"
    "$<$<COMPILE_LANG_AND_ID:C,MSVC>:/W4;/WX>"
)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(CarafeModule)
add_subdirectory(src/core)

carafe_discover_modules("${CMAKE_CURRENT_SOURCE_DIR}/src/modules" modules)
carafe_discover_modules("${CMAKE_CURRENT_SOURCE_DIR}/src/extensions" extensions EXTENSIONS)
if(CARAFE_SWITCH AND CARAFE_ENABLE_WINE_UNIX)
    if(NOT CARAFE_WINE_UNIX_DIR OR NOT EXISTS "${CARAFE_WINE_UNIX_DIR}/wine_unix_exports.cmake")
        message(FATAL_ERROR "CARAFE_WINE_UNIX_DIR must contain a built wine_unix_exports.cmake")
    endif()
    include("${CARAFE_WINE_UNIX_DIR}/wine_unix_exports.cmake")
    target_link_libraries(carafe_wine_unix::frontend INTERFACE
        "-Wl,--start-group" freetype harfbuzz png bz2 zstd z stdc++ nx m "-Wl,--end-group"
    )
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/wine_bridge/CMakeLists.txt")
    add_subdirectory(src/wine_bridge)
    if(TARGET carafe_wine_unix::abi)
        target_link_libraries(carafe_wine_bridge PRIVATE carafe_wine_unix::abi)
    endif()
else()
    carafe_discover_modules("${CMAKE_CURRENT_SOURCE_DIR}/src/wine_bridge" wine_bridge)
endif()
if(CARAFE_EXTERNAL_MODULES_DIR)
    if(NOT IS_DIRECTORY "${CARAFE_EXTERNAL_MODULES_DIR}")
        message(FATAL_ERROR "CARAFE_EXTERNAL_MODULES_DIR is not a directory: ${CARAFE_EXTERNAL_MODULES_DIR}")
    endif()
    carafe_discover_modules("${CARAFE_EXTERNAL_MODULES_DIR}" external_modules)
endif()
if(CARAFE_ENABLE_LOADER AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/loader/CMakeLists.txt")
    add_subdirectory(loader)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/main.c")
    add_executable(carafe-runtime src/main.c)
    target_link_libraries(carafe-runtime PRIVATE carafe_core)
    carafe_link_modules(carafe-runtime)
    if(TARGET carafe_wine_bridge)
        target_link_libraries(carafe-runtime PRIVATE carafe_wine_bridge)
        target_compile_definitions(carafe-runtime PRIVATE CARAFE_WINE_BRIDGE_STARTUP=wine_bridge_start)
    endif()

    if(CARAFE_SWITCH)
        target_link_libraries(carafe-runtime PRIVATE nx)
        target_link_options(carafe-runtime PRIVATE "LINKER:-Map,${CMAKE_CURRENT_BINARY_DIR}/carafe-runtime.map")
        if(CARAFE_ENABLE_WINE_UNIX)
            target_link_libraries(carafe-runtime PRIVATE carafe_wine_unix::frontend)
        endif()
        set_target_properties(carafe-runtime PROPERTIES SUFFIX ".elf")
        find_program(ELF2NRO elf2nro HINTS "${DEVKITPRO}/tools/bin" REQUIRED)
        set(runtime_nro "${CMAKE_CURRENT_BINARY_DIR}/carafe-runtime.nro")
        add_custom_command(
            OUTPUT "${runtime_nro}"
            COMMAND "${ELF2NRO}" "$<TARGET_FILE:carafe-runtime>" "${runtime_nro}"
            DEPENDS carafe-runtime
            VERBATIM
        )
        add_custom_target(carafe-runtime-nro ALL DEPENDS "${runtime_nro}")
        install(FILES "${runtime_nro}" DESTINATION layout/romfs/switch/wine)
        install(FILES "$<TARGET_FILE:carafe-runtime>" DESTINATION symbols)
    endif()
endif()

if(CARAFE_HOST_TESTS)
    if(CMAKE_CROSSCOMPILING)
        message(FATAL_ERROR "CARAFE_HOST_TESTS requires a native build")
    endif()
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    enable_testing()
    add_test(
        NAME check_boundaries
        COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-boundaries.py"
            --root "${CMAKE_CURRENT_SOURCE_DIR}"
    )
    add_test(
        NAME check_quality
        COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-quality.py"
            --root "${CMAKE_CURRENT_SOURCE_DIR}"
    )
    add_subdirectory(tests/unit)
endif()
