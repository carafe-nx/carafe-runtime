carafe_add_module(NAME carafe_module_audio SOURCES
    module.c
    internal/audio_engine.c
    internal/resampler.c
    internal/media_decoder.c
    internal/switch_backend.c
)
target_link_libraries(carafe_module_audio PUBLIC carafe_runtime_sdk)
if(NOT CARAFE_SWITCH AND NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_module_audio PUBLIC Threads::Threads)
endif()
if(NOT WIN32)
    target_link_libraries(carafe_module_audio PUBLIC m)
endif()
