# Rooms: co-op by a room code (rooms.h). The game links pso_rooms; on its own
# this folder builds rooms_test:
#
#     cmake -S rooms -B build/rooms -A x64
#     cmake --build build/rooms --config Release
cmake_minimum_required(VERSION 3.20)
project(pso_rooms C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# The game's definitions are not the libraries', which set the same ones themselves.
set_property(DIRECTORY PROPERTY COMPILE_DEFINITIONS "")

set(EXTERN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../extern")
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

# Mbed TLS, with the types libdatachannel's DTLS code needs. The same on every
# system, so that OpenSSL doesn't have to be there on Windows.
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(MBEDTLS_USER_CONFIG_FILE "${CMAKE_CURRENT_SOURCE_DIR}/mbedtls_user_config.h" CACHE STRING "" FORCE)
add_subdirectory("${EXTERN_DIR}/mbedtls" mbedtls EXCLUDE_FROM_ALL)
# Imported, or libdatachannel's install rules want it installed as well
add_library(MbedTLS::MbedTLS INTERFACE IMPORTED GLOBAL)
target_link_libraries(MbedTLS::MbedTLS INTERFACE mbedtls mbedx509 mbedcrypto)

# libdatachannel: data channels and WebSockets, without audio and video
set(USE_MBEDTLS ON CACHE BOOL "" FORCE)
set(NO_MEDIA ON CACHE BOOL "" FORCE)
set(NO_EXAMPLES ON CACHE BOOL "" FORCE)
set(NO_TESTS ON CACHE BOOL "" FORCE)
add_subdirectory("${EXTERN_DIR}/libdatachannel" libdatachannel EXCLUDE_FROM_ALL)
if(MINGW)
    # Its NOMINMAX also takes min and max from usrsctp, which is C and counts on them.
    target_compile_options(usrsctp PRIVATE -UNOMINMAX)
endif()

add_library(pso_rooms STATIC rooms.cpp)
target_include_directories(pso_rooms PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}"
                           PRIVATE "${EXTERN_DIR}/libdatachannel/deps/json/single_include")
target_link_libraries(pso_rooms PRIVATE datachannel-static MbedTLS::MbedTLS)
if(WIN32)
    target_sources(pso_rooms PRIVATE server_win32.cpp)
    target_compile_definitions(pso_rooms PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00 WINVER=0x0A00)
    target_link_libraries(pso_rooms PRIVATE ws2_32 winhttp)
else()
    target_sources(pso_rooms PRIVATE server_none.cpp)
endif()

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    add_executable(rooms_test rooms_test.c)
    target_link_libraries(rooms_test PRIVATE pso_rooms)
    set_target_properties(rooms_test PROPERTIES LINKER_LANGUAGE CXX)
endif()
