carafe_add_module(
    NAME carafe_extension_orchestrator
    SOURCES
        module.c
        internal/policy.c
        internal/lock_boost.c
        internal/pipeline_affinity.c
        internal/thread_tracker.c
        internal/platform_switch.c
)
if(NOT CARAFE_SWITCH)
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_extension_orchestrator PUBLIC Threads::Threads)
endif()
