<p align="center"><img src="art/banner.svg" alt="PhoreverX: native recompilation for PC, Steam Deck and Android" width="100%"></p>

# PhoreverX

Phantasy Star Online Episode I & II for the original Xbox, as a native 64-bit program for Windows and Linux
(the Steam Deck included), with an early Android version.

PhoreverX is a static recompilation: the game's x86 code is translated to C ahead of time and
compiled for your machine. It is not an emulator. Only the Xbox kernel is replaced; the
XDK libraries the game was built with (D3D8, DirectSound, XAPI, XNet, XOnline) are recompiled
along with it and drive emulated hardware. Drawing goes through Direct3D 11 on Windows and Vulkan
on Linux and Android.

**No game data is included.** You need your own copy of the US disc. PhoreverX builds the game
from your disc image on your own device.

##  Intent
This is a hobby project/experiment started by a fan curious to see what modern decomp/recomp tools plus LLMs were capable of. I'm excited about the potential of the project but it is not something I can personally dedicate large amounts of time to. Well-documented bug reports and pull requests will be looked at, but I can't promise any immediate response, fix, or merge. If the project takes on momentum beyond my own curiosity, rest assured I won't hold things hostage.

## AI Disclosure
This is a heavily AI-driven project as many recomps are. Nearly all code was written with AI agents (started with Claude Opus 5.5, later continued with Gemini / Antigravity) with constant check-ins and discussion. Many tests are initially automated by the AI but confirmed by human testing. I'm not the biggest fan of AI or vibe coding and avoid it in my professional work but in a well-documented space like the recomp/emulation scene, with clear success criteria and no real stakes, it's hard to argue with the results and speed. If you have concerns about the use of AI, I get it and don't blame you for not wanting to engage with the project. Maybe when they add a few more hours to the day I'll really dig in and do this the right way.

## Status

Alpha (`v0.4.0`). The offline game is playable from start to finish at its
native 30 fps.

