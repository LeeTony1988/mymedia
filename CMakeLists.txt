cmake_minimum_required(VERSION 3.28)

project(mymedia VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_EXTENSIONS OFF)

option(MYMEDIA_BUILD_SHARED "Build mymedia libraries as shared DLLs" ON)
option(MYMEDIA_BUILD_SDL_PLAYER "Build SDL2 prototype player" ON)
option(MYMEDIA_BUILD_QT6_PLAYER "Build Qt6 QML player (planned in M4)" OFF)
option(MYMEDIA_BUILD_PROTOCOL "Build optional protocol module (planned in M7)" OFF)
option(MYMEDIA_BUILD_TESTS "Build GoogleTest unit tests" ON)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake")

# Resolve spdlog once for all targets (handles MinGW + MSVC .lib fallback cleanly).
include(ResolveSpdlog)

# Modular library layer (populated incrementally from M1/M3 onward).
add_subdirectory(libs)

if(MYMEDIA_BUILD_SDL_PLAYER)
    add_subdirectory(apps/player_sdl)
endif()

if(MYMEDIA_BUILD_QT6_PLAYER)
    if(EXISTS "${CMAKE_SOURCE_DIR}/apps/player_qt6/CMakeLists.txt")
        find_package(Qt6 6.7 REQUIRED COMPONENTS Core Gui Qml Quick QuickControls2 ShaderTools)
        add_subdirectory(apps/player_qt6)
    else()
        message(STATUS "MYMEDIA_BUILD_QT6_PLAYER is ON, but apps/player_qt6 is not initialized yet (planned for M4).")
    endif()
endif()

if(MYMEDIA_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
