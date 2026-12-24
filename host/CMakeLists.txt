cmake_minimum_required(VERSION 3.21)
if(POLICY CMP0091)
    cmake_policy(SET CMP0091 NEW)
endif()
if(WIN32)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>" CACHE STRING "" FORCE)
endif()
project(campusdesk_host VERSION 1.0.0 LANGUAGES C CXX)

if(NOT WIN32)
    message(FATAL_ERROR "CampusDesk host is Windows-only")
endif()

if(MSVC)
    add_compile_definitions(_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR)
endif()

set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)

# ---------------------------------------------------------------------------
# nlohmann/json
# ---------------------------------------------------------------------------
set(JSON_BuildTests OFF CACHE INTERNAL "")
set(JSON_Install OFF CACHE INTERNAL "")
FetchContent_Declare(json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG v3.11.3
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(json)

# ---------------------------------------------------------------------------
# MbedTLS (crypto / DTLS backend for libdatachannel + libsrtp)
# ---------------------------------------------------------------------------
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)
set(DISABLE_PACKAGE_CONFIG_AND_INSTALL ON CACHE BOOL "" FORCE)
set(MBEDTLS_AS_SUBPROJECT ON CACHE BOOL "" FORCE)
set(MBEDTLS_USER_CONFIG_FILE "${CMAKE_CURRENT_SOURCE_DIR}/cmake/mbedtls_user_config.h"
    CACHE FILEPATH "" FORCE)

FetchContent_Declare(mbedtls
    GIT_REPOSITORY https://github.com/Mbed-TLS/mbedtls.git
    # 3.6.5+ reassembles fragmented DTLS 1.2 ClientHello (Chrome/Edge PQC).
    GIT_TAG v3.6.8
    GIT_SHALLOW TRUE
    GIT_SUBMODULES_RECURSE TRUE
    GIT_PROGRESS TRUE
)
FetchContent_MakeAvailable(mbedtls)

# Expose the MbedTLS::MbedTLS / MbedCrypto / MbedX509 imported-target names that
# libdatachannel's CMake and its bundled libsrtp expect. They must be real
# IMPORTED targets (not ALIAS targets), because libdatachannel's FindMbedTLS
# module calls set_property() on MbedTLS::MbedTLS, which CMake rejects for
# ALIAS targets.
if(TARGET mbedtls AND NOT TARGET MbedTLS::MbedTLS)
    add_library(MbedTLS::MbedCrypto INTERFACE IMPORTED GLOBAL)
    set_property(TARGET MbedTLS::MbedCrypto PROPERTY INTERFACE_LINK_LIBRARIES mbedcrypto)
    set_property(TARGET MbedTLS::MbedCrypto PROPERTY INTERFACE_INCLUDE_DIRECTORIES
        "${mbedtls_SOURCE_DIR}/include")

    add_library(MbedTLS::MbedX509 INTERFACE IMPORTED GLOBAL)
    # Carry mbedtls here too: FindMbedTLS overwrites MbedTLS::MbedTLS's
    # INTERFACE_LINK_LIBRARIES with MbedCrypto + MbedX509.
    set_property(TARGET MbedTLS::MbedX509 PROPERTY INTERFACE_LINK_LIBRARIES
        mbedx509 mbedtls mbedcrypto)
    set_property(TARGET MbedTLS::MbedX509 PROPERTY INTERFACE_INCLUDE_DIRECTORIES
        "${mbedtls_SOURCE_DIR}/include")

    add_library(MbedTLS::MbedTLS INTERFACE IMPORTED GLOBAL)
    set_property(TARGET MbedTLS::MbedTLS PROPERTY INTERFACE_LINK_LIBRARIES
        mbedtls mbedx509 mbedcrypto)
    set_property(TARGET MbedTLS::MbedTLS PROPERTY INTERFACE_INCLUDE_DIRECTORIES
        "${mbedtls_SOURCE_DIR}/include")
endif()

# libsrtp (built inside libdatachannel) locates MbedTLS through
# FindMbedTLS.cmake using these cache variables. Point it at the targets we
# just built.
set(MbedTLS_INCLUDE_DIR "${mbedtls_SOURCE_DIR}/include" CACHE PATH "" FORCE)
set(MbedTLS_LIBRARY "mbedtls" CACHE STRING "" FORCE)
set(MbedCrypto_LIBRARY "mbedcrypto" CACHE STRING "" FORCE)
set(MbedX509_LIBRARY "mbedx509" CACHE STRING "" FORCE)

# ---------------------------------------------------------------------------
# libdatachannel (WebSocket signaling + WebRTC media/data channels)
# ---------------------------------------------------------------------------
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_DEPS_LIBS OFF CACHE BOOL "" FORCE)
set(USE_MBEDTLS ON CACHE BOOL "" FORCE)
set(USE_GNUTLS OFF CACHE BOOL "" FORCE)
set(USE_NICE OFF CACHE BOOL "" FORCE)
set(NO_WEBSOCKET OFF CACHE BOOL "" FORCE)
set(NO_MEDIA OFF CACHE BOOL "" FORCE)
set(NO_EXAMPLES ON CACHE BOOL "" FORCE)
set(NO_TESTS ON CACHE BOOL "" FORCE)
set(WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
set(PREFER_SYSTEM_LIB OFF CACHE BOOL "" FORCE)
set(USE_SYSTEM_SRTP OFF CACHE BOOL "" FORCE)
set(USE_SYSTEM_JUICE OFF CACHE BOOL "" FORCE)
set(USE_SYSTEM_USRSCTP OFF CACHE BOOL "" FORCE)
set(USE_SYSTEM_PLOG OFF CACHE BOOL "" FORCE)
set(USE_SYSTEM_JSON OFF CACHE BOOL "" FORCE)
set(ENABLE_MBEDTLS ON CACHE BOOL "" FORCE)

FetchContent_Declare(libdatachannel
    GIT_REPOSITORY https://github.com/paullouisageneau/libdatachannel.git
    GIT_TAG v0.22.6
    GIT_SHALLOW TRUE
    GIT_SUBMODULES_RECURSE TRUE
    GIT_PROGRESS TRUE
)
FetchContent_MakeAvailable(libdatachannel)

set(LDC_SOURCE_DIR "${libdatachannel_SOURCE_DIR}")
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/patch_libdatachannel.cmake")

# ---------------------------------------------------------------------------
# CampusDesk Host executable
# ---------------------------------------------------------------------------
add_executable(campusdesk_host
    src/main.cpp
    src/capture/dxgi_capture.cpp
    src/encode/mf_encoder.cpp
    src/input/win_input.cpp
    src/rtc/rtc_session.cpp
    src/transfer/file_transfer.cpp
    src/ui/tray_icon.cpp
)

target_compile_features(campusdesk_host PRIVATE cxx_std_20)
target_include_directories(campusdesk_host PRIVATE src)

if(MSVC)
    target_compile_options(campusdesk_host PRIVATE /utf-8 /W3)
    target_compile_definitions(campusdesk_host PRIVATE
        _WIN32_WINNT=0x0A00
        WINVER=0x0A00
        UNICODE
        _UNICODE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
    )
endif()

target_link_libraries(campusdesk_host PRIVATE
    datachannel
    nlohmann_json::nlohmann_json
    d3d11
    dxgi
    gdi32
    winmm
    mfplat
    mfuuid
    mf
    mfreadwrite
    evr
    strmiids
    ws2_32
    shell32
    user32
    ole32
    windowscodecs
    bcrypt
    crypt32
)

set_target_properties(campusdesk_host PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    OUTPUT_NAME "campusdesk_host"
)
