carafe_add_module(
    NAME carafe_extension_config
    SOURCES
        module.c
        internal/json_parser.c
        internal/config_loader.c
        internal/config_defaults.c
)
