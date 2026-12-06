cmake_minimum_required(VERSION 3.20)
project(carafe_wine_unix LANGUAGES C)

if(NOT CMAKE_CROSSCOMPILING OR NOT CMAKE_C_COMPILER MATCHES "/aarch64-none-elf-gcc$")
    message(FATAL_ERROR "Wine Unix archives require the pinned Switch devkitA64 toolchain")
endif()

set(wine_ntdll "${WINE_SOURCE_DIR}/dlls/ntdll")
set(wine_win32u "${WINE_SOURCE_DIR}/dlls/win32u")
set(wine_horizon "${WINE_SOURCE_DIR}/horizon-wine")

function(add_wine_unix_archive target)
    add_library(${target} STATIC ${ARGN})
    set_target_properties(${target} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS ON)
    target_compile_definitions(${target} PRIVATE
        __WINESRC__ WINE_UNIX_LIB _WIN64 _NTSYSTEM_ _ACRTIMP= WINBASEAPI=
        WINE_NO_TRACE_MSGS WINE_NO_DEBUG_MSGS
        wine_nx_runtime_child_checkpoint=carafe_runtime_child_checkpoint
        wine_nx_runtime_child_exception_dispatcher=carafe_runtime_child_exception_dispatcher
        wine_nx_runtime_exit_guest_child=carafe_runtime_exit_guest_child
        wine_nx_runtime_exit_guest_thread=carafe_runtime_exit_guest_thread
        wine_nx_runtime_image_info=carafe_runtime_image_info
        wine_nx_runtime_image_machine=carafe_runtime_image_machine
        wine_nx_runtime_spawn_guest_child=carafe_runtime_spawn_guest_child
        wine_nx_runtime_trace=carafe_runtime_trace
        wine_nx_runtime_worker_entry_points=carafe_runtime_worker_entry_points
    )
    target_compile_options(${target} PRIVATE -Werror=implicit-function-declaration)
    target_include_directories(${target} PRIVATE
        "${wine_horizon}/syntax"
        "${WINE_SOURCE_DIR}/include"
        "${wine_ntdll}"
        "${wine_ntdll}/unix"
        "${wine_horizon}/switch-shims"
        "${WINE_GENERATED_INCLUDE_DIR}"
    )
endfunction()

set(ntdll_sources
    unix/alpc.c unix/cdrom.c unix/debug.c unix/env.c unix/file.c unix/loader.c
    unix/loadorder.c unix/process.c unix/registry.c unix/security.c unix/serial.c
    unix/server.c unix/signal_arm64.c unix/socket.c unix/sync.c unix/syscall.c
    unix/system.c unix/tape.c unix/thread.c unix/virtual.c
    loader.c
)
list(TRANSFORM ntdll_sources PREPEND "${wine_ntdll}/")
set(pe_loader "${wine_ntdll}/loader.c")
set_source_files_properties("${pe_loader}" PROPERTIES
    COMPILE_DEFINITIONS "WINE_NX_PE_LOADER;HORIZON_NO_LIBNX_EXCEPTION_HANDLER"
    COMPILE_OPTIONS "-UWINE_UNIX_LIB;-fshort-wchar;-include;${wine_horizon}/source/ntdll_loader_compat.h"
)
add_wine_unix_archive(carafe_wine_ntdll_unix ${ntdll_sources} "${wine_horizon}/source/ntdll_pe_compat.c")
target_compile_definitions(carafe_wine_ntdll_unix PRIVATE CARAFE_WINE_RUNTIME WINE_NX_FEX WINE_NX_MESA_SWITCH)

set(win32u_sources
    bitblt.c bitmap.c brush.c class.c clipboard.c clipping.c cursoricon.c d3dkmt_switch.c
    dc.c dce.c defwnd.c dib.c driver.c emfdrv.c font.c freetype.c gdiobj.c hook.c imm.c
    input.c mapping.c menu.c message.c opengl.c opentype.c painting.c palette.c path.c pen.c
    printdrv.c rawinput.c region.c scroll.c spy.c syscall.c sysparams.c systray.c
    vertical.c vulkan.c window.c winstation.c winnx_drv.c winnx_opengl.c winnx_vulkan.c
    dibdrv/bitblt.c dibdrv/dc.c dibdrv/graphics.c dibdrv/objects.c dibdrv/primitives.c
)
list(TRANSFORM win32u_sources PREPEND "${wine_win32u}/")
add_wine_unix_archive(carafe_wine_win32u ${win32u_sources})
target_compile_definitions(carafe_wine_win32u PRIVATE
    WINE_NX_MESA_SWITCH HAVE_FT2BUILD_H=1 SONAME_LIBFREETYPE="libfreetype.a" SONAME_LIBEGL="libEGL.a"
)
target_include_directories(carafe_wine_win32u PRIVATE
    "${wine_win32u}" "$ENV{DEVKITPRO}/portlibs/switch/include/freetype2"
)

set(wine_opengl32 "${WINE_SOURCE_DIR}/dlls/opengl32")
set(wine_vulkan "${WINE_SOURCE_DIR}/dlls/winevulkan")
set(opengl_sources
    "${wine_opengl32}/unix_thunks.c" "${wine_opengl32}/unix_wgl.c" "${wine_horizon}/source/opengl32_unix.c"
)
set(vulkan_sources
    "${wine_vulkan}/vulkan.c" "${wine_vulkan}/vulkan_thunks.c" "${wine_horizon}/source/winevulkan_unix.c"
)
set_source_files_properties(${opengl_sources} PROPERTIES COMPILE_DEFINITIONS
    "_OPENGL32_;__wine_unix_call_funcs=wine_nx_opengl32_unix_funcs;__wine_unix_call_wow64_funcs=wine_nx_opengl32_wow64_unix_funcs"
)
set_source_files_properties(${vulkan_sources} PROPERTIES COMPILE_DEFINITIONS
    "__wine_unix_call_funcs=wine_nx_winevulkan_unix_funcs;__wine_unix_call_wow64_funcs=wine_nx_winevulkan_wow64_unix_funcs"
)
add_wine_unix_archive(carafe_wine_gpu_unix ${opengl_sources} ${vulkan_sources})
target_include_directories(carafe_wine_gpu_unix PRIVATE "${wine_win32u}" "${wine_opengl32}" "${wine_vulkan}")

add_wine_unix_archive(carafe_wine_crypt32_unix "${wine_horizon}/source/ws2_32_unix_stub.c")
target_compile_definitions(carafe_wine_crypt32_unix PRIVATE CARAFE_CRYPT32_UNIX_ONLY)
