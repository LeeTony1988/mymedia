find_package(SDL2 2.0.18 CONFIG REQUIRED)

add_library(mymedia_player_sdl_core STATIC
    sdl_audio_output.cpp
    sdl_video_renderer.cpp)
target_include_directories(mymedia_player_sdl_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(mymedia_player_sdl_core PUBLIC SDL_MAIN_HANDLED)
target_link_libraries(mymedia_player_sdl_core PUBLIC
    mymedia::engine mymedia::base SDL2::SDL2)

add_executable(mymedia_player_sdl
    main.cpp)
target_link_libraries(mymedia_player_sdl PRIVATE mymedia_player_sdl_core)

if(WIN32)
    # The engine needs the runtime binaries even when built into a static archive.
    set(_ffmpeg_bin "${FFMPEG_ROOT}/bin")
    if(NOT FFMPEG_ROOT OR NOT IS_DIRECTORY "${_ffmpeg_bin}")
        get_filename_component(_ffmpeg_lib_dir "${FFMPEG_avutil_LIBRARY}" DIRECTORY)
        set(_ffmpeg_bin "${_ffmpeg_lib_dir}/../bin")
    endif()
    file(GLOB _runtime_dlls "${_ffmpeg_bin}/*.dll")
    list(FILTER _runtime_dlls EXCLUDE REGEX "SDL2[.]dll$")
    list(APPEND _runtime_dlls "$<TARGET_FILE:SDL2::SDL2>")
    if(MYMEDIA_BUILD_SHARED)
        foreach(module IN ITEMS base engine)
            list(APPEND _runtime_dlls "$<TARGET_FILE:mymedia_${module}>")
        endforeach()
    endif()
    if(MINGW)
        get_filename_component(_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
        file(GLOB _compiler_dlls "${_bin}/libgcc_s_*.dll" "${_bin}/libstdc++-6.dll" "${_bin}/libwinpthread-1.dll")
        list(APPEND _runtime_dlls ${_compiler_dlls})
    endif()
    add_custom_command(TARGET mymedia_player_sdl POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_runtime_dlls} "$<TARGET_FILE_DIR:mymedia_player_sdl>"
        COMMENT "Copying runtime DLLs for mymedia_player_sdl" VERBATIM)
endif()
