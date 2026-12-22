cmake_minimum_required(VERSION 3.24)

if(POLICY CMP0091)
    cmake_policy(SET CMP0091 NEW)
endif()
if(NOT DEFINED CMAKE_POLICY_VERSION_MINIMUM)
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
endif()

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

project(AetherStreamHost LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
    message(FATAL_ERROR "AetherStreamHost targets Windows (MSVC).")
endif()

include(FetchContent)

# 1. libopus (static, low-delay audio codec)
set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
set(OPUS_STATIC_RUNTIME ON CACHE BOOL "" FORCE)
set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
    opus
    GIT_REPOSITORY https://github.com/xiph/opus.git
    GIT_TAG        v1.5.2
    GIT_SHALLOW    TRUE
)

# 2. Monocypher 4.0.2 (X25519 + RFC 8439 ChaCha20-Poly1305)
FetchContent_Declare(
    monocypher
    GIT_REPOSITORY https://github.com/LoupVaillant/Monocypher.git
    GIT_TAG        4.0.2
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  _none
)

# 3. ViGEmClient (static client library for virtual Xbox 360 gamepad via ViGEmBus)
set(ViGEmClient_DLL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    ViGEmClient
    GIT_REPOSITORY https://github.com/nefarius/ViGEmClient.git
    GIT_TAG        master
    GIT_SHALLOW    TRUE
)

FetchContent_MakeAvailable(opus monocypher ViGEmClient)

add_library(monocypher STATIC
    "${monocypher_SOURCE_DIR}/src/monocypher.c"
)
target_include_directories(monocypher PUBLIC "${monocypher_SOURCE_DIR}/src")
if(MSVC)
    target_compile_options(monocypher PRIVATE /W2)
endif()

# Shared core library (testable via CTest without launching GUI)
add_library(aether_core STATIC
    src/config.cpp
    src/crypto_session.cpp
    src/stun_client.cpp
    src/ws_signaling.cpp
)
target_include_directories(aether_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/../protocol"
)
target_compile_definitions(aether_core PUBLIC
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _WIN32_WINNT=0x0A00
)
target_link_libraries(aether_core PUBLIC
    monocypher
    bcrypt
    ws2_32
    iphlpapi
    winhttp
    advapi32
)
if(MSVC)
    target_compile_options(aether_core PRIVATE /W3 /permissive- /utf-8 /EHsc)
endif()

# Main Windows Host executable
add_executable(AetherStreamHost WIN32
    src/main.cpp
    src/capture_dxgi.cpp
    src/encoder_mf.cpp
    src/audio_wasapi.cpp
    src/input_injector.cpp
    src/transport_udp.cpp
    src/streaming_server.cpp
    src/tray_ui.cpp
)

target_link_libraries(AetherStreamHost PRIVATE
    aether_core
    opus
    ViGEmClient::ViGEmClient
    d3d11
    dxgi
    mfplat
    mfuuid
    mf
    mfreadwrite
    ole32
    uuid
    avrt
    comctl32
    shell32
    gdi32
    user32
    setupapi
    wmcodecdspuuid
    strmiids
    winmm
)

if(MSVC)
    target_compile_options(AetherStreamHost PRIVATE /W3 /permissive- /utf-8 /EHsc)
endif()

# Unit tests (RFC 8439 ChaCha20-Poly1305, X25519, HKDF, protocol structs, replay window)
include(CTest)
if(BUILD_TESTING)
    add_executable(aether_protocol_crypto_test
        tests/protocol_crypto_test.cpp
    )
    target_link_libraries(aether_protocol_crypto_test PRIVATE aether_core)
    if(MSVC)
        target_compile_options(aether_protocol_crypto_test PRIVATE /W3 /permissive- /utf-8 /EHsc)
    endif()
    add_test(NAME ProtocolCryptoTest COMMAND aether_protocol_crypto_test)
endif()
