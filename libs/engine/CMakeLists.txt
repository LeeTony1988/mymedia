find_package(Threads REQUIRED)
find_package(FFMPEG REQUIRED COMPONENTS avformat avcodec avutil swscale swresample)

add_library(mymedia_engine_internal STATIC
    src/control_barrier.cpp
    src/player_control.cpp
    src/player_pipeline.cpp
    src/media_clock.cpp
    src/demuxer.cpp
    src/video_decoder.cpp
    src/audio_decoder.cpp
    src/codec.cpp)
set_target_properties(mymedia_engine_internal PROPERTIES POSITION_INDEPENDENT_CODE ON)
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
    FFMPEG::swresample)

mymedia_library(engine
    src/video_converter.cpp
    src/player.cpp)
target_link_libraries(mymedia_engine
    PUBLIC mymedia::base
    PRIVATE mymedia_engine_internal FFMPEG::swscale)
