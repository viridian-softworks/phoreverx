# From Nightfire-Recomp (MIT, see THIRD_PARTY_NOTICES.md), with C++ and resources (zig rc) added.
#
# Building with Zig's Clang for x86_64-windows-gnu (MinGW-w64 headers and
# runtime) instead of Visual Studio, the compiler a guided setup can bring along.
#
#     cmake -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/zig-windows.cmake -DZIG_EXE=...
#
# CMake wants each tool as a single program, so this writes a one-line .cmd
# (or, on a Linux host, a shell script) per tool (zig cc, zig c++, zig ar,
# zig ranlib) into the build folder.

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
file(MAKE_DIRECTORY "${_wrap}")
if(CMAKE_HOST_WIN32)
    # From the .cmd's own folder where it can be: cmd misreads accented letters
    # written in the file, but not those in %~dp0.
    file(RELATIVE_PATH _zig "${_wrap}" "${ZIG_EXE}")
    if(NOT IS_ABSOLUTE "${_zig}")
        set(_zig "%~dp0${_zig}")
    endif()
    file(TO_NATIVE_PATH "${_zig}" _zig)
    set(_ext ".cmd")
else()
    # Linux: zig cross-compiles to Windows natively. (Under Wine, zig.exe can't
    # lock its cache, so the Windows setup can't build there: setup-linux.sh.)
    set(_ext "")
endif()

function(_zig_tool name args)
    if(CMAKE_HOST_WIN32)
        file(WRITE "${_wrap}/zig-${name}.cmd" "@\"${_zig}\" ${args} %*\r\n")
    else()
        file(WRITE "${_wrap}/zig-${name}" "#!/bin/sh\nexec \"${ZIG_EXE}\" ${args} \"$@\"\n")
        file(CHMOD "${_wrap}/zig-${name}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
             GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
    endif()
endfunction()
_zig_tool(cc     "cc -target x86_64-windows-gnu")
_zig_tool(cxx    "c++ -target x86_64-windows-gnu")
_zig_tool(ar     "ar")
_zig_tool(ranlib "ranlib")
_zig_tool(rc     "rc")

set(CMAKE_C_COMPILER "${_wrap}/zig-cc${_ext}")
set(CMAKE_C_COMPILER_TARGET x86_64-windows-gnu)
set(CMAKE_CXX_COMPILER "${_wrap}/zig-cxx${_ext}")
set(CMAKE_CXX_COMPILER_TARGET x86_64-windows-gnu)
set(CMAKE_AR     "${_wrap}/zig-ar${_ext}"     CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB "${_wrap}/zig-ranlib${_ext}" CACHE FILEPATH "" FORCE)
set(CMAKE_RC_COMPILER "${_wrap}/zig-rc${_ext}")
