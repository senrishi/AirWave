cmake_minimum_required(VERSION 3.18)
project(AirWaveServer LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

if(NOT WIN32)
    message(FATAL_ERROR "AirWaveServer targets Windows (build natively with MSVC or cross-compile with cmake/mingw-w64-x86_64.cmake).")
endif()

include(FetchContent)

# Fetch official libopus statically so AirWaveServer.exe is a single standalone binary.
set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_DRED OFF CACHE BOOL "" FORCE)
set(OPUS_OSCE OFF CACHE BOOL "" FORCE)
set(OPUS_FLOAT_APPROX OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
    opus
    GIT_REPOSITORY https://github.com/xiph/opus.git
    GIT_TAG v1.5.2
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(opus)

add_executable(AirWaveServer WIN32
    src/main.cpp
    src/audio_capture.cpp
    src/audio_server.cpp
    src/app_window.cpp
    src/resources.rc
)

target_include_directories(AirWaveServer PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared
    ${opus_SOURCE_DIR}/include
)

target_compile_definitions(AirWaveServer PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0A00
)

target_link_libraries(AirWaveServer PRIVATE
    opus
    ws2_32
    iphlpapi
    ole32
    uuid
    avrt
    comctl32
    shell32
    gdi32
    user32
    advapi32
)

if(MINGW)
    target_compile_options(AirWaveServer PRIVATE -O2 -Wall -Wextra -Wno-missing-field-initializers)
    target_link_options(AirWaveServer PRIVATE -static -static-libgcc -static-libstdc++ -municode)
    # Allow console output when launched with --cli from cmd/powershell
    target_link_options(AirWaveServer PRIVATE -Wl,--subsystem,windows)
elseif(MSVC)
    target_compile_options(AirWaveServer PRIVATE /O2 /W3 /EHsc /utf-8)
    target_link_options(AirWaveServer PRIVATE /MANIFEST:NO)
    # Embed our own DPI-aware + CommonControls v6 manifest
    set_property(TARGET AirWaveServer APPEND PROPERTY LINK_FLAGS "/MANIFEST:EMBED /MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/src/app.manifest")
endif()
