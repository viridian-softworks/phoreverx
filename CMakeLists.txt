cmake_minimum_required(VERSION 3.20)

# ============================================================================
# YOUR_GAME_NAME - Static Recompilation
#
# Copy this template to your game project root and customize:
#   1. Change the project name below
#   2. Set XBOXRECOMP_DIR to where you cloned xboxrecomp
#   3. Adjust source file lists as you add game-specific code
#   4. Add any game-specific compile definitions or link libraries
# ============================================================================

project(pso_recomp C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# GCC 16 folds volatile loads and stores into ALU instructions (and, add, not
# with a memory operand). The trapped-MMIO decoder on Linux
# (sdk/src/platform/mmio_decode_x86_64.h) knows only moves, and the game
# crashed at the first device register read folded so. Before the SDK, whose
# libraries need it too.
include(CheckCCompilerFlag)
check_c_compiler_flag(-ffuse-ops-with-volatile-access HAVE_FUSE_VOLATILE)
if(HAVE_FUSE_VOLATILE)
    add_compile_options(-fno-fuse-ops-with-volatile-access)
endif()

# Common definitions
add_compile_definitions(
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

# ── xboxrecomp toolkit ──────────────────────────────────────────
#
# Option A: xboxrecomp as a subdirectory (simplest)
#   Place xboxrecomp/ next to your game project and use a relative path.
#
# Option B: find_package (if you install xboxrecomp system-wide)
#   find_package(xboxrecomp REQUIRED)
#
# Adjust this path to point to your xboxrecomp clone:
set(XBOXRECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/sdk" CACHE PATH
    "Path to the xboxrecomp toolkit root directory")

# Add xboxrecomp as a subdirectory -- this builds all 6 runtime libraries
# and provides the 'xboxrecomp' umbrella target to link against.
add_subdirectory(${XBOXRECOMP_DIR} ${CMAKE_BINARY_DIR}/xboxrecomp)

# ── Recompiled game executable ──────────────────────────────────

# Collect generated recompiled code.
# The recomp pipeline outputs files into src/recomp/gen/.
# With --split 1000, you get gen_0000.c, gen_0001.c, etc.
# CONFIGURE_DEPENDS so re-running the recompiler picks up added/removed files
# without a manual re-configure. A plain GLOB is evaluated once at configure
# time, so a newly generated file (an extra chunk, recomp_stubs_unresolved.c)
# is silently left out of the build and shows up as unresolved externals.
file(GLOB RECOMP_GEN_SOURCES CONFIGURE_DEPENDS "src/recomp/gen/*.c")

# MSVC 14.52's optimizer never finishes one function (0x003202CE, in the C
# library's number printing). Its file goes without that one pass.
if(MSVC)
    foreach(f ${RECOMP_GEN_SOURCES})
        file(STRINGS ${f} hit REGEX "^loc_003202CE:" LIMIT_COUNT 1)
        if(hit)
            set_source_files_properties(${f} PROPERTIES COMPILE_OPTIONS "/d2SSAOptimizer-")
        endif()
    endforeach()
endif()

# Core game sources
set(GAME_SOURCES
    src/main.c
    src/recomp_manual.c
    src/text_input.c
    src/analog_move.c
    src/analog_camera.c
    src/xonline_shim.c
    src/xnet_shim.c
    src/nv2a_hlsl.c          # HLSL generators, shared by both renderers
    src/nv2a_tex.c           # texture sizes, hashes and decoding, shared likewise
    src/hud_font.c           # the clean HUD font (pso.ini HudFont)
    src/nv2a_vk_backend.c    # Vulkan renderer (RECOMP_GPU=vk)
    # Add game-specific sources here, e.g.:
    # src/asset_loader.c
    # src/custom_renderer.c
)
if(WIN32)
    list(APPEND GAME_SOURCES
        src/host_win32.c
        src/guest_frame.c        # frames for our window (frontend/)
        src/host_net_win32.c     # host sockets
        src/nv2a_d3d11_backend.c)
else()
    # Linux: our window and its screens too (frontend/window_sdl.cpp), fed
    # by guest_frame.c as on Windows (it replaces the SDK's fb_present_sdl.c).
    list(APPEND GAME_SOURCES
        src/host_posix.c
        src/guest_frame.c
        src/host_net_posix.c)    # host sockets
endif()

# The recomp pipeline also generates a dispatch header and function declarations.
# These are included by the generated .c files:
#   src/recomp/gen/recomp_funcs.h    - extern declarations for all recompiled functions
#   src/recomp/recomp_dispatch.h     - binary search dispatch table
#   src/recomp/recomp_types.h        - register model, ICALL macros, MEM helpers

add_executable(${PROJECT_NAME} WIN32
    ${GAME_SOURCES}
    ${RECOMP_GEN_SOURCES}
)

# Link against the xboxrecomp umbrella target (all 6 runtime libraries)
target_link_libraries(${PROJECT_NAME} PRIVATE xboxrecomp)

# The window and its launch screen (RmlUi), with the screens beside the exe
add_subdirectory(frontend)
target_link_libraries(${PROJECT_NAME} PRIVATE pso_frontend)
pso_stage_ui(${PROJECT_NAME})
pso_icon(${PROJECT_NAME})
# Rooms: co-op with friends by a code
add_subdirectory(rooms)
target_link_libraries(${PROJECT_NAME} PRIVATE pso_rooms)
if(NOT WIN32)
    # The SDL window calls into the SDK's video and input libraries: they
    # follow it on the link line.
    target_link_libraries(pso_frontend INTERFACE xboxrecomp)
endif()

# The Vulkan renderer's dependencies (RECOMP_GPU=vk), all submodules in extern/:
# the Vulkan headers, volk (loads vulkan-1 at run time, so no Vulkan SDK is
# needed to build or run) and glslang, which compiles the shared HLSL to SPIR-V.
add_library(pso_volk STATIC extern/volk/volk.c)
target_include_directories(pso_volk PUBLIC extern/volk extern/Vulkan-Headers/include)
target_compile_definitions(pso_volk PUBLIC VK_NO_PROTOTYPES
                           $<$<BOOL:${WIN32}>:VK_USE_PLATFORM_WIN32_KHR>)
set(ENABLE_OPT OFF CACHE BOOL "glslang: no SPIRV-Tools optimizer" FORCE)
set(ENABLE_GLSLANG_BINARIES OFF CACHE BOOL "glslang: library only" FORCE)
set(GLSLANG_TESTS OFF CACHE BOOL "" FORCE)
set(GLSLANG_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory(extern/glslang EXCLUDE_FROM_ALL)
target_link_libraries(${PROJECT_NAME} PRIVATE
    pso_volk glslang glslang-default-resource-limits)

# Include paths for generated recomp headers
target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/recomp
    ${XBOXRECOMP_DIR}/include
    ${XBOXRECOMP_DIR}/src      # guest_frame.c
    ${XBOXRECOMP_DIR}/src/d3d  # its headers, also with XBOXRECOMP_BUILD_D3D8 off (ARM64: no desktop GL)
)

# Windows SDK libraries needed at link time
if(WIN32)
target_link_libraries(${PROJECT_NAME} PRIVATE
    d3d11
    dxgi
    dxguid
    $<IF:$<BOOL:${MINGW}>,xinput1_4,xinput>   # see src/input/CMakeLists.txt
    winmm
    ws2_32                    # host_net_win32.c
    # Lets the fault handler resolve the host RIP back to the generated
    # function's symbol, i.e. to the guest function that faulted.
    dbghelp
)
else()
    target_link_libraries(${PROJECT_NAME} PRIVATE m ${CMAKE_DL_LIBS})
endif()

# MSVC-specific: large address aware, increase section limit for big generated files
if(MSVC)
    target_link_options(${PROJECT_NAME} PRIVATE
        /LARGEADDRESSAWARE
    )
    # The generated code files can be very large. Increase object file section limit.
    target_compile_options(${PROJECT_NAME} PRIVATE /bigobj /MP)
endif()

# ── Game-specific additions ─────────────────────────────────────
#
# Add any game-specific libraries, loaders, or custom renderers below.
# Examples:
#
# # Custom texture loader for your game's format
# target_sources(${PROJECT_NAME} PRIVATE src/texture_loader.c)
#
# # If your game uses RenderWare, you may need a RW bridge layer
# target_sources(${PROJECT_NAME} PRIVATE src/rw_bridge.c)
#
# # Additional compile definitions for debugging
# target_compile_definitions(${PROJECT_NAME} PRIVATE
#     ENABLE_ICALL_TRACE=1
#     VERBOSE_KERNEL_LOG=1
# )
