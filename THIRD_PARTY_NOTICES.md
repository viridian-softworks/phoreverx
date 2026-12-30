# Third-party notices

| Where | What | Licence |
|---|---|---|
| `sdk/` (submodule) | [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) v0.19.0, from our fork's `phoreverx` branch ([viridian-softworks/xboxrecomp](https://github.com/viridian-softworks/xboxrecomp)) | MIT. Its audio code (`src/apu/`) and `src/nv2a/nv2a_regs.h` come from xemu and are LGPL-2.1-or-later; see `sdk/NOTICE` and `sdk/LICENSES/`. |
| `src/nv2a_d3d11_backend.c`, and the parts of it moved to `src/nv2a_hlsl.c` and `src/nv2a_tex.c` | Direct3D 11 renderer from [Nightfire-Recomp](https://github.com/stefredcore/Nightfire-Recomp) at `ca8b34ac`, changed as its header says | MIT, (c) 2026 stefredcore |
| `sdk/`, our commit on `phoreverx` | The renderer interface changes in `src/kernel/nv2a_*`, from [stefredcore/xboxrecomp](https://github.com/stefredcore/xboxrecomp) at `ae477a43` | MIT, (c) 2026 sp00nz |
| `sdk/`, our commit on `phoreverx` | Its changes to xemu's audio files (`src/apu/apu_state.h`, `src/apu/apu_vp.c`) | LGPL-2.1-or-later, like the files they change |
| `src/guest_frame.c`, `frontend/window_win32.cpp` | Parts of xboxrecomp's window (`src/video/fb_present.c`, `gpu_present.c`), rewritten for our own | MIT, (c) 2026 sp00nz |
| `cmake/zig-windows.cmake` | Zig toolchain file from Nightfire-Recomp at `ca8b34ac`, with C++ added | MIT, (c) 2026 stefredcore |
| `tools/package_setup.ps1` | The list of bundled build tools and how they are packed, from Nightfire-Recomp's `installer/build.ps1` at `52843959` | MIT, (c) 2026 stefredcore |
| `toolchain/` (only in the setup download) | Zig 0.16.0, Python 3.14.6, capstone 5.0.7, CMake 4.4.3 and Ninja 1.13.2, unmodified | Each one's licence is in `toolchain/licenses/` |
| `extern/RmlUi/` (submodule) | [RmlUi](https://github.com/mikke89/RmlUi) 6.3, the frontend's UI library | MIT; see its `LICENSE.txt` and the third-party list in its `readme.md`. The frontend uses its Lato fonts, which are under the SIL Open Font License (`Samples/assets/LICENSE.txt`). |
| `src/hud_font_outlines.h` | Letter outlines of Roboto Mono Bold, from RmlUi's samples, with a plainer `i` and `l`; made by `tools/hud_font_outlines.py` | SIL Open Font License 1.1, Copyright 2015 The Roboto Mono Project Authors; its text is in `extern/RmlUi/Samples/assets/LICENSE.txt`. |
| `extern/freetype/` (submodule) | [FreeType](https://freetype.org) 2.14.3, font rendering for RmlUi | FreeType License (`docs/FTL.TXT`). Portions of this software are copyright (c) 2026 The FreeType Project (https://freetype.org). All rights reserved. |
| `extern/Vulkan-Headers/` (submodule) | [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers) vulkan-sdk-1.4.370.0, for the Vulkan renderer | Apache-2.0 or MIT; see its `LICENSE.md` and `LICENSES/`. |
| `extern/volk/` (submodule) | [volk](https://github.com/zeux/volk) vulkan-sdk-1.4.370.0, loads Vulkan at run time | MIT; see its `LICENSE.md`. |
| `extern/glslang/` (submodule) | [glslang](https://github.com/KhronosGroup/glslang) 16.7.0, compiles the renderer's HLSL to SPIR-V at run time | Several licences for different parts (BSD-3-Clause, BSD-2-Clause, MIT, Apache-2.0, and GPL-3.0-or-later with the Bison exception for its generated parser); see its `LICENSE.txt` and `LICENSES/`. |
| `extern/libdatachannel/` (submodule) | [libdatachannel](https://github.com/paullouisageneau/libdatachannel) 0.25.0, the links between friends in a room | MPL-2.0; see its `LICENSE`. It includes, as its own submodules: [libjuice](https://github.com/paullouisageneau/libjuice) (MPL-2.0), [usrsctp](https://github.com/sctplab/usrsctp) (BSD-3-Clause), [plog](https://github.com/SergiusTheBest/plog) (MIT) and [JSON for Modern C++](https://github.com/nlohmann/json) (MIT). |
| `extern/mbedtls/` (submodule) | [Mbed TLS](https://github.com/Mbed-TLS/mbedtls) 3.6.8, their encryption | Apache-2.0 or GPL-2.0-or-later; see its `LICENSE`. |
| The Android app (`PhoreverX-Android.apk`) | Clang and LLD 21, Python 3.14, capstone and the libraries they need, from [Termux](https://github.com/termux/termux-packages)'s packages; [SDL2](https://libsdl.org); OpenSSL; parts of Android's NDK r30 | Each one's licence is in the app, in `licenses/` in `assets/tools.zip`. The recipes and sources of Termux's packages are at the link |
| Not included: downloaded by the game, if the player agrees, to host a room | [newserv](https://github.com/fuzziqersoftware/newserv), its release of 2026-12-10, a PSO server, unmodified but for its settings | MIT, (c) 2026 Martin Michelsen |

## Nightfire-Recomp

MIT License

Copyright (c) 2026 stefredcore

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

## xboxrecomp

MIT License

Copyright (c) 2026 sp00nz

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
