# Phorever

Phantasy Star Online Episode I & II for the Xbox, as a native 64-bit Windows program.

Phorever is a static recompilation: the game's x86 code is translated to C ahead of time and
compiled for the PC. It is not an emulator. Only the Xbox kernel is replaced (with Win32); the
XDK libraries the game was built with (D3D8, DirectSound, XAPI, XNet, XOnline) are recompiled
along with it and drive emulated hardware. Drawing goes through Direct3D 11.

**No game data is included.** You need your own copy of the US disc. Phorever builds the game
from your disc image on your own PC.

##  Intent
This is a hobby project/experiment started by a fan curious to see what modern decomp/recomp tools plus LLMs were capable of. I'm excited about the potential of the project but it is not something I can personally dedicated large amounts of time to. Well-documented bug reports and pull requests will be looked at, but I can't promise any immediate response, fix, or merge. If the project takes on momentum beyond my own curiosity, rest assured I won't hold things hostage.

## AI Disclosure
This is a heavily AI-driven project as many recomps are. Nearly all code was written with AI agents (started with Claude Opus 5.5, later continued with Gemini / Antigravity) with constant check-ins and discussion. Many tests are initially automated by the AI but confirmed by human testing. I'm not the biggest fan of AI or vibe coding and avoid it in my professional work but in a well-documented space like the recomp/emulation scene, with clear success criteria and no real stakes, it's hard to argue with the results and speed. If you have concerns about the use of AI, I get it and don't blame you for not wanting to engage with the project. Maybe when they add a few more hours to the day I'll really dig in and do this the right way.

## Status

First alpha (`v0.1.0-alpha`). The game plays from boot through character creation, Principal
Tyrell and Pioneer 2 into Forest 1, at a locked 30 fps.

