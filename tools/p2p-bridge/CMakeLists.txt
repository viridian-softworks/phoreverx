# p2p_bridge: prototype that carries PSO's TCP connections over WebRTC data channels.
# Standalone; not part of the pso_recomp build. Sources for libdatachannel and Mbed TLS come
# from fetch_deps.ps1 (private\p2p-deps\src, gitignored).
cmake_minimum_required(VERSION 3.20)
project(p2p_bridge C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(P2P_DEPS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../private/p2p-deps/src" CACHE PATH
    "Folder holding the libdatachannel and mbedtls checkouts")

# Mbed TLS 3.6 with DTLS-SRTP enabled (libdatachannel's DTLS code needs its types).
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(MBEDTLS_USER_CONFIG_FILE "${CMAKE_CURRENT_SOURCE_DIR}/mbedtls_user_config.h" CACHE STRING "" FORCE)
add_subdirectory(${P2P_DEPS_DIR}/mbedtls ${CMAKE_BINARY_DIR}/mbedtls EXCLUDE_FROM_ALL)
add_library(p2p_mbedtls INTERFACE)
target_link_libraries(p2p_mbedtls INTERFACE mbedtls mbedx509 mbedcrypto)
add_library(MbedTLS::MbedTLS ALIAS p2p_mbedtls)

set(USE_MBEDTLS ON CACHE BOOL "" FORCE)
set(NO_MEDIA ON CACHE BOOL "" FORCE)
set(NO_EXAMPLES ON CACHE BOOL "" FORCE)
set(NO_TESTS ON CACHE BOOL "" FORCE)
add_subdirectory(${P2P_DEPS_DIR}/libdatachannel ${CMAKE_BINARY_DIR}/libdatachannel EXCLUDE_FROM_ALL)

add_executable(p2p_bridge p2p_bridge.cpp)
target_include_directories(p2p_bridge PRIVATE ${P2P_DEPS_DIR}/libdatachannel/deps/json/single_include)
target_link_libraries(p2p_bridge PRIVATE datachannel-static ws2_32)
