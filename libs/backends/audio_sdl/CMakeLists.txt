find_package(SDL2 2.0.18 CONFIG REQUIRED)

mymedia_library(audio_sdl
    src/sdl_audio_output.cpp
    src/sdl_audio_device.cpp)
target_compile_definitions(mymedia_audio_sdl PUBLIC SDL_MAIN_HANDLED)
target_link_libraries(mymedia_audio_sdl PUBLIC mymedia::engine mymedia::base SDL2::SDL2)
target_include_directories(mymedia_audio_sdl PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
