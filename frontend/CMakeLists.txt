# The RmlUi frontend, on its own: builds without the SDK or any game code.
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
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

set(EXTERN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../extern")
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

# FreeType without its optional libraries, and always this copy: RmlUi would
# otherwise search the PC for one.
foreach(_lib ZLIB BZIP2 PNG HARFBUZZ BROTLI)
    set(FT_DISABLE_${_lib} ON CACHE BOOL "" FORCE)
endforeach()
add_subdirectory("${EXTERN_DIR}/freetype" freetype EXCLUDE_FROM_ALL)
if(NOT TARGET Freetype::Freetype)
    add_library(Freetype::Freetype ALIAS freetype)
endif()
set(CMAKE_DISABLE_FIND_PACKAGE_Freetype ON)
add_subdirectory("${EXTERN_DIR}/RmlUi" rmlui EXCLUDE_FROM_ALL)

add_executable(frontend_test WIN32
    frontend_test.cpp
    "${EXTERN_DIR}/RmlUi/Backends/RmlUi_Platform_Win32.cpp"
    "${EXTERN_DIR}/RmlUi/Backends/RmlUi_Renderer_DX11.cpp"
)
target_include_directories(frontend_test PRIVATE "${EXTERN_DIR}/RmlUi/Backends")
target_compile_definitions(frontend_test PRIVATE _WIN32_WINNT=0x0A00 WINVER=0x0A00)
target_link_libraries(frontend_test PRIVATE
    RmlUi::RmlUi d3d11 dxgi dxguid imm32
    $<IF:$<BOOL:${MINGW}>,xinput1_4,xinput>
    $<IF:$<BOOL:${MINGW}>,d3dcompiler_47,d3dcompiler>
)

# The screens and fonts go beside the exe.
set(FONT_DIR "${EXTERN_DIR}/RmlUi/Samples/assets")
add_custom_command(TARGET frontend_test POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/ui" "$<TARGET_FILE_DIR:frontend_test>/ui"
    COMMAND ${CMAKE_COMMAND} -E copy
            "${FONT_DIR}/LatoLatin-Regular.ttf" "${FONT_DIR}/LatoLatin-Bold.ttf"
            "${FONT_DIR}/LICENSE.txt" "$<TARGET_FILE_DIR:frontend_test>/ui"
)
