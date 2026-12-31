set(CMAKE_AUTOMOC ON)
find_package(Qt6GuiPrivate REQUIRED)
find_package(SDL2 2.0.18 CONFIG REQUIRED)

qt_add_library(mymedia_player_qt6_core STATIC
    app_config_store.cpp app_config_store.h
    cli_options.cpp cli_options.h
    i18n_manager.cpp i18n_manager.h
    pane_object.cpp pane_object.h player_keys.h
    pane_session.cpp pane_session.h
    pane_metrics.cpp pane_video.cpp
    device_recovery_controller.cpp device_recovery_controller.h
    playlist_model.cpp playlist_model.h
    system_fonts.cpp system_fonts.h
    video_geometry.cpp video_geometry.h
    video_item.cpp video_item.h video_item_renderer.cpp
    d3d11_frame_importer.cpp d3d11_frame_importer.h
    host_d3d11.cpp host_d3d11.h d3d11_adapter.h
    vsync_scheduler.cpp vsync_scheduler.h
    multi_pane_controller.cpp multi_pane_controller.h
)
target_include_directories(mymedia_player_qt6_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(mymedia_player_qt6_core
    PUBLIC
        mymedia::engine mymedia::audio_sdl mymedia::base
        Qt6::Core Qt6::Gui Qt6::Qml Qt6::Quick
        Qt6::QuickControls2 Qt6::QuickDialogs2 Qt6::QuickLayouts
        Qt6::ShaderTools Qt6::Svg
)
# Only the QRhi implementation needs version-specific private headers.
set_property(SOURCE video_item_renderer.cpp d3d11_frame_importer.cpp APPEND PROPERTY INCLUDE_DIRECTORIES
    "$<TARGET_PROPERTY:Qt6::GuiPrivate,INTERFACE_INCLUDE_DIRECTORIES>")
if(MYMEDIA_BUILD_PROTOCOL)
    target_link_libraries(mymedia_player_qt6_core PUBLIC mymedia::protocol)
    target_compile_definitions(mymedia_player_qt6_core PUBLIC MYMEDIA_HAS_PROTOCOL=1)
else()
    target_compile_definitions(mymedia_player_qt6_core PUBLIC MYMEDIA_HAS_PROTOCOL=0)
endif()
if(WIN32)
    target_link_libraries(mymedia_player_qt6_core PRIVATE d3d11 dxgi)
endif()

set_source_files_properties(qml/Theme.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
qt_add_qml_module(mymedia_player_qt6_core
    URI MyMedia.Player
    VERSION 1.0
    OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/MyMedia/Player"
    CLASS_NAME MyMediaPlayerPlugin
    PLUGIN_TARGET mymedia_player_qt6_plugin
    QML_FILES
        qml/Theme.qml
        qml/Main.qml
        qml/LocalFileDialog.qml
        qml/TitleBar.qml
        qml/MultiPaneStage.qml
        qml/OpenStreamDialog.qml
        qml/ConcurrencyConsole.qml
        qml/ControlBar.qml
        qml/PlaylistDrawer.qml
        qml/ToolsPopup.qml
        qml/FontSettingsPopup.qml
        qml/ShortcutsPopup.qml
        qml/StageContextMenu.qml
        qml/ResizeHandles.qml
        qml/components/CinemaButton.qml
        qml/components/CinemaSlider.qml
        qml/components/CinemaTextField.qml
        qml/components/CinemaMenuItem.qml
        qml/components/CinemaMenuSeparator.qml
        qml/components/PauseHudBadge.qml
        qml/components/WelcomeCard.qml
        qml/components/AudioCard.qml
        qml/components/OsdPanel.qml
        qml/components/SegmentBar.qml
        qml/components/StreamInput.qml
    RESOURCES
        resources/imgs/add.svg
        resources/imgs/check.svg
        resources/imgs/close.svg
        resources/imgs/emblem.svg
        resources/imgs/exit.svg
        resources/imgs/folder.svg
        resources/imgs/font.svg
        resources/imgs/fullscreen.svg
        resources/imgs/high.svg
        resources/imgs/keyboard.svg
        resources/imgs/language.svg
        resources/imgs/loop.svg
        resources/imgs/low.svg
        resources/imgs/maximize.svg
        resources/imgs/minimize.svg
        resources/imgs/mute.svg
        resources/imgs/next.svg
        resources/imgs/pause.svg
        resources/imgs/pin.svg
        resources/imgs/play.svg
        resources/imgs/playlist.svg
        resources/imgs/prev.svg
        resources/imgs/restore.svg
        resources/imgs/stats.svg
        resources/imgs/stop.svg
        resources/imgs/trash.svg
)

qt6_add_shaders(mymedia_player_qt6_core "player_qt6_shaders"
    PREFIX "/"
    GLSL "330,150"
    HLSL 50
    FILES shaders/video.vert shaders/yuv420p.frag shaders/nv12.frag shaders/p010.frag shaders/bgra.frag
)

qt6_add_translation(_translations "${CMAKE_CURRENT_SOURCE_DIR}/translations/player_qt6_zh_CN.ts")
qt6_add_resources(mymedia_player_qt6_core "player_qt6_translations"
    PREFIX "/translations"
    BASE "${CMAKE_CURRENT_BINARY_DIR}"
    FILES ${_translations}
)

qt_add_executable(mymedia_player_qt6 main.cpp)
target_link_libraries(mymedia_player_qt6 PRIVATE mymedia_player_qt6_core mymedia_player_qt6_plugin SDL2::SDL2)

if(WIN32)
    get_filename_component(_qt_prefix "${Qt6_DIR}/../../.." ABSOLUTE)
    if(MINGW)
        get_filename_component(_mingw_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
    endif()
    if(FFMPEG_ROOT)
        set(_ffmpeg_bin "${FFMPEG_ROOT}/bin")
    else()
        get_filename_component(_ffmpeg_lib "${FFMPEG_avutil_LIBRARY}" DIRECTORY)
        get_filename_component(_ffmpeg_bin "${_ffmpeg_lib}/../bin" ABSOLUTE)
    endif()
    set(_deploy_script "${CMAKE_CURRENT_SOURCE_DIR}/deploy_qt6_player.cmake")
    if(MYMEDIA_BUILD_PROTOCOL)
        set(_protocol_dll_arg "-DPROTOCOL_DLL=$<TARGET_FILE:mymedia_protocol>")
    else()
        set(_protocol_dll_arg "-DPROTOCOL_DLL=")
    endif()
    set_property(TARGET mymedia_player_qt6 APPEND PROPERTY LINK_DEPENDS "${_deploy_script}")
    add_custom_command(TARGET mymedia_player_qt6 POST_BUILD
        COMMAND "${CMAKE_COMMAND}"
            "-DQT_BIN=${_qt_prefix}/bin"
            "-DQT_CORE=$<TARGET_FILE_NAME:Qt6::Core>"
            "-DEXECUTABLE=$<TARGET_FILE:mymedia_player_qt6>"
            "-DQML_DIR=${CMAKE_CURRENT_SOURCE_DIR}/qml"
            "-DQM_FILE=${_translations}"
            "-DFFMPEG_BIN=${_ffmpeg_bin}"
            "-DMINGW_BIN=${_mingw_bin}"
            "-DSDL_DLL=$<TARGET_FILE:SDL2::SDL2>"
            "-DSHARED=${MYMEDIA_BUILD_SHARED}"
            "-DBASE_DLL=$<TARGET_FILE:mymedia_base>"
            "-DENGINE_DLL=$<TARGET_FILE:mymedia_engine>"
            "-DAUDIO_DLL=$<TARGET_FILE:mymedia_audio_sdl>"
            "${_protocol_dll_arg}"
            -P "${_deploy_script}"
        COMMENT "Deploying standalone Qt Quick player"
        VERBATIM
    )
endif()
