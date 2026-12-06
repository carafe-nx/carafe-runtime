add_library(carafe_wine_bridge OBJECT
    internal/bridge_lifecycle.c
    internal/device_adapters.c
    internal/direct_bridge.c
    internal/fd_transport.c
    internal/frontend_entry.c
    internal/frontend_settings.c
    internal/hid_devices.c
    internal/hid_preparsed.c
    internal/protocol_codecs.c
    internal/protocol_io.c
    internal/protocol_mapping.c
    internal/protocol_objects.c
    internal/protocol_user.c
    internal/server_transport.c
    internal/static_unix_libs.c
)
if(CARAFE_SWITCH AND CARAFE_ENABLE_WINE_UNIX)
    file(GLOB switch_abi_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/internal/switch_abi/*.c")
    target_sources(carafe_wine_bridge PRIVATE ${switch_abi_sources})
    target_compile_definitions(carafe_wine_bridge PRIVATE CARAFE_SWITCH_WINE_FRONTEND=1)
    if(CARAFE_ENABLE_OVERLAY)
        target_link_options(carafe_wine_bridge INTERFACE "LINKER:--wrap=_read_r")
    endif()
    if(CARAFE_ENABLE_ORCHESTRATOR)
        target_link_options(carafe_wine_bridge INTERFACE "LINKER:--wrap=svcArbitrateLock")
    endif()
    target_include_directories(carafe_wine_bridge SYSTEM PRIVATE "${CARAFE_WINE_UNIX_DIR}/source/dlls/ntdll")
    set_source_files_properties(internal/switch_abi/frontend_abi.c PROPERTIES
        COMPILE_DEFINITIONS "__WINESRC__;WINE_UNIX_LIB;_WIN64;_NTSYSTEM_;_ACRTIMP=;WINBASEAPI="
    )
endif()
target_compile_definitions(carafe_wine_bridge PRIVATE _POSIX_C_SOURCE=200809L)

target_include_directories(carafe_wine_bridge PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/public")
target_link_libraries(carafe_wine_bridge PUBLIC
    carafe_core
    carafe_runtime_sdk
    carafe_module_async_io
    carafe_module_audio
    carafe_module_file_system
    carafe_module_graphics
    carafe_module_logging
    carafe_module_memory
    carafe_module_named_pipes
    carafe_module_networking
    carafe_module_processes
    carafe_module_registry
    carafe_module_synchronization
    carafe_module_translation
    carafe_module_windowing
)

foreach(extension IN ITEMS config overlay orchestrator)
    string(TOUPPER "${extension}" extension_option)
    if(CARAFE_ENABLE_${extension_option})
        target_link_libraries(carafe_wine_bridge PUBLIC carafe_extension_${extension})
        target_compile_definitions(carafe_wine_bridge PUBLIC CARAFE_ENABLE_${extension_option}=1)
    endif()
endforeach()