The first goal is to match the Xbox version 1:1 offline. Still to do for that: a full Forest run
from Pioneer 2 and back, the rest of Pioneer 2 (shops, Hunter's Guild, hospital, bank), audio
compared with xemu, and offline split-screen. The full list is in
[`notes/parity-checklist.md`](notes/parity-checklist.md).

After that (see the roadmap in [`notes/plan.md`](notes/plan.md)), in increasing order of difficulty and "moonshot-ness": online play through
[newserv](https://github.com/fuzziqersoftware/newserv), high resolution, widescreen, high frame
rate by interpolation, then P2P online, Linux and Android, and mod support.

## Playing

You need 64-bit Windows and a disc image of **Phantasy Star Online Episode I & II,
US version**. Other versions are refused: the fixes in `src/` are made for that `default.xbe`
(SHA1 in [`notes/iso-hash.txt`](notes/iso-hash.txt)).

1. Download `Phorever-Setup.zip` and unpack it into the folder you want the game in.
2. Start `Phorever Setup.exe` and choose your disc image.
3. The setup unpacks the disc, recompiles the game and compiles it. It brings its own build
   tools (Zig, Python, CMake, Ninja), so you don't need a compiler. This takes a while.
4. Start `Phorever.exe`.

If the setup fails, its log is `logs\setup.log`. Running it again goes on from where it stopped.

**Linux / Steam Deck:** `Phorever Setup.exe` can't build under Wine or Proton (Zig can't lock
its cache there). Instead, in a terminal (Desktop Mode on a Deck), in the unpacked folder:

```sh
bash setup-linux.sh ~/path/to/pso.iso
```

It fetches the Linux builds of the same tools into `toolchain/linux` and builds the same
`Phorever.exe`. Add that to Steam as a non-Steam game and set it to use Proton.

### Controls

A USB/XInput controller works as the Xbox pad. The keyboard plays as controller 1:

| Xbox pad                 | Keyboard                    |
|--------------------------|-----------------------------|
| Left stick               | W A S D (or Numpad 8 4 2 6) |
| Right stick              | I J K L                     |
| D-pad                    | Arrow keys                  |
| A / B / X / Y            | Z / X / C / V               |
| Black / White            | E / Q                       |
| Left / Right trigger     | 1 / 3                       |
| Start / Back             | Enter or Tab / Backspace    |
| Left / Right stick click | Shift / Ctrl                |

Both can be rebound in Settings > Controls.

- **Esc**, or **L3 + R3** (both stick clicks), opens the settings in the game.
- **F11** or **Alt+Enter** switches fullscreen.

### Settings

Settings are kept in `pso.ini` in the game folder (the working directory), written on the first run. Delete it to get
the defaults back. Each setting is described in the file. They include fullscreen, window scale
(640 x 480 up to 5120 x 3840), VSync, smooth or sharp scaling, anisotropic filtering, keyboard
input, rumble, analog movement (any direction, and walking at a light tilt, as on the GameCube) and a
right-stick camera (Hybrid holds where you turn it until you move; Manual never follows), and mouselook. The Preset row at
the top switches the enhancements together: Pure is as on the Xbox, Enhanced turns them all on.
`[Online] Server` is the server ONLINE GAME connects to (`host` or `host:port`).

Saves go to `%LOCALAPPDATA%\xboxrecomp`.

## Building from source

This is the developer path. Players should use the setup above.

### Requirements

- Visual Studio 2022 or 2026 with "Desktop development with C++" (MSVC and the Windows SDK).
  Zig's Clang also works (`cmake/zig-windows.cmake`); that is what the setup uses.
- CMake 3.20 or newer.
- Python 3.10 or newer with `capstone`, in `.venv`.
- The US disc, unpacked into `private\disc\` (`default.xbe` beside `dvd\`). `private\` is
  gitignored.

### Clone

```powershell
git clone --recurse-submodules https://github.com/viridian-softworks/phorever.git
cd phorever
git -C sdk apply ..\patches\sdk-local.patch
python -m venv .venv
.venv\Scripts\pip install capstone
```

`patches/sdk-local.patch` holds our changes to the SDK. Apply it after every fresh clone or
submodule update.

### The quick way

`tools/setup_game.py` runs the whole pipeline (unpack, recompile, compile) from a disc image,
like the player setup does:

```powershell
.venv\Scripts\python.exe tools\setup_game.py C:\path\to\pso.iso
```

It needs `zig`, `cmake` and `ninja` on PATH.

### Step by step

Run the recompiler from `sdk\`, in this order:

```powershell
cd sdk
$py = '..\.venv\Scripts\python.exe'
& $py -m tools.xbe_parser ..\private\disc\default.xbe --json ..\private\disc\default_analysis.json
& $py -m tools.disasm ..\private\disc\default.xbe --text-only --extra-sections D3D,D3DX,DSOUND,XONLINE,XNET,PSGSFD00,PSGSFD_I,PSGSFD_B,PSGSFD_P,XPP --seed-functions ..\config\seed_functions.json
& $py -m tools.func_id
& $py -m tools.abi_analysis
& $py -m tools.recomp ..\private\disc\default.xbe --all --split 250 --gen-dir ..\src\recomp\gen --exclude-manual ..\src\recomp_manual.c --manual-functions ..\config\manual_functions.json
cd ..
```

- The JSON must be named `default_analysis.json`, or `disasm` won't find it.
- Without `--extra-sections` every XDK function becomes a stub that does nothing.
- `tools.recomp` takes about 15 minutes and 2 GB of memory. `--split 1000` can run out of memory.

This writes about 2.7 million lines of C into `src\recomp\gen\` (not committed). Then build:

```powershell
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Release
```

Always pass `-G`: a MinGW CMake on PATH would otherwise be picked. The build takes a few minutes.

### Running a development build

Run from the repo root: the game's disc paths (`D:\dvd\...`) are resolved relative to the working
directory, with `private\disc` as `D:`.

```powershell
.\build\Release\pso_recomp.exe
```

- `--play` skips the launch screen.
- `RECOMP_HEADLESS=1` runs without a window or launch screen.
- `RECOMP_GPU=cpu` uses the SDK's software renderer instead of Direct3D 11.

`src/main.c` sets the other runtime switches PSO needs, each with the reason. The kernel log is
written to `xbox_kernel.log`.

### Optional: function names

Generated functions are named `sub_XXXXXXXX` after their address. Names from the GameCube
decompilation can be applied before `tools.recomp` (reference only: no source is copied):

```powershell
.venv\Scripts\python.exe tools\name_map.py <pso-decomp clone>
cd sdk
..\.venv\Scripts\python.exe tools\ghidra_naming\merge_names.py --names-json ..\gen\names.json --apply
```

Running `tools.disasm` again drops the names. A named function loses `sub_XXXXXXXX`, so search
the code for `0xXXXXXXXX` instead.

## Layout

| Where                                   | What                                                              |
|-----------------------------------------|-------------------------------------------------------------------|
| `src/main.c`                            | Entry point and the runtime switches PSO needs                    |
| `src/recomp_manual.c`                   | Hand-written replacements for recompiled functions                |
| `src/xonline_shim.c`                    | Xbox Live replacements (accounts, sign-in)                        |
| `src/host_win32.c`, `src/guest_frame.c` | The Windows host: window, frames, closing                         |
| `src/nv2a_d3d11_backend.c`              | The Direct3D 11 renderer                                          |
| `src/recomp/gen/`                       | Generated code (not committed)                                    |
| `frontend/`                             | Launch screen, settings, controls and the setup program (RmlUi)   |
| `config/`                               | Seed functions, manually replaced functions, traces               |
| `tools/`                                | Player setup, packaging, XBE helpers, name mapping                |
| `patches/sdk-local.patch`               | Our changes to the SDK                                            |
| `sdk/`                                  | [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) (submodule) |
| `extern/`                               | RmlUi and FreeType (submodules)                                   |
| `notes/`                                | Plan, recompile report, parity checklist, future features         |

When fixing something, read [`notes/plan.md`](notes/plan.md) and
[`notes/recomp-report.md`](notes/recomp-report.md) first: every fix is logged there with the
reason.

## Packaging the setup

```powershell
.\tools\package_setup.ps1
```

Makes `out\Phorever-Setup.zip`: the repository at HEAD (committed files only, so nothing from
`private\`), the build tools checked against their published SHA-256, and `Phorever Setup.exe`.

## Credits

- [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) by sp00nz: the recompiler and runtime.
- [Nightfire-Recomp](https://github.com/stefredcore/Nightfire-Recomp) by stefredcore: the
  Direct3D 11 renderer, the Zig toolchain file and the setup packaging.
- [RmlUi](https://github.com/mikke89/RmlUi) and [FreeType](https://freetype.org): the frontend.

Licences for all of these are in [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).

## License

Copyright (C) 2026 Viridian Softworks

Phorever is free software: you can redistribute it and/or modify it under the terms of the GNU
General Public License as published by the Free Software Foundation, either version 3 of the
License, or (at your option) any later version. It is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See [`LICENSE`](LICENSE) for the full text.

This covers Phorever's own code only. Third-party code keeps its own licence (see
[`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)). It does not cover Phantasy Star Online
itself, or the code the setup generates from your disc, which remain SEGA's.

Phantasy Star Online is a trademark of SEGA. Phorever is a fan project, not affiliated with or
endorsed by SEGA. It contains no game code or data.
