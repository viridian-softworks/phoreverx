# PSO Recomp Plan

Goal: boot Phantasy Star Online Episode I & II (Xbox) to the title screen as a native
64-bit Windows executable.

Tool: [XboxXBERecomp](https://github.com/TGP482/XboxXBERecomp) (TGP482). It translates
the XBE's x86 code to C++ ahead of time and replaces the Xbox kernel and the XDK
libraries (D3D8, DirectSound, XAPI, XNet) with Windows versions.
Fallback: [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) (sp00nznet).

## Known facts about the XBE

- `private/disc/default.xbe`, SHA1 in `notes/iso-hash.txt`.
- Every library is **XDK build 4831**: XAPILIB, D3D8, D3DX8, DSOUND, XBOXKRNL, LIBCMT,
  XVOICE, XKEY, XONLINES, LIBCP.
- XboxXBERecomp ships `xdk/4831/layout.toml` and `xdk/4831/signatures.toml`, so
  `xbe_symbols` should find the XDK functions automatically.
- Expected trouble spot: **XONLINES** (Xbox Live). `XOnlineStartup` / `XOnlineCleanup`
  have no signature in 4831, so they will become trapping stubs.

## Steps

Each step ends with a check. Don't move on until the check passes.

### 1. Toolchain
- [ ] Visual Studio 2022 with Desktop development with C++, C++ Clang tools for Windows,
      C++ CMake tools for Windows.
- Check: `clang++ --version` and `cmake --version` work from a VS developer prompt.

### 2. Game repo setup
- [ ] Copy `templates/game` into this repo; add XboxXBERecomp as `sdk/` (submodule).
- [ ] Put `default.xbe` and the disc's data folders in `assets/` (keep them gitignored).
- [ ] Set `GAME_TITLE`, `GAME_XBE`, `GAME_EXE` in `build.bat` / `release.bat`, and the
      target in `add_xbe_image` in `CMakeLists.txt`.
- Check: `build.bat` runs as far as `xbe_symbols`.

### 3. Symbols config
- [ ] Run `xbe_symbols assets\default.xbe sdk\xdk --library PSO.dll --out config\game.toml`.
- [ ] Record the misses and ambiguous names in `notes/` — that's the first to-do list.
- Check: `config/game.toml` exists; misses are understood (expected: XOnline*).

### 4. First build
- [ ] Fill in `app::kGame` in `src/common/game_info.cpp` (title, window, log/settings
      names). Hooks stay empty for now.
- Check: an `.exe` is produced in `out\build\release`.

### 5. Boot loop (run → trap/crash → fix → repeat)
Fixes go in `src/game/` (`X86_FUNC(sub_XXXXXXXX)` overrides) or in `config/game.toml`
(`[[function]]`, `[[switch]]`, `data_ranges`). Use `xbe2pe.py` to make a PE for Ghidra.
Log every fix in `notes/` with the reason.

Checkpoints:
- [ ] Reaches `main`
- [ ] Gets past Xbox Live startup (stub `XOnlineStartup` to "network unavailable")
- [ ] D3D device created
- [ ] First file read from disc
- [ ] First frame presented (anything on screen)

### 6. Title screen
- [ ] Fix textures / render states until it matches xemu.
- Check: title screen looks the same as in xemu, side by side.

## Out of scope for now
Audio correctness, input, online play, save data.
