cmake_minimum_required(VERSION 3.28)

find_package(GTest CONFIG REQUIRED)
find_package(FFMPEG REQUIRED COMPONENTS avformat avcodec avutil swscale swresample avfilter)
find_package(SDL2 2.0.18 CONFIG REQUIRED)
if(MYMEDIA_BUILD_QT6_PLAYER)
    find_package(Qt6 6.9 REQUIRED COMPONENTS Core Gui Qml Quick QuickControls2 QuickDialogs2 QuickLayouts ShaderTools Svg Test)
endif()

find_program(MYMEDIA_FFMPEG_EXECUTABLE ffmpeg HINTS "${FFMPEG_ROOT}/bin" REQUIRED)

add_library(mymedia_tests_whitebox OBJECT
    libs/engine/case_thread_manager.cpp
    libs/engine/case_demux_elastic_group.cpp
    libs/engine/case_media_clock.cpp
    libs/engine/case_audio_time_stretcher.cpp
    libs/engine/case_demux_decode.cpp
    libs/engine/case_decode_scheduler.cpp
    libs/engine/case_resource_monitor.cpp
    integration/case_m0_smoke.cpp)
target_include_directories(mymedia_tests_whitebox PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(mymedia_tests_whitebox PRIVATE
    mymedia_engine_internal
    mymedia::engine
    FFMPEG::avformat
    FFMPEG::avcodec
    FFMPEG::avfilter
    FFMPEG::avutil
    FFMPEG::swscale
    FFMPEG::swresample
    SDL2::SDL2
    mymedia_deps::spdlog
    GTest::gtest)

file(GLOB _public_cases CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/base/case_*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/backends/audio_sdl/case_sdl_*.cpp")
set(_stage_b_sources
    libs/engine/case_hw_decode_budget.cpp
    libs/engine/case_audio_router.cpp
    integration/case_stage_b_stress.cpp)
set(_stage_c_sources
    libs/engine/case_live_stream_hub.cpp
    libs/engine/case_source_manager.cpp)
if(MYMEDIA_BUILD_PROTOCOL)
    list(APPEND _stage_c_sources
        libs/protocol/case_protocol_parsers.cpp
        libs/protocol/case_protocol_phase6.cpp
        integration/stage_c_loopback_servers.cpp
        integration/case_stage_c_live_fanout.cpp)
endif()
set(_public_test_sources
    ${_public_cases}
    ${_stage_b_sources}
    libs/engine/case_video_converter.cpp
    libs/engine/case_epoch_fence.cpp
    integration/case_multistream_headless.cpp
    integration/case_playback_speed.cpp
    integration/case_player.cpp
    integration/case_player_control.cpp)
list(APPEND _public_test_sources ${_stage_c_sources})
if(MYMEDIA_BUILD_QT6_PLAYER)
    list(APPEND _public_test_sources
        apps/player_qt6/case_cli_options.cpp
        apps/player_qt6/case_app_config_store.cpp
        apps/player_qt6/case_i18n_manager.cpp
        apps/player_qt6/case_fullscreen_controls.cpp
        apps/player_qt6/case_local_file_dialog.cpp
        apps/player_qt6/case_playlist_model.cpp
        apps/player_qt6/case_video_geometry.cpp
        apps/player_qt6/case_multi_pane_controller.cpp
        apps/player_qt6/case_optimistic_ui.cpp
        apps/player_qt6/case_d3d11_zero_copy.cpp)
endif()
add_library(mymedia_tests_public OBJECT ${_public_test_sources})
target_include_directories(mymedia_tests_public PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/libs/backends/audio_sdl/include")
if(MYMEDIA_BUILD_QT6_PLAYER)
    target_compile_definitions(mymedia_tests_public PRIVATE MYMEDIA_TEST_QT6=1
        MYMEDIA_TEST_QML_IMPORT_PATH="${CMAKE_BINARY_DIR}/apps/player_qt6")
    target_include_directories(mymedia_tests_public PRIVATE "${PROJECT_SOURCE_DIR}/apps/player_qt6")
endif()
target_link_libraries(mymedia_tests_public PRIVATE
    mymedia::audio_sdl
    mymedia::engine
    mymedia::base
    SDL2::SDL2
    GTest::gtest)
if(MYMEDIA_BUILD_PROTOCOL)
    target_link_libraries(mymedia_tests_public PRIVATE mymedia::protocol)
    if(WIN32)
        target_link_libraries(mymedia_tests_public PRIVATE ws2_32)
    endif()
endif()
if(MYMEDIA_BUILD_QT6_PLAYER)
    target_link_libraries(mymedia_tests_public PRIVATE
        mymedia_player_qt6_core
        mymedia_player_qt6_plugin
        Qt6::Test
        Qt6::Core Qt6::Gui Qt6::Qml Qt6::Quick Qt6::QuickControls2 Qt6::QuickDialogs2 Qt6::QuickLayouts Qt6::ShaderTools Qt6::Svg)
endif()

foreach(target IN ITEMS mymedia_tests_whitebox mymedia_tests_public)
    target_compile_definitions(${target} PRIVATE SDL_MAIN_HANDLED)
endforeach()
set(_test_sources_with_definitions
    ${_stage_b_sources}
    libs/engine/case_demux_elastic_group.cpp
    libs/engine/case_demux_decode.cpp
    libs/engine/case_resource_monitor.cpp
    libs/engine/case_epoch_fence.cpp
    integration/case_multistream_headless.cpp
    integration/case_playback_speed.cpp
    integration/case_player.cpp
    integration/case_player_control.cpp)
list(APPEND _test_sources_with_definitions ${_stage_c_sources})
if(MYMEDIA_BUILD_QT6_PLAYER)
    list(APPEND _test_sources_with_definitions
        apps/player_qt6/case_fullscreen_controls.cpp
        apps/player_qt6/case_multi_pane_controller.cpp
        apps/player_qt6/case_optimistic_ui.cpp
        apps/player_qt6/case_local_file_dialog.cpp
        apps/player_qt6/case_d3d11_zero_copy.cpp)
endif()
set_source_files_properties(${_test_sources_with_definitions}
    PROPERTIES COMPILE_DEFINITIONS
    "MYMEDIA_FFMPEG_EXECUTABLE=\"${MYMEDIA_FFMPEG_EXECUTABLE}\";MYMEDIA_TEST_TEMP_DIR=\"${CMAKE_CURRENT_BINARY_DIR}\"")
if(MYMEDIA_BUILD_PROTOCOL)
    # Only the loopback Digest verifier needs libavutil's independent MD5 implementation.
    set_property(SOURCE libs/protocol/case_protocol_phase6.cpp APPEND PROPERTY
        INCLUDE_DIRECTORIES "$<TARGET_PROPERTY:FFMPEG::avutil,INTERFACE_INCLUDE_DIRECTORIES>")
    set_property(SOURCE libs/engine/case_source_manager.cpp APPEND PROPERTY
        COMPILE_DEFINITIONS MYMEDIA_TEST_PROTOCOL=1)
    set_property(SOURCE libs/engine/case_live_stream_hub.cpp APPEND PROPERTY
        COMPILE_DEFINITIONS MYMEDIA_TEST_PROTOCOL=1)
    set_source_files_properties(
        libs/protocol/case_protocol_parsers.cpp
        integration/case_stage_c_live_fanout.cpp
        PROPERTIES COMPILE_DEFINITIONS
        "MYMEDIA_TEST_SOURCE_ROOT=\"${PROJECT_SOURCE_DIR}\";MYMEDIA_FFMPEG_EXECUTABLE=\"${MYMEDIA_FFMPEG_EXECUTABLE}\";MYMEDIA_TEST_TEMP_DIR=\"${CMAKE_CURRENT_BINARY_DIR}\"")
endif()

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
    if(MYMEDIA_BUILD_QT6_PLAYER)
        list(APPEND _test_env_mods "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")
        get_filename_component(_qt6_prefix "${Qt6_DIR}/../../.." ABSOLUTE)
        set(_qt6_plugin_dir "${_qt6_prefix}/plugins")
        set(_qt6_qml_import_path "${CMAKE_BINARY_DIR}/apps/player_qt6\\;${_qt6_prefix}/qml")
    endif()
    foreach(module IN ITEMS base engine audio_sdl)
        list(APPEND _test_env_mods "PATH=path_list_prepend:$<TARGET_FILE_DIR:mymedia_${module}>")
    endforeach()
    if(MYMEDIA_BUILD_PROTOCOL)
        list(APPEND _test_env_mods "PATH=path_list_prepend:$<TARGET_FILE_DIR:mymedia_protocol>")
    endif()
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
set(_test_environment "SDL_AUDIODRIVER=dummy;SDL_VIDEODRIVER=dummy;QT_QPA_PLATFORM=offscreen")
if(MYMEDIA_BUILD_QT6_PLAYER)
    string(APPEND _test_environment ";QT_PLUGIN_PATH=${_qt6_plugin_dir};QML2_IMPORT_PATH=${_qt6_qml_import_path}")
endif()

function(mymedia_add_regression_test name filter label timeout)
    add_test(NAME ${name} COMMAND mymedia_tests "--gtest_filter=${filter}")
    set_tests_properties(${name} PROPERTIES
        LABELS "${label}"
        ENVIRONMENT "${_test_environment}"
        ENVIRONMENT_MODIFICATION "${_test_env_mods}"
        TIMEOUT ${timeout})
endfunction()

if(MYMEDIA_BUILD_QT6_PLAYER)
    # Keep the unfiltered entry first for run_desktop_tests.ps1 environment discovery.
    mymedia_add_regression_test(mymedia_tests "*" regression 1050)
    mymedia_add_regression_test(mymedia_tests_fast "*:-FullscreenControlsTest.*" fast 360)
    mymedia_add_regression_test(mymedia_fullscreen_controls_fast
        "FullscreenControlsTest.WindowedAndMaximizedAlwaysVisible" fast 120)
    mymedia_add_regression_test(mymedia_fullscreen_controls "FullscreenControlsTest.*" fullscreen 720)
else()
    mymedia_add_regression_test(mymedia_tests "*" fast 360)
endif()

if(WIN32 AND MYMEDIA_BUILD_QT6_PLAYER)
    add_test(NAME mymedia_qt6_d3d11_zero_copy
        COMMAND mymedia_tests --gtest_filter=D3D11ZeroCopyTest.*)
    set_tests_properties(mymedia_qt6_d3d11_zero_copy PROPERTIES
        LABELS "d3d11"
        RUN_SERIAL TRUE
        TIMEOUT 240
        ENVIRONMENT "QT_QPA_PLATFORM=windows;QSG_RHI_BACKEND=d3d11;QT_PLUGIN_PATH=${_qt6_plugin_dir};QML2_IMPORT_PATH=${_qt6_qml_import_path};SDL_AUDIODRIVER=dummy"
        ENVIRONMENT_MODIFICATION "${_test_env_mods}")
endif()

option(MYMEDIA_BUILD_QT6_UI_VISUAL_TESTS "Build the real Qt Quick visual UI interaction and stall tests" ON)
if(MYMEDIA_BUILD_QT6_PLAYER AND MYMEDIA_BUILD_QT6_UI_VISUAL_TESTS AND WIN32)
    add_executable(mymedia_qt6_ui_visual_tests apps/player_qt6/case_ui_visual_interaction.cpp)
    add_dependencies(mymedia_qt6_ui_visual_tests mymedia_player_qt6)
    target_compile_definitions(mymedia_qt6_ui_visual_tests PRIVATE
        SDL_MAIN_HANDLED
        MYMEDIA_FFMPEG_EXECUTABLE="${MYMEDIA_FFMPEG_EXECUTABLE}"
        MYMEDIA_TEST_TEMP_DIR="${CMAKE_CURRENT_BINARY_DIR}"
        MYMEDIA_PLAYER_QT6_EXECUTABLE="$<TARGET_FILE:mymedia_player_qt6>")
    target_include_directories(mymedia_qt6_ui_visual_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/apps/player_qt6"
        "${PROJECT_SOURCE_DIR}/libs/engine/src" ${FFMPEG_INCLUDE_DIRS})
    target_link_libraries(mymedia_qt6_ui_visual_tests PRIVATE
        mymedia_player_qt6_core mymedia_player_qt6_plugin
        mymedia::engine mymedia::audio_sdl mymedia::base SDL2::SDL2
        Qt6::Test Qt6::Core Qt6::Gui Qt6::Qml Qt6::Quick Qt6::QuickControls2
        Qt6::QuickDialogs2 Qt6::QuickLayouts Qt6::ShaderTools Qt6::Svg
        GTest::gtest_main)

    function(mymedia_add_qt6_ui_test name test_case)
        add_test(NAME mymedia_qt6_ui_${name}
            COMMAND mymedia_qt6_ui_visual_tests --gtest_filter=UiVisualInteractionTest.${test_case})
        set_tests_properties(mymedia_qt6_ui_${name} PROPERTIES
            LABELS "ui"
            RUN_SERIAL TRUE
            TIMEOUT 240
            ENVIRONMENT_MODIFICATION "${_test_env_mods}"
            ENVIRONMENT "QT_QPA_PLATFORM=windows;QT_PLUGIN_PATH=${_qt6_plugin_dir};QML2_IMPORT_PATH=${_qt6_qml_import_path};SDL_AUDIODRIVER=dummy")
    endfunction()
    mymedia_add_qt6_ui_test(playback_and_paused_seek RealMainQmlPlaybackControlsAndPausedSeekVisualCheck)
    mymedia_add_qt6_ui_test(playback_speed_popup PlaybackSpeedUi01PopupCycleAndPlayback)
    mymedia_add_qt6_ui_test(playback_speed_geometry PlaybackSpeedUi02MinimumGeometry)
    mymedia_add_qt6_ui_test(playback_speed_translation PlaybackSpeedUi03TranslationAndLiveDisable)
    mymedia_add_qt6_ui_test(grid_zoom_and_close_stress RealMainQmlGridSwitchingZoomAndRapidCloseStressNoStall)
    mymedia_add_qt6_ui_test(minimize_and_restore RealMainQmlMinimizeAndRestoreVisualAndAudioContinuity)
    mymedia_add_qt6_ui_test(fullscreen_autohide_pixel_and_hitthrough RealMainQmlFullscreenAutoHidePixelAndHitThroughCheck)
    mymedia_add_qt6_ui_test(fullscreen_cursor_hide_and_restore RealMainQmlFullscreenCursorHideAndRestoreCheck)
    if(MYMEDIA_BUILD_PROTOCOL)
        target_sources(mymedia_qt6_ui_visual_tests PRIVATE integration/stage_c_loopback_servers.cpp)
        target_compile_definitions(mymedia_qt6_ui_visual_tests PRIVATE MYMEDIA_TEST_PROTOCOL=1)
        target_link_libraries(mymedia_qt6_ui_visual_tests PRIVATE mymedia::protocol ws2_32)
        mymedia_add_qt6_ui_test(live_protocol_playback RealMainQmlLiveHttpFlvProtocolPlaybackAndCloseNoStall)
    endif()
    mymedia_add_qt6_ui_test(real_process_smoke RealPlayerExecutableLaunchLoadAndCleanExitSmoke)
endif()

# Real-window jank coverage is an independent target so the default offscreen
# regression executable remains deterministic and fast.
option(MYMEDIA_BUILD_QT6_JANK_TESTS "Build the real Qt Quick presentation jank harness" ON)
if(MYMEDIA_BUILD_QT6_PLAYER AND MYMEDIA_BUILD_QT6_JANK_TESTS AND WIN32)
    add_executable(mymedia_qt6_jank_tests
        apps/player_qt6/case_multivideo_playback_jank.cpp)
    target_compile_definitions(mymedia_qt6_jank_tests PRIVATE
        MYMEDIA_FFMPEG_EXECUTABLE="${MYMEDIA_FFMPEG_EXECUTABLE}")
    target_include_directories(mymedia_qt6_jank_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${PROJECT_SOURCE_DIR}/apps/player_qt6"
        "${PROJECT_SOURCE_DIR}/libs/engine/src"
        ${FFMPEG_INCLUDE_DIRS})
    target_link_libraries(mymedia_qt6_jank_tests PRIVATE
        mymedia_player_qt6_core
        mymedia_player_qt6_plugin
        mymedia::engine
        mymedia::audio_sdl
        mymedia::base
        Qt6::Test
        Qt6::Core Qt6::Gui Qt6::Qml Qt6::Quick Qt6::QuickControls2 Qt6::QuickDialogs2
        Qt6::QuickLayouts Qt6::ShaderTools Qt6::Svg
        GTest::gtest_main)
    function(mymedia_add_qt6_jank_test name scenario)
        add_test(NAME mymedia_qt6_jank_${name}
            COMMAND mymedia_qt6_jank_tests --gtest_filter=MultiVideoPlaybackJank.RedBaseline)
        set_tests_properties(mymedia_qt6_jank_${name} PROPERTIES
            LABELS "e2e"
            RUN_SERIAL TRUE
            ENVIRONMENT_MODIFICATION "${_test_env_mods}"
            ENVIRONMENT "MYMEDIA_JANK_SCENARIO=${scenario};QT_QPA_PLATFORM=windows;QT_PLUGIN_PATH=${_qt6_plugin_dir};QML2_IMPORT_PATH=${CMAKE_BINARY_DIR}/apps/player_qt6;SDL_AUDIODRIVER=dummy")
    endfunction()
    mymedia_add_qt6_jank_test(4x1080p30 4)
    mymedia_add_qt6_jank_test(5x1080p30 5)
    mymedia_add_qt6_jank_test(10bit 10bit)
    mymedia_add_qt6_jank_test(5x4k30 4k)
    mymedia_add_qt6_jank_test(force_sw sw)
    mymedia_add_qt6_jank_test(opengl_readback opengl)
    mymedia_add_qt6_jank_test(5x1080p60 60fps)

    add_executable(mymedia_qt6_real_3min_tests
        apps/player_qt6/case_multivideo_real_3min.cpp)
    target_compile_definitions(mymedia_qt6_real_3min_tests PRIVATE
        MYMEDIA_FFMPEG_EXECUTABLE="${MYMEDIA_FFMPEG_EXECUTABLE}")
    target_include_directories(mymedia_qt6_real_3min_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${PROJECT_SOURCE_DIR}/apps/player_qt6"
        "${PROJECT_SOURCE_DIR}/libs/engine/src"
        ${FFMPEG_INCLUDE_DIRS})
    target_link_libraries(mymedia_qt6_real_3min_tests PRIVATE
        mymedia_player_qt6_core
        mymedia_player_qt6_plugin
        mymedia::engine
        mymedia::audio_sdl
        mymedia::base
        Qt6::Test
        Qt6::Core Qt6::Gui Qt6::Qml Qt6::Quick Qt6::QuickControls2 Qt6::QuickDialogs2
        Qt6::QuickLayouts Qt6::ShaderTools Qt6::Svg
        GTest::gtest_main)
    set(_real_isolation_tests
        Hevc10BitLoop180s
        Hevc10BitStopAtEnd135s
        H2648BitZeroCopyLoop145s
        Hevc10BitLoopNoMidGrab145s
        P010GpuVsCpuSwsReferenceAccuracy)
    foreach(_real_isolation_test IN LISTS _real_isolation_tests)
        add_test(NAME mymedia_qt6_real_${_real_isolation_test}
            COMMAND mymedia_qt6_real_3min_tests --gtest_filter=MultiVideoRealIsolation.${_real_isolation_test})
        set_tests_properties(mymedia_qt6_real_${_real_isolation_test} PROPERTIES
            LABELS "real"
            RUN_SERIAL TRUE
            TIMEOUT 360
            ENVIRONMENT_MODIFICATION "${_test_env_mods}"
            ENVIRONMENT "MYMEDIA_REPRO_ARTIFACT_ROOT=${CMAKE_BINARY_DIR}/repro-final-artifacts;QT_QPA_PLATFORM=windows;QT_PLUGIN_PATH=${_qt6_plugin_dir};QML2_IMPORT_PATH=${_qt6_qml_import_path};SDL_AUDIODRIVER=dummy")
    endforeach()
endif()
