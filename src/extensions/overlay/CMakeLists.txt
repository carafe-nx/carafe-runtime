carafe_add_module(
    NAME carafe_extension_overlay
    SOURCES
        module.c
        internal/layer_resolver.c
        internal/save_commit.c
        internal/surface_renderer.c
        internal/overlay_screens.c
)
target_link_libraries(carafe_extension_overlay PUBLIC carafe_runtime_sdk)
