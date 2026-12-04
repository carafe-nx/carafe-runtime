carafe_add_module(NAME carafe_module_translation SOURCES
    module.c
    internal/jit_registry.c
    internal/engine_views.c
    internal/exceptions.c
    internal/unix_calls.c
    internal/fex_options.c
    DEPENDENCIES carafe_module_memory carafe_module_logging
)
if(CARAFE_SWITCH)
    target_sources(carafe_module_translation PRIVATE internal/jit_switch.c)
    if(CARAFE_ENABLE_WINE_UNIX)
        enable_language(ASM)
        set(wine_horizon_source "${CARAFE_WINE_UNIX_DIR}/source/horizon-wine/source")
        target_sources(carafe_module_translation PRIVATE
            "${wine_horizon_source}/fex_context.S"
            "${wine_horizon_source}/fex_exceptions.c"
        )
        target_link_options(carafe_module_translation INTERFACE "LINKER:--wrap=__libnx_exception_entry")
    endif()
else()
    target_sources(carafe_module_translation PRIVATE internal/jit_linux.c)
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_module_translation PUBLIC Threads::Threads)
endif()

target_include_directories(carafe_module_translation PRIVATE
    "${PROJECT_SOURCE_DIR}/components/fex/horizon"
)
