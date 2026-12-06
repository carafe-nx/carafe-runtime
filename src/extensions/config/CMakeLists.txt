carafe_add_module(
    NAME carafe_extension_config
    SOURCES
        module.c
        internal/json_parser.c
        internal/config_loader.c
        internal/config_file_loader.c
        internal/config_defaults.c
        internal/config_writer.c
        internal/config_storage.c
        internal/config_options.c
        internal/config_package.c
)
if(CARAFE_SWITCH)
    target_link_libraries(carafe_extension_config PRIVATE carafe_module_file_system)
endif()
