cmake_minimum_required(VERSION 3.20)
project(unturned_arm64_native VERSION 0.4.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

find_package(OpenSSL REQUIRED)
find_package(Protobuf REQUIRED)
find_package(Threads REQUIRED)

# Pull libsteamcore from a local checkout (-DSTEAMCORE_DIR=...) or directly from steamcmd-arm64 on GitHub
set(STEAMCORE_DIR "" CACHE PATH "Optional local path to steamcmd-arm64 repository")
set(STEAMCMD_BUILD_CLI OFF CACHE BOOL "Skip steamcmd CLI when building libsteam_api.so" FORCE)
if(STEAMCORE_DIR AND EXISTS "${STEAMCORE_DIR}/CMakeLists.txt")
    add_subdirectory("${STEAMCORE_DIR}" "${CMAKE_BINARY_DIR}/steamcore")
else()
    include(FetchContent)
    FetchContent_Declare(
        steamcmd_arm64
        GIT_REPOSITORY https://github.com/4yellowflash/steamcmd-arm64.git
        GIT_TAG main
    )
    FetchContent_MakeAvailable(steamcmd_arm64)
endif()

set(GNS_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/GameNetworkingSockets" CACHE PATH "Path to ValveSoftware/GameNetworkingSockets")
set(GNS_LIB "${GNS_ROOT}/build/src/libGameNetworkingSockets_s.a")
if(NOT EXISTS "${GNS_LIB}")
    message(FATAL_ERROR
        "GameNetworkingSockets static library not found at: ${GNS_LIB}\n"
        "Clone and build ValveSoftware/GameNetworkingSockets into third_party/GameNetworkingSockets "
        "(with patches/gamenetworkingsockets-arm64-server.patch applied and -DENABLE_ICE=ON -DUSE_STEAMWEBRTC=OFF) — see README.md.")
endif()

add_library(steam_api SHARED
    src/steamapi/steam_api.cpp
)

set_target_properties(steam_api PROPERTIES
    OUTPUT_NAME "steam_api"
    PREFIX "lib"
    CXX_VISIBILITY_PRESET default
)

target_include_directories(steam_api PRIVATE
    ${GNS_ROOT}/include
)

target_link_libraries(steam_api PRIVATE
    steamcore
    -Wl,--whole-archive ${GNS_LIB} -Wl,--no-whole-archive
    ${Protobuf_LIBRARIES}
    OpenSSL::SSL
    OpenSSL::Crypto
    Threads::Threads
)

target_compile_options(steam_api PRIVATE -Wall -Wextra -Wno-unused-parameter)
