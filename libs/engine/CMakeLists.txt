find_package(Threads REQUIRED)
find_package(FFMPEG REQUIRED COMPONENTS avformat avcodec avutil swscale swresample avfilter)

add_library(mymedia_engine_internal STATIC
    src/media_clock.cpp
    src/demuxer.cpp
    src/video_decoder.cpp
    src/audio_decoder.cpp
    src/audio_time_stretcher.cpp
    src/codec.cpp
    src/resource_monitor.cpp
    src/decode_scheduler.cpp
    src/thread_manager.cpp
    src/demux_elastic_group.cpp
    src/hw_device_context.cpp
    src/live_stream_hub.cpp
    src/ffmpeg_file_source.cpp)
set_target_properties(mymedia_engine_internal PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(MYMEDIA_BUILD_SHARED)
    target_compile_definitions(mymedia_engine_internal PRIVATE mymedia_engine_EXPORTS)
else()
    target_compile_definitions(mymedia_engine_internal PRIVATE MYMEDIA_ENGINE_STATIC_DEFINE)
endif()
target_include_directories(mymedia_engine_internal PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_BINARY_DIR}/include")
target_link_libraries(mymedia_engine_internal PUBLIC
    mymedia::base
    Threads::Threads
    FFMPEG::avformat
    FFMPEG::avcodec
    FFMPEG::avutil
    FFMPEG::swresample
    FFMPEG::avfilter)
if(WIN32)
    target_link_libraries(mymedia_engine_internal PUBLIC psapi)
    target_link_libraries(mymedia_engine_internal PRIVATE d3d11 dxgi)
endif()

mymedia_library(engine
    src/video_converter.cpp
    src/player.cpp
    src/engine_runtime.cpp
    src/playback_session.cpp
    src/session_input.cpp
    src/session_video.cpp
    src/session_audio.cpp
    src/stream_recorder.cpp
    src/source_manager.cpp
    src/audio_router.cpp)
target_link_libraries(mymedia_engine
    PUBLIC mymedia::base
    PRIVATE mymedia_engine_internal FFMPEG::swscale)
if(WIN32)
    target_link_libraries(mymedia_engine PRIVATE psapi)
endif()
