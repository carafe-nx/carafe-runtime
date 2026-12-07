add_library(carafe_wine_bridge OBJECT
    internal/address_wait_exit.c
    internal/audio_endpoint.c
    internal/bridge_lifecycle.c
    internal/device_adapters.c
    internal/direct_bridge.c
    internal/fd_transport.c
    internal/frontend_entry.c
    internal/frontend_settings.c
    internal/display_recovery.c
    internal/hid_devices.c
    internal/hid_preparsed.c
    internal/native_file_lookup.c
    internal/protocol_async_delivery.c
    internal/protocol_codecs.c
    internal/protocol_directory_entries.c
    internal/protocol_io.c
    internal/protocol_io_async.c
    internal/protocol_io_completion.c
    internal/protocol_io_file.c
    internal/protocol_io_network.c
    internal/protocol_io_pipe.c
    internal/protocol_mapping.c
    internal/protocol_object_directory.c
    internal/protocol_objects.c
    internal/protocol_objects_handles.c
    internal/protocol_objects_process.c
    internal/protocol_objects_registry.c
    internal/protocol_objects_security.c
    internal/protocol_objects_select.c
    internal/protocol_objects_waitables.c
    internal/protocol_payload.c
    internal/protocol_user.c
    internal/protocol_user_messages.c
    internal/protocol_user_regions.c
    internal/protocol_user_scopes.c
    internal/protocol_user_windows.c
    internal/protocol_wire_handles.c
    internal/server_transport.c
    internal/settings_chord.c
    internal/static_unix_libs.c
)
if(CARAFE_SWITCH AND CARAFE_ENABLE_WINE_UNIX)
    file(GLOB switch_abi_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/internal/switch_abi/*.c")
    target_sources(carafe_wine_bridge PRIVATE ${switch_abi_sources})
    target_link_options(carafe_wine_bridge INTERFACE "LINKER:--require-defined=wine_nx_leave_process")
    target_compile_definitions(carafe_wine_bridge PRIVATE CARAFE_SWITCH_WINE_FRONTEND=1)
    target_link_options(carafe_wine_bridge INTERFACE "LINKER:--wrap=pthread_create" "LINKER:--wrap=svcCreateThread")
    if(CARAFE_ENABLE_OVERLAY)
        target_link_options(carafe_wine_bridge INTERFACE "LINKER:--wrap=_read_r")
    endif()
    if(CARAFE_ENABLE_ORCHESTRATOR)
        target_link_options(carafe_wine_bridge INTERFACE "LINKER:--wrap=svcArbitrateLock")
    endif()
    target_include_directories(carafe_wine_bridge SYSTEM PRIVATE "${CARAFE_WINE_UNIX_DIR}/source/dlls/ntdll")
    set_source_files_properties(
        internal/switch_abi/address_wait_exit_abi.c
        internal/switch_abi/frontend_abi.c
        internal/switch_abi/frontend_child_abi.c
        internal/switch_abi/frontend_child_process_abi.c
        internal/switch_abi/frontend_guest_io_abi.c
        internal/switch_abi/frontend_image_abi.c
        internal/switch_abi/frontend_parameters_abi.c
        internal/switch_abi/frontend_profile_abi.c
        internal/switch_abi/frontend_wow64_abi.c
        PROPERTIES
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
