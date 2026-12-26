cmake_minimum_required(VERSION 3.28)

find_package(GTest CONFIG REQUIRED)
find_package(FFMPEG REQUIRED COMPONENTS avformat avcodec avutil swscale swresample)
find_package(SDL2 2.0.16 CONFIG REQUIRED)
find_program(MYMEDIA_FFMPEG_EXECUTABLE ffmpeg HINTS "${FFMPEG_ROOT}/bin" REQUIRED)

add_library(mymedia_tests_whitebox OBJECT
    libs/engine/case_control_barrier.cpp
    libs/engine/case_media_clock.cpp
    libs/engine/case_player_control_unit.cpp
    libs/engine/case_demux_decode.cpp
    integration/case_m0_smoke.cpp)
target_link_libraries(mymedia_tests_whitebox PRIVATE
    mymedia_engine_internal
    mymedia::engine
    FFMPEG::avformat
    FFMPEG::avcodec
    FFMPEG::avutil
    FFMPEG::swscale
    FFMPEG::swresample
    SDL2::SDL2
    mymedia_deps::spdlog
    GTest::gtest)

file(GLOB _public_cases CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/base/case_*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/apps/player_sdl/case_sdl_*.cpp")
add_library(mymedia_tests_public OBJECT
    ${_public_cases}
    libs/engine/case_video_converter.cpp
    integration/case_player.cpp
    integration/case_player_control.cpp
    "${PROJECT_SOURCE_DIR}/apps/player_sdl/sdl_video_renderer.cpp"
    "${PROJECT_SOURCE_DIR}/apps/player_sdl/sdl_audio_output.cpp")
target_include_directories(mymedia_tests_public PRIVATE "${PROJECT_SOURCE_DIR}/apps/player_sdl")
target_link_libraries(mymedia_tests_public PRIVATE
    mymedia::engine
    mymedia::base
    SDL2::SDL2
    GTest::gtest)

foreach(target IN ITEMS mymedia_tests_whitebox mymedia_tests_public)
    target_compile_definitions(${target} PRIVATE SDL_MAIN_HANDLED)
endforeach()
set_source_files_properties(libs/engine/case_demux_decode.cpp integration/case_player.cpp integration/case_player_control.cpp
    PROPERTIES COMPILE_DEFINITIONS
    "MYMEDIA_FFMPEG_EXECUTABLE=\"${MYMEDIA_FFMPEG_EXECUTABLE}\";MYMEDIA_TEST_TEMP_DIR=\"${CMAKE_CURRENT_BINARY_DIR}\"")

add_executable(mymedia_tests main.cpp)
target_compile_definitions(mymedia_tests PRIVATE
    MYMEDIA_TEST_CASES_CONFIG_PATH="${CMAKE_CURRENT_SOURCE_DIR}/cases_config.txt")
target_link_libraries(mymedia_tests PRIVATE
    mymedia_tests_whitebox
    mymedia_tests_public
    GTest::gtest)

# Runtime DLL directories for CTest execution on Windows.
set(_test_env_mods "")

if(WIN32 AND MINGW)
    get_filename_component(_mymedia_mingw_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
    list(APPEND _test_env_mods "PATH=path_list_prepend:${_mymedia_mingw_bin}")
endif()

if(WIN32)
    foreach(module IN ITEMS base engine)
        list(APPEND _test_env_mods "PATH=path_list_prepend:$<TARGET_FILE_DIR:mymedia_${module}>")
    endforeach()
    set(_mymedia_ffmpeg_bin_dir "")
    if(FFMPEG_ROOT AND EXISTS "${FFMPEG_ROOT}/bin")
        set(_mymedia_ffmpeg_bin_dir "${FFMPEG_ROOT}/bin")
    elseif(FFMPEG_avutil_LIBRARY)
        get_filename_component(_ff_lib_dir "${FFMPEG_avutil_LIBRARY}" DIRECTORY)
        get_filename_component(_ff_prefix "${_ff_lib_dir}" DIRECTORY)
        if(EXISTS "${_ff_prefix}/bin")
            set(_mymedia_ffmpeg_bin_dir "${_ff_prefix}/bin")
        endif()
    endif()
    if(_mymedia_ffmpeg_bin_dir)
        list(APPEND _test_env_mods "PATH=path_list_prepend:${_mymedia_ffmpeg_bin_dir}")
    endif()
endif()

if(WIN32 AND TARGET SDL2::SDL2)
    list(APPEND _test_env_mods "PATH=path_list_prepend:$<TARGET_FILE_DIR:SDL2::SDL2>")
endif()

if(WIN32 AND TARGET GTest::gtest)
    list(APPEND _test_env_mods "PATH=path_list_prepend:$<TARGET_FILE_DIR:GTest::gtest>")
endif()

# CTest runs the full regression suite by passing --gtest_filter=* explicitly,
# while direct execution / VS Code debugging reads tests/cases_config.txt.
add_test(NAME mymedia_tests
    COMMAND mymedia_tests --gtest_filter=*
)
set_tests_properties(mymedia_tests PROPERTIES
    ENVIRONMENT "SDL_AUDIODRIVER=dummy;SDL_VIDEODRIVER=dummy"
    ENVIRONMENT_MODIFICATION "${_test_env_mods}"
    TIMEOUT 120
)
