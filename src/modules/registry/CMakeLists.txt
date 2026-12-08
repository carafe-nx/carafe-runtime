carafe_add_module(NAME carafe_module_registry SOURCES
    module.c
    internal/key_tree.c
    internal/registry_notifications.c
    internal/reg_parser.c
    internal/reg_serializer.c
    internal/registry_store.c
    internal/registry_title.c
    internal/registry_package.c
    internal/registry_text.c
    internal/server_handlers.c
    DEPENDENCIES carafe_module_synchronization
)
if(NOT CARAFE_SWITCH)
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_module_registry PUBLIC Threads::Threads)
else()
    target_link_libraries(carafe_module_registry PRIVATE carafe_module_file_system)
endif()
