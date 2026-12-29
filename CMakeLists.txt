cmake_minimum_required(VERSION 3.28)

project(mymedia VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_EXTENSIONS OFF)

option(MYMEDIA_BUILD_SHARED "Build mymedia libraries as shared DLLs" ON)
option(MYMEDIA_BUILD_QT6_PLAYER "Build Qt6 QML player" ON)
option(MYMEDIA_BUILD_PROTOCOL "Build optional protocol module" OFF)
option(MYMEDIA_BUILD_TESTS "Build GoogleTest unit tests" ON)

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

add_compile_options($<$<CXX_COMPILER_ID:MSVC>:/utf-8>)

# Resolve spdlog once for all targets (handles MinGW + MSVC .lib fallback cleanly).
include(ResolveSpdlog)

# Modular library layer (populated incrementally from M1/M3 onward).
add_subdirectory(libs)

if(MYMEDIA_BUILD_QT6_PLAYER)
    if(NOT EXISTS "${PROJECT_SOURCE_DIR}/apps/player_qt6/CMakeLists.txt")
        message(FATAL_ERROR "MYMEDIA_BUILD_QT6_PLAYER is ON but apps/player_qt6/CMakeLists.txt is missing")
    endif()
    find_package(Qt6 6.9 REQUIRED COMPONENTS Core Gui Qml Quick QuickControls2 QuickDialogs2 QuickLayouts ShaderTools LinguistTools Svg)
    qt_policy(SET QTP0001 NEW)
    if(Qt6_VERSION VERSION_GREATER_EQUAL 6.8)
        qt_policy(SET QTP0004 NEW)
    endif()
    add_subdirectory(apps/player_qt6)
endif()

if(MYMEDIA_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
