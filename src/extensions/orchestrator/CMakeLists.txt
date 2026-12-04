carafe_add_module(
    NAME carafe_extension_orchestrator
    SOURCES
        module.c
        internal/policy.c
        internal/lock_boost.c
        internal/thread_tracker.c
        internal/platform_switch.c
)