**Offline, single player**
- Episodes I and II: every area, every boss (Hard Dark Falz's third form included), both endings
  and the credits.
- All 12 classes, all 19 techniques and the Photon Blasts; shops, the Tekker, the bank, the
  Hunter's Guild, The Lab and quests; creating, deleting and switching GAME DATA, and saving.
- Most of this was checked by AI-scripted test runs (with test cheats such as area warp and
  invincibility). Human play so far has found nothing that differs from the Xbox, but there has
  been less of it.
- Tested less: split-screen, Ultimate, about half of the quests, and most of the game in languages other than English.
  The full list is in [`notes/parity-checklist.md`](notes/parity-checklist.md).

**Online**
- ONLINE GAME connects to a [newserv](https://github.com/fuzziqersoftware/newserv) server, with
  Xbox Live faked. Two players have met in the lobby, formed a team and played together.
  Voice chat isn't supported.
- Rooms: co-op with friends by a code, without setting up a server (see [Playing with friends](#playing-with-friends)). Added
  in v0.3.0; tested mostly on one PC, and once across two real networks (a Windows host and an Android friend).

**Enhancements.** All optional: the Pure preset is as on the Xbox, Enhanced turns them all on.
- Internal resolution up to 6x, and widescreen (Hor+), with the HUD in the middle 4:3 or at the screen's edges.
- Objects drawn from further away: enemies, boxes and the rest at 1.5x, 2x or 3x the distance (drawing only).
- A clean HUD font for the HUD, names and damage numbers, sharp at any resolution.
- 60 fps, 120 fps or the monitor's refresh rate, by interpolating between the game's frames; the
  game itself still runs at 30.
- Analog movement, a right-stick camera, mouselook, typing in chat on the keyboard, and
  rebindable controls.
- A launch screen and settings screens, also in the game.

**Platforms**
- **Windows**, 64-bit: the main version, and the most tested.
- **Linux and Steam Deck:** a native version with the same launch screen, settings and enhancements,
  drawn with Vulkan. Played on a Steam Deck (Game Mode and Desktop Mode) and on a desktop PC. The
  Windows version also runs through Proton.
- **Android:** early, and tested on one device only, an Anbernic RG476H handheld (Android 13), where
  it holds the game's 30 fps, also with 60 fps interpolation at 1280 x 960. The app builds the game on
  the device from your disc image, without a PC, in about 16 minutes. It needs 64-bit ARM, Vulkan 1.3
  and a controller: there are no touch controls yet. See [Android](#android) below.

**Next** (see [`notes/plan.md`](notes/plan.md)): rooms across more
networks, and hosting on Linux; more Android devices and a quicker setup there; mod support later.

## Playing

You need 64-bit Windows or Linux and a disc image of **Phantasy Star Online Episode I & II,
US version**. Other versions are refused: the fixes in `src/` are made for that `default.xbe`
(SHA1 in [`notes/iso-hash.txt`](notes/iso-hash.txt)).

### Windows

1. Download `PhoreverX-Setup.zip` and unpack it into the folder you want the game in.
2. Start `PhoreverX Setup.exe` and choose your disc image.
3. The setup unpacks the disc, recompiles the game and compiles it. It brings its own build
   tools (Zig, Python, CMake, Ninja), so you don't need a compiler. This takes a while.
4. Start `PhoreverX.exe`.

If the setup fails, its log is `logs\setup.log`. Running it again goes on from where it stopped.

### Linux and Steam Deck

Unpack the same `PhoreverX-Setup.zip`, then in a terminal (Desktop Mode on a Deck), in that folder:

```sh
bash setup-linux.sh ~/path/to/pso.iso
```

It fetches CMake, Ninja and Python into `toolchain/linux` and builds a native Linux `PhoreverX`
with your system's compiler, which took about 12 minutes on a Steam Deck. Start it from that folder,
or add it to Steam as a non-Steam game (no Proton). It needs a graphics driver with Vulkan 1.3, a
C/C++ compiler and the SDL2, OpenSSL and libepoxy development packages;
if any is missing, the script prints the command that installs them. On a Steam Deck that means
making the system partition writable (`sudo steamos-readonly disable`), and a SteamOS update
undoes it and those packages: the built game keeps working, but rebuilding needs them again.

If the Deck's buttons act as keyboard keys in Desktop Mode, your build is from before 2026-12-22: build
it again, or set the game's launch options in Steam to `SDL_VIDEODRIVER=x11 %command%`.

`bash setup-linux.sh --proton ~/path/to/pso.iso` builds `PhoreverX.exe` for Proton instead, with
no packages to install. (`PhoreverX Setup.exe` itself can't build under Wine or Proton: Zig can't
lock its cache there.)

Builds from before 2026-12-19 showed no 3D under Proton (Wine's shader compiler refused the game's
3D shaders). If yours does, run `setup-linux.sh` again with the current download.

### Android

Download `PhoreverX-Android.apk` and open it on the device (Android asks to allow apps from outside the store). It has no
game code. To build it yourself, on a Windows PC: `android/build.py` lists the tools it needs. On the device, choose your disc image when the app asks; it unpacks, recompiles and compiles the game
there, also with the screen off, and goes on where it stopped if interrupted. The plan and what has been tested are in
[`notes/android-app.md`](notes/android-app.md).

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

### Playing with friends

**Play with friends** on the launch screen (or **Friends** in the settings, over the game) joins up to four players over the
internet:

- **Host a room** on a Windows PC and give your friends the code. Hosting needs newserv, a PSO server; the first time,
  PhoreverX asks before it downloads it (47 MB) from newserv's own page.
- **Join a room** with that code, on Windows, Linux, Steam Deck or Android.

Then choose ONLINE GAME, meet in the lobby and make a team. The room lasts as long as the host's game runs.

The players' devices connect directly, so in a room you see each other's IP addresses. Some pairs of networks can't be
joined that way; the game says so. If you have a TURN server of your own, put it in `pso.ini` as `[Online] Relay`.
Friends find each other through public WebTorrent trackers; to use others, such as one you run yourself, list them in
`pso.ini` as `[Online] Trackers` (`wss://` addresses, separated by spaces). Everyone in the room needs at least one in common.

### Settings

Settings are kept in `pso.ini` in the game folder (the working directory), written on the first run. Delete it to get
the defaults back. Each setting is described in the file. They include the game's language
(English, Japanese, German, French or Spanish), fullscreen, window scale
(640 x 480 up to 5120 x 3840), VSync, smooth or sharp scaling, anisotropic filtering, the HUD
font (Original or Clean), the HUD at the screen's edges at widescreen, object draw distance, keyboard input, rumble, analog movement (any direction, and walking at a light tilt, as on the GameCube) and a
right-stick camera (Hybrid holds where you turn it until you move; Manual never follows), and mouselook. The Preset row at
the top switches the enhancements together: Pure is as on the Xbox, Enhanced turns them all on.
`[Online] Server` is the server ONLINE GAME connects to (`host` or `host:port`) when you aren't in a room.

Saves go to `%LOCALAPPDATA%\xboxrecomp`, or `~/.local/share/xboxrecomp` on Linux.

To play the same save on several Windows and Linux devices, choose a folder that Syncthing, Dropbox or the like keeps the
same on them in Saves on the launch screen. The save goes there when you close the game and is loaded when you start it on
another device. If you played on two devices in between, the game asks which save to go on with. Replaced saves are kept
in `backups` in the save folder (the last 10).

Saves can also export the save to a file and import one, on Android too: carry the file any way you like. An import
replaces the whole save and says first if that would lose anything.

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
git clone --recurse-submodules https://github.com/viridian-softworks/phoreverx.git
cd phoreverx
python -m venv .venv
.venv\Scripts\pip install capstone
```

`sdk/` is our fork of xboxrecomp, on its `phoreverx` branch: upstream v0.19.0 plus our changes.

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
- `RECOMP_GPU=vk` uses the Vulkan renderer on Windows (the default elsewhere); `RECOMP_GPU=cpu` the SDK's
  software renderer.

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
| `src/xonline_shim.c`                    | Xbox Live replacements: logon, services, the server to connect to |
| `src/xnet_shim.c`                       | XNet replacements: PSO's sockets on host sockets                  |
| `src/host_net.h`, `src/host_net_*.c`    | Host sockets (Winsock and POSIX)                                  |
| `src/host_win32.c`, `src/host_posix.c`  | The Windows and the Linux / Android host: entry point, crash handler |
| `src/guest_frame.c`                     | PSO's finished frames, handed to our window                       |
| `src/nv2a_d3d11_backend.c`              | The Direct3D 11 renderer                                          |
| `src/nv2a_vk_backend.c`                 | The Vulkan renderer                                               |
| `src/nv2a_hlsl.c`, `src/nv2a_tex.c`     | Shader generation and textures, shared by both renderers          |
| `src/analog_move.c`, `src/analog_camera.c` | Analog movement and the right-stick camera / mouselook         |
| `src/text_input.c`                      | Keyboard typing in chat and the on-screen keyboards               |
| `src/recomp/gen/`                       | Generated code (not committed)                                    |
| `frontend/`                             | Launch screen, settings, controls and the setup program (RmlUi)   |
| `rooms/`                                | Rooms: co-op with friends by a code (WebRTC), and newserv for the host |
| `android/`                              | The Android app and its build script                              |
| `config/`                               | Seed functions, manually replaced functions, traces               |
| `tools/`                                | Player setup, packaging, XBE helpers, name mapping                |
| `setup-linux.sh`                        | Linux / Steam Deck setup: native, or `--proton`                   |
| `sdk/`                                  | [xboxrecomp](https://github.com/sp00nznet/xboxrecomp), our fork's `phoreverx` branch (submodule) |
| `extern/`                               | RmlUi, FreeType, Vulkan-Headers, volk, glslang, libdatachannel and Mbed TLS (submodules) |
| `notes/`                                | Plan, recompile report, parity checklist, future features         |

When fixing something, read [`notes/plan.md`](notes/plan.md) and
[`notes/recomp-report.md`](notes/recomp-report.md) first: every fix is logged there with the
reason.

## Packaging the setup

```powershell
.\tools\package_setup.ps1
```

Makes `out\PhoreverX-Setup.zip`: the repository at HEAD (committed files only, so nothing from
`private\`), the build tools checked against their published SHA-256, and `PhoreverX Setup.exe`.

## Credits

- [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) by sp00nz: the recompiler and runtime.
- [Nightfire-Recomp](https://github.com/stefredcore/Nightfire-Recomp) by stefredcore: the
  Direct3D 11 renderer, the Zig toolchain file and the setup packaging.
- [RmlUi](https://github.com/mikke89/RmlUi) and [FreeType](https://freetype.org): the frontend.
- [volk](https://github.com/zeux/volk), [glslang](https://github.com/KhronosGroup/glslang) and
  [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers): the Vulkan renderer.

Licences for all of these are in [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).

## License

Copyright (C) 2026 Viridian Softworks

PhoreverX is free software: you can redistribute it and/or modify it under the terms of the GNU
General Public License as published by the Free Software Foundation, either version 3 of the
License, or (at your option) any later version. It is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See [`LICENSE`](LICENSE) for the full text.

This covers PhoreverX's own code only. Third-party code keeps its own licence (see
[`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)). It does not cover Phantasy Star Online
itself, or the code the setup generates from your disc, which remain SEGA's.

Phantasy Star Online is a trademark of SEGA. PhoreverX is a fan project, not affiliated with or
endorsed by SEGA. It contains no game code or data.
