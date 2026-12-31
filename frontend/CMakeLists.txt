# The game's window and its RmlUi screens. The game links pso_frontend; on its
# own this folder builds without the SDK or any game code, as frontend_test:
#
#     cmake -S frontend -B build/frontend -A x64
#     cmake --build build/frontend --config Release
#
# or with Zig, as a guided setup would:
#
#     cmake -S frontend -B build/frontend-zig -G Ninja -DCMAKE_BUILD_TYPE=Release
#           -DCMAKE_TOOLCHAIN_FILE=cmake/zig-windows.cmake -DZIG_EXE=<zig.exe>
cmake_minimum_required(VERSION 3.20)
project(pso_frontend C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# The game's definitions are not RmlUi's, which sets the same ones itself.
set_property(DIRECTORY PROPERTY COMPILE_DEFINITIONS "")

set(EXTERN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../extern")
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

# FreeType without its optional libraries, and always this copy: RmlUi would
# otherwise search the PC for one.
foreach(_lib ZLIB BZIP2 PNG HARFBUZZ BROTLI)
    set(FT_DISABLE_${_lib} ON CACHE BOOL "" FORCE)
endforeach()
add_subdirectory("${EXTERN_DIR}/freetype" freetype EXCLUDE_FROM_ALL)
# Its version resource is only of use in a DLL, and Zig's toolchain file has no
# resource compiler: CMake would take whatever windres the PC has.
get_target_property(_ft_sources freetype SOURCES)
list(REMOVE_ITEM _ft_sources src/base/ftver.rc)
set_target_properties(freetype PROPERTIES SOURCES "${_ft_sources}")
if(NOT TARGET Freetype::Freetype)
    add_library(Freetype::Freetype ALIAS freetype)
endif()
set(CMAKE_DISABLE_FIND_PACKAGE_Freetype ON)
add_subdirectory("${EXTERN_DIR}/RmlUi" rmlui EXCLUDE_FROM_ALL)

if(WIN32)
add_library(pso_frontend STATIC
    window_win32.cpp
    frontend.cpp
    setup_run.cpp
    settings.c
    controls.c
    gamertags.c
    savesync.cpp
    ini.c
    "${EXTERN_DIR}/RmlUi/Backends/RmlUi_Platform_Win32.cpp"
    "${EXTERN_DIR}/RmlUi/Backends/RmlUi_Renderer_DX11.cpp"
)
target_include_directories(pso_frontend
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}"
    PRIVATE "${EXTERN_DIR}/RmlUi/Backends")
target_compile_definitions(pso_frontend PRIVATE _WIN32_WINNT=0x0A00 WINVER=0x0A00)
target_link_libraries(pso_frontend
    PRIVATE RmlUi::RmlUi
    PUBLIC d3d11 dxgi dxguid imm32 ole32 shell32 winmm
        $<IF:$<BOOL:${MINGW}>,xinput1_4,xinput>
        $<IF:$<BOOL:${MINGW}>,d3dcompiler_47,d3dcompiler>
)
else()
    # Linux: the same screens in an SDL2 window drawn with OpenGL 3.3
    # (window_sdl.cpp). It takes the frames and pads from the SDK's SDL side,
    # which comes with the game that links this; there is no setup program.
    find_package(SDL2 REQUIRED)
    find_package(Threads REQUIRED)
    add_library(pso_frontend STATIC
        window_sdl.cpp
        frontend.cpp
        settings.c
        controls.c
        gamertags.c
        savesync.cpp
        ini.c
        "${EXTERN_DIR}/RmlUi/Backends/RmlUi_Platform_SDL.cpp"
        "${EXTERN_DIR}/RmlUi/Backends/RmlUi_Renderer_GL3.cpp"
    )
    target_include_directories(pso_frontend
        PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}"
        PRIVATE "${EXTERN_DIR}/RmlUi/Backends"
                "${CMAKE_CURRENT_SOURCE_DIR}/../sdk/src")     # input/keyboard_sdl.h
    target_compile_definitions(pso_frontend PRIVATE RMLUI_SDL_VERSION_MAJOR=2)
    target_link_libraries(pso_frontend
        PRIVATE RmlUi::RmlUi
        PUBLIC SDL2::SDL2 Threads::Threads ${CMAKE_DL_LIBS})
endif()

# Puts the screens and fonts beside a program, on every build: editing a screen
# doesn't relink anything.
function(pso_stage_ui target)
    set(_fonts "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../extern/RmlUi/Samples/assets")
    add_custom_target(${target}_ui
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/ui" "$<TARGET_FILE_DIR:${target}>/ui"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${_fonts}/LatoLatin-Regular.ttf" "${_fonts}/LatoLatin-Bold.ttf"
                "${_fonts}/LICENSE.txt" "$<TARGET_FILE_DIR:${target}>/ui")
    add_dependencies(${target} ${target}_ui)
endfunction()

# Gives a Windows program the app's icon (art/icon.ico, from art/make_windows_icon.py).
function(pso_icon target)
    if(WIN32)
        set(_ico "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../art/icon.ico")
        set(_rc "${CMAKE_CURRENT_BINARY_DIR}/${target}_icon.rc")
        file(WRITE "${_rc}" "1 ICON \"${_ico}\"\n")
        set_source_files_properties("${_rc}" PROPERTIES OBJECT_DEPENDS "${_ico}")
        target_sources(${target} PRIVATE "${_rc}")
    endif()
endfunction()

if(WIN32 AND CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    add_executable(frontend_test WIN32 frontend_test.c)
    target_link_libraries(frontend_test PRIVATE pso_frontend)
    pso_stage_ui(frontend_test)

    # What players download (tools/package_setup.ps1)
    add_executable(phoreverx_setup WIN32 setup_main.c)
    target_link_libraries(phoreverx_setup PRIVATE pso_frontend)
    pso_stage_ui(phoreverx_setup)
    pso_icon(phoreverx_setup)
endif()
