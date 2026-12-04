carafe_add_module(NAME carafe_module_networking SOURCES
    module.c
    internal/sockaddr_convert.c
    internal/socket_table.c
    internal/afd_events.c
    internal/nsi_store.c
    internal/backend_switch.c
    internal/nsi_switch.c
    DEPENDENCIES carafe_module_async_io carafe_module_synchronization
)
if(NOT CARAFE_SWITCH)
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_module_networking PUBLIC Threads::Threads)
    target_compile_definitions(carafe_module_networking PRIVATE _GNU_SOURCE)
endif()
target_compile_definitions(carafe_module_networking PRIVATE _DEFAULT_SOURCE _POSIX_C_SOURCE=200809L)
