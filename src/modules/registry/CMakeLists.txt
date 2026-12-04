carafe_add_module(NAME carafe_module_registry SOURCES
    module.c
    internal/key_tree.c
    internal/reg_parser.c
    internal/reg_serializer.c
    internal/registry_store.c
    internal/registry_text.c
    internal/server_handlers.c
    DEPENDENCIES carafe_module_synchronization
)
if(NOT CARAFE_SWITCH)
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_module_registry PUBLIC Threads::Threads)
endif()
