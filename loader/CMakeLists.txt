cmake_minimum_required(VERSION 3.20)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(carafe_loader LANGUAGES NONE)
endif()

option(CARAFE_ENABLE_LOADER "Build the Carafe NSP entry loader" OFF)
if(NOT CARAFE_ENABLE_LOADER)
    return()
endif()

set(CARAFE_LOADER_LAYOUT_DIR "${CMAKE_BINARY_DIR}/layout" CACHE PATH "NSP layout output directory")
set(CARAFE_LOADER_TITLE_ID "055d76078fd54000" CACHE STRING "NPDM title ID without the 0x prefix")
set(CARAFE_LOADER_ADDRESS_SPACE "39" CACHE STRING "NPDM address space in bits (39 or 32)")

string(LENGTH "${CARAFE_LOADER_TITLE_ID}" carafe_loader_title_id_length)
if(NOT carafe_loader_title_id_length EQUAL 16 OR NOT CARAFE_LOADER_TITLE_ID MATCHES "^[0-9A-Fa-f]+$")
    message(FATAL_ERROR "CARAFE_LOADER_TITLE_ID must contain 16 hexadecimal digits")
endif()

if(CARAFE_LOADER_ADDRESS_SPACE STREQUAL "39")
    set(carafe_loader_address_space_type 3)
elseif(CARAFE_LOADER_ADDRESS_SPACE STREQUAL "32")
    set(carafe_loader_address_space_type 2)
else()
    message(FATAL_ERROR "CARAFE_LOADER_ADDRESS_SPACE must be 39 or 32")
endif()

set(carafe_loader_libnx "$ENV{DEVKITPRO}/libnx")
if(NOT EXISTS "${carafe_loader_libnx}/switch.specs" OR NOT EXISTS "${carafe_loader_libnx}/lib/libnx.a")
    message(FATAL_ERROR "Set DEVKITPRO to a devkitPro installation with libnx")
endif()

find_program(CARAFE_LOADER_GCC NAMES aarch64-none-elf-gcc
    HINTS "$ENV{DEVKITPRO}/devkitA64/bin" NO_CMAKE_FIND_ROOT_PATH REQUIRED)
find_program(CARAFE_LOADER_ELF2NSO NAMES elf2nso
    HINTS "$ENV{DEVKITPRO}/tools/bin" NO_CMAKE_FIND_ROOT_PATH REQUIRED)
find_program(CARAFE_LOADER_NPDMTOOL NAMES npdmtool
    HINTS "$ENV{DEVKITPRO}/tools/bin" NO_CMAKE_FIND_ROOT_PATH REQUIRED)

set(carafe_loader_sources
    "${CMAKE_CURRENT_SOURCE_DIR}/source/app_exit.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/source/fixed_image.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/source/main.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/source/romfs_reader.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nx-hbloader/source/trampoline.s"
)
set(carafe_loader_headers
    "${CMAKE_CURRENT_SOURCE_DIR}/source/app_exit.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/source/fixed_image.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/source/romfs_reader.h"
)
set(carafe_loader_elf "${CMAKE_CURRENT_BINARY_DIR}/carafe-loader.elf")
set(carafe_loader_json "${CMAKE_CURRENT_BINARY_DIR}/carafe-runtime.json")
set(carafe_loader_exefs "${CARAFE_LOADER_LAYOUT_DIR}/exefs")

configure_file(carafe-loader.json.in "${carafe_loader_json}" @ONLY NEWLINE_STYLE LF)

add_custom_command(
    OUTPUT "${carafe_loader_elf}"
    COMMAND "${CARAFE_LOADER_GCC}"
        -specs=${carafe_loader_libnx}/switch.specs -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE
        -std=c11 -g -O2 -Wall -Wextra -Werror -ffunction-sections -D__SWITCH__ -DVERSION=\"0.1.0\"
        -Dtypeof=__typeof__
        -I${carafe_loader_libnx}/include -Wl,-wrap,exit ${carafe_loader_sources}
        -L${carafe_loader_libnx}/lib -lnx -o "${carafe_loader_elf}"
    DEPENDS ${carafe_loader_sources} ${carafe_loader_headers} "${CARAFE_LOADER_GCC}"
        "${carafe_loader_libnx}/switch.specs" "${carafe_loader_libnx}/lib/libnx.a"
    VERBATIM
)

add_custom_command(
    OUTPUT "${carafe_loader_exefs}/main"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${carafe_loader_exefs}"
    COMMAND "${CARAFE_LOADER_ELF2NSO}" "${carafe_loader_elf}" "${carafe_loader_exefs}/main"
    DEPENDS "${carafe_loader_elf}" "${CARAFE_LOADER_ELF2NSO}"
    VERBATIM
)

add_custom_command(
    OUTPUT "${carafe_loader_exefs}/main.npdm"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${carafe_loader_exefs}"
    COMMAND "${CARAFE_LOADER_NPDMTOOL}" "${carafe_loader_json}" "${carafe_loader_exefs}/main.npdm"
    DEPENDS "${carafe_loader_json}" "${CARAFE_LOADER_NPDMTOOL}"
    VERBATIM
)

add_custom_target(carafe_loader ALL DEPENDS "${carafe_loader_exefs}/main" "${carafe_loader_exefs}/main.npdm")
