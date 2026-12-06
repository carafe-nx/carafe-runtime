carafe_add_module(NAME carafe_module_audio SOURCES
    module.c
    internal/audio_engine.c
    internal/resampler.c
    internal/media_decoder.c
    internal/ffmpeg_decoder.c
    internal/ffmpeg_demuxer.c
    internal/switch_backend.c
)

if(CARAFE_SWITCH)
    set(audio_portlibs "${DEVKITPRO}/portlibs/switch")
    find_path(CARAFE_FFMPEG_INCLUDE libavcodec/avcodec.h PATHS "${audio_portlibs}/include" NO_DEFAULT_PATH)
    set(audio_ffmpeg_available TRUE)
    foreach(library avformat avcodec swresample swscale avutil dav1d bz2 z)
        find_library(CARAFE_FFMPEG_${library} NAMES ${library} PATHS "${audio_portlibs}/lib" NO_DEFAULT_PATH)
        if(CARAFE_FFMPEG_${library})
            list(APPEND audio_ffmpeg_libraries "${CARAFE_FFMPEG_${library}}")
        else()
            set(audio_ffmpeg_available FALSE)
        endif()
    endforeach()
    if(CARAFE_FFMPEG_INCLUDE AND audio_ffmpeg_available)
        target_compile_definitions(carafe_module_audio PRIVATE CARAFE_HAS_FFMPEG=1)
        target_include_directories(carafe_module_audio SYSTEM PRIVATE "${CARAFE_FFMPEG_INCLUDE}")
        target_link_libraries(carafe_module_audio PUBLIC ${audio_ffmpeg_libraries} m nx)
    endif()
else()
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(CARAFE_FFMPEG QUIET IMPORTED_TARGET
            libavformat>=59 libavcodec>=59 libswresample>=4 libswscale libavutil>=57)
        if(CARAFE_FFMPEG_FOUND)
            target_compile_definitions(carafe_module_audio PRIVATE CARAFE_HAS_FFMPEG=1)
            target_link_libraries(carafe_module_audio PUBLIC PkgConfig::CARAFE_FFMPEG)
        endif()
    endif()
endif()
target_link_libraries(carafe_module_audio PUBLIC carafe_runtime_sdk)
if(NOT CARAFE_SWITCH AND NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(carafe_module_audio PUBLIC Threads::Threads)
endif()
if(NOT WIN32)
    target_link_libraries(carafe_module_audio PUBLIC m)
endif()
