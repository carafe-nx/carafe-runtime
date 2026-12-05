carafe_add_module(
    NAME carafe_extension_overlay
    SOURCES
        module.c
        internal/layer_resolver.c
        internal/save_commit.c
        internal/surface_renderer.c
        internal/overlay_screens.c
        internal/cover_art.c
        internal/overlay_font.c
        internal/overlay_loading.c
)
target_link_libraries(carafe_extension_overlay PUBLIC carafe_runtime_sdk)

if(TARGET carafe_extension_config)
    target_sources(carafe_extension_overlay PRIVATE internal/settings_menu.c)
    target_link_libraries(carafe_extension_overlay PRIVATE carafe_extension_config)
    target_compile_definitions(carafe_extension_overlay PUBLIC CARAFE_OVERLAY_HAS_CONFIG_MENU)
endif()

option(CARAFE_OVERLAY_FREETYPE "Render overlay text with FreeType" ON)
if(CARAFE_SWITCH)
    if(NOT CARAFE_OVERLAY_FREETYPE)
        message(FATAL_ERROR "The Switch overlay requires FreeType")
    endif()
    target_include_directories(carafe_extension_overlay SYSTEM PRIVATE "${PORTLIBS}/include/freetype2")
    target_link_libraries(carafe_extension_overlay PRIVATE
        "-Wl,--start-group,-lfreetype,-lharfbuzz,-lpng,-lbz2,-lz,-lstdc++,-lm,--end-group" jpeg)
    target_compile_definitions(carafe_extension_overlay PRIVATE CARAFE_OVERLAY_HAS_FREETYPE CARAFE_OVERLAY_HAS_JPEG)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_extension_overlay PRIVATE Threads::Threads)
    if(CARAFE_OVERLAY_FREETYPE)
        find_package(Freetype QUIET)
        if(Freetype_FOUND)
            target_link_libraries(carafe_extension_overlay PRIVATE Freetype::Freetype)
            target_compile_definitions(carafe_extension_overlay PRIVATE CARAFE_OVERLAY_HAS_FREETYPE)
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
