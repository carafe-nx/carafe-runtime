carafe_add_module(
    NAME carafe_extension_overlay
    SOURCES
        module.c
        internal/layer_resolver.c
        internal/save_commit.c
        internal/surface_renderer.c
        internal/overlay_screens.c
        internal/overlay_ui.c
        internal/overlay_error_screen.c
        internal/overlay_error_text.c
        internal/overlay_hud.c
        internal/overlay_keyboard.c
        internal/cover_art.c
        internal/overlay_font.c
        internal/overlay_loading.c
        internal/overlay_loading_art.c
        internal/overlay_loading_screen.c
)
target_link_libraries(carafe_extension_overlay PUBLIC carafe_runtime_sdk)

if(TARGET carafe_extension_config)
    target_sources(carafe_extension_overlay PRIVATE
        internal/settings_menu.c
        internal/overlay_menu_catalog.c
        internal/overlay_menu_config.c
        internal/overlay_menu_controls.c
        internal/overlay_menu_input.c
        internal/overlay_menu_model.c
        internal/overlay_menu_options.c
        internal/overlay_menu_registry.c
        internal/overlay_menu_registry_input.c
        internal/overlay_menu_registry_view.c
        internal/overlay_menu_registry_editor.c
        internal/overlay_menu_registry_text.c
        internal/overlay_menu_screen.c
        internal/overlay_menu_text.c
    )
    target_link_libraries(carafe_extension_overlay PRIVATE carafe_extension_config carafe_module_registry)
    if(CARAFE_SWITCH)
        target_link_libraries(carafe_extension_overlay PRIVATE carafe_module_file_system)
    endif()
    target_compile_definitions(carafe_extension_overlay PUBLIC CARAFE_OVERLAY_HAS_CONFIG_MENU)
endif()

option(CARAFE_OVERLAY_FREETYPE "Render overlay text with FreeType" ON)
if(CARAFE_SWITCH)
    if(NOT CARAFE_OVERLAY_FREETYPE)
        message(FATAL_ERROR "The Switch overlay requires FreeType")
    endif()
    target_include_directories(carafe_extension_overlay SYSTEM PRIVATE
        "${PORTLIBS}/include/freetype2" "${PORTLIBS}/include/harfbuzz")
    target_link_libraries(carafe_extension_overlay PRIVATE
        "-Wl,--start-group,-lfreetype,-lharfbuzz,-lpng,-lbz2,-lz,-lstdc++,-lm,--end-group" jpeg nx)
    target_compile_definitions(carafe_extension_overlay PRIVATE
        CARAFE_OVERLAY_HAS_FREETYPE CARAFE_OVERLAY_HAS_HARFBUZZ CARAFE_OVERLAY_HAS_JPEG CARAFE_OVERLAY_HAS_PNG)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_extension_overlay PRIVATE Threads::Threads)
    if(UNIX)
        target_link_libraries(carafe_extension_overlay PRIVATE m)
    endif()
    find_package(PNG QUIET)
    if(PNG_FOUND)
        target_link_libraries(carafe_extension_overlay PRIVATE PNG::PNG)
        target_compile_definitions(carafe_extension_overlay PRIVATE CARAFE_OVERLAY_HAS_PNG)
    endif()
    if(CARAFE_OVERLAY_FREETYPE)
        find_package(Freetype QUIET)
        if(Freetype_FOUND)
            target_link_libraries(carafe_extension_overlay PRIVATE Freetype::Freetype)
            target_compile_definitions(carafe_extension_overlay PRIVATE CARAFE_OVERLAY_HAS_FREETYPE)
            find_package(PkgConfig QUIET)
            if(PkgConfig_FOUND)
                pkg_check_modules(OVERLAY_HARFBUZZ QUIET IMPORTED_TARGET harfbuzz)
                if(OVERLAY_HARFBUZZ_FOUND)
                    target_link_libraries(carafe_extension_overlay PRIVATE PkgConfig::OVERLAY_HARFBUZZ)
                    target_compile_definitions(carafe_extension_overlay PRIVATE CARAFE_OVERLAY_HAS_HARFBUZZ)
                endif()
            endif()
        else()
            message(STATUS "FreeType development files not found; using bitmap overlay text")
        endif()
    endif()
    find_package(JPEG QUIET)
    if(JPEG_FOUND)
        target_link_libraries(carafe_extension_overlay PRIVATE JPEG::JPEG)
        target_compile_definitions(carafe_extension_overlay PRIVATE CARAFE_OVERLAY_HAS_JPEG)
    endif()
endif()
