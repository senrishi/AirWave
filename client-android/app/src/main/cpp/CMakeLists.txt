cmake_minimum_required(VERSION 3.18)
project(airwave_client LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

include(FetchContent)

# Fetch Google Oboe (AAudio LowLatency + Exclusive wrapper)
FetchContent_Declare(
    oboe
    GIT_REPOSITORY https://github.com/google/oboe.git
    GIT_TAG 1.9.3
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(oboe)

# Fetch official libopus (matches Windows server v1.5.2)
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

add_library(airwave_client SHARED
    audio_client.cpp
    jni_bridge.cpp
)

# Shared C++20 headers from repo root
get_filename_component(SHARED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../shared" ABSOLUTE)

target_include_directories(airwave_client PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${SHARED_DIR}
    ${oboe_SOURCE_DIR}/include
    ${opus_SOURCE_DIR}/include
)

target_link_libraries(airwave_client PRIVATE
    oboe
    opus
    log
)
