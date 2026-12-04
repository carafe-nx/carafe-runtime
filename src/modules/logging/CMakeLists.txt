carafe_add_module(NAME carafe_module_logging SOURCES
    module.c
    internal/log_sinks.c
    internal/stream_lines.c
)

if(NOT CARAFE_SWITCH AND NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_module_logging PUBLIC Threads::Threads)
endif()
