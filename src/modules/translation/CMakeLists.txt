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
else()
    target_sources(carafe_module_translation PRIVATE internal/jit_linux.c)
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_module_translation PUBLIC Threads::Threads)
endif()

target_include_directories(carafe_module_translation PRIVATE
    "${PROJECT_SOURCE_DIR}/components/fex/horizon"
)
