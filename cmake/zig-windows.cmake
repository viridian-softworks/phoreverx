# From Nightfire-Recomp (MIT, see THIRD_PARTY_NOTICES.md), with C++ added.
#
# Building with Zig's Clang for x86_64-windows-gnu (MinGW-w64 headers and
# runtime) instead of Visual Studio, the compiler a guided setup can bring along.
#
#     cmake -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/zig-windows.cmake -DZIG_EXE=...
#
# CMake wants each tool as a single program, so this writes a one-line .cmd
# per tool (zig cc, zig c++, zig ar, zig ranlib) into the build folder.

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

if(NOT ZIG_EXE)
    set(ZIG_EXE "$ENV{ZIG_EXE}")
endif()
if(NOT EXISTS "${ZIG_EXE}")
    message(FATAL_ERROR "zig-windows.cmake: ZIG_EXE does not name zig.exe (got '${ZIG_EXE}')")
endif()
# Passed on to try_compile's own configure runs.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES ZIG_EXE)

set(_wrap "${CMAKE_BINARY_DIR}/zig-wrap")
# From the .cmd's own folder where it can be: cmd misreads accented letters
# written in the file, but not those in %~dp0.
file(RELATIVE_PATH _zig "${_wrap}" "${ZIG_EXE}")
if(NOT IS_ABSOLUTE "${_zig}")
    set(_zig "%~dp0${_zig}")
endif()
file(TO_NATIVE_PATH "${_zig}" _zig)
file(MAKE_DIRECTORY "${_wrap}")
file(WRITE "${_wrap}/zig-cc.cmd"     "@\"${_zig}\" cc -target x86_64-windows-gnu %*\r\n")
file(WRITE "${_wrap}/zig-cxx.cmd"    "@\"${_zig}\" c++ -target x86_64-windows-gnu %*\r\n")
file(WRITE "${_wrap}/zig-ar.cmd"     "@\"${_zig}\" ar %*\r\n")
file(WRITE "${_wrap}/zig-ranlib.cmd" "@\"${_zig}\" ranlib %*\r\n")

set(CMAKE_C_COMPILER "${_wrap}/zig-cc.cmd")
set(CMAKE_C_COMPILER_TARGET x86_64-windows-gnu)
set(CMAKE_CXX_COMPILER "${_wrap}/zig-cxx.cmd")
set(CMAKE_CXX_COMPILER_TARGET x86_64-windows-gnu)
set(CMAKE_AR     "${_wrap}/zig-ar.cmd"     CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB "${_wrap}/zig-ranlib.cmd" CACHE FILEPATH "" FORCE)
