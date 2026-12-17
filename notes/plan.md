# PSO Recomp Plan

Goal: Phantasy Star Online Episode I & II as a native 64-bit Windows executable that matches
the Xbox version 1:1 offline. Everything after that is in the roadmap at the end.
Status (2026-12-13, first alpha, tag `v0.1.0-alpha`): plays from boot through Tyrell and Pioneer 2 into Forest 1 at a locked
30 fps. Details of every pass are in `notes/recomp-report.md`.

Tool: [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) (sp00nznet). It translates the
XBE's x86 code to C ahead of time. Only the Xbox kernel is replaced (with Win32). The
statically linked XDK libraries (D3D8, DSOUND, XAPI, XNet, XOnline) are recompiled along with
the game and drive emulated hardware: an NV2A pushbuffer executor, the MCPX APU and USB OHCI.
Drawing goes through a Direct3D 11 renderer from Nightfire-Recomp (`src/nv2a_d3d11_backend.c`);
`RECOMP_GPU=cpu` goes back to the SDK's software rasteriser.
It reads each game's layout from the XBE, so it needs no XDK signature database.
(We switched from XboxXBERecomp on 2026-12-10 because xboxrecomp is more mature and makes
future ports easier.)

## Known facts about the XBE

- `private/disc/default.xbe`, SHA1 in `notes/iso-hash.txt`.
- Every library is **XDK build 4831**: XAPILIB, D3D8, D3DX8, DSOUND, XBOXKRNL, LIBCMT,
  XVOICE, XKEY, XONLINES, LIBCP.
- xboxrecomp doesn't name XDK functions. We only need names where we hook something,
  mainly XNet and XOnline. Ways to get them: Ghidra Function ID (`tools/ghidra_naming`), or
  convert XboxXBERecomp's `xdk/4831/signatures.toml` into the name map that
  `merge_names.py` produces (check its license first).
- Networking in xboxrecomp: there's no network card model (the NIC's memory range is
  zeroed). `PhyGetLinkState` reports "link up", so XNet's DHCP waits until it times out.
  `RECOMP_ETH_LINK=0` makes it report "no cable" instead.

## Steps

Each step ends with a check. Don't move on until the check passes.

### 1. Toolchain
- [x] Visual Studio with the "Desktop development with C++" workload (MSVC + Windows SDK).
      xboxrecomp names VS 2022, but VS 2026 (MSVC 14.51, SDK 10.0.26100) builds all
      xboxrecomp libraries cleanly on the desktop (2026-12-10).
- [x] CMake 3.20+ (VS's own copy works, 4.3.1-msvc1).
- [x] Python 3.10+ in `.venv` with `capstone` (and `pytest` for xboxrecomp's own tests).
      Desktop: 3.14.6, capstone 5.0.7.
- [ ] Optional: Ghidra (to name functions), `extract-xiso` or `xdvdfs` (to extract the disc).
- Check: the xboxrecomp library configures and builds with the installed VS
  (`cmake -S . -B build -G "Visual Studio 18 2026" -A x64`, then
  `cmake --build build --config Release`).
  Always pass `-G` because a MinGW cmake is on PATH.

### 2. Game repo setup
- [x] Add xboxrecomp as `sdk/` (submodule, v0.19.0) and copy `sdk/templates/new-game` into
      this repo. Point `XBOXRECOMP_DIR` at `sdk/`.
- [x] Local SDK edits are kept in `patches/sdk-local.patch`. After a fresh clone, run
      `git -C sdk apply ../patches/sdk-local.patch` from the repo root.
- [x] Game data stays in `private/disc/` (gitignored): `default.xbe` plus `dvd/`. The game
      opens `D:\dvd\...`, so `private\disc` is the D: root. Paths in `main.c` are relative
      to the working directory, so run the exe from the repo root.
- [x] `project(pso_recomp C)`; `main.c` entry point `0x00311FAE`, XBE
      `private\disc\default.xbe`, game dir `private\disc`.
- Check: `cmake -S . -B build` configures.

### 3. Recomp pipeline
Run from `sdk/`, in order:
- [x] `tools.xbe_parser` (with `--json ..\private\disc\default_analysis.json`; the name
      must be `<xbe stem>_analysis.json`)
- [x] `tools.disasm --text-only --extra-sections D3D,D3DX,DSOUND,XONLINE,XNET,PSGSFD00,PSGSFD_I,PSGSFD_B,PSGSFD_P,XPP --seed-functions ..\config\seed_functions.json`
      (without the extra sections every XDK function becomes a no-op stub)
- [x] `tools.func_id`
- [x] `tools.abi_analysis` (don't skip)
- [ ] Optional: Ghidra naming (`run_ghidra.sh`, then `merge_names.py --apply`)
- [x] Optional: names from the GameCube decomp, applied last, just before `tools.recomp`. From the repo root,
      `python tools/name_map.py <pso-decomp clone>` writes `gen/names.json` and the readable `gen/vtables.txt`;
      from `sdk/`, `python tools/ghidra_naming/merge_names.py --names-json ../gen/names.json --apply`.
      Running `tools.disasm` again drops the names. Only the names change in the generated code (checked 2026-12-13;
      it boots to Pioneer 2). Named functions lose `sub_XXXXXXXX`, so search the code for `0xXXXXXXXX` instead.
      `sub_` calls in `recomp_manual.c` keep working; in any other file of ours, use the new name.
      Reference only: copy no source from the decomp.
- [x] `tools.recomp --all --split 250 --gen-dir ..\src\recomp\gen --exclude-manual ..\src\recomp_manual.c --manual-functions ..\config\manual_functions.json`
      (`--split 1000` can run out of memory. `--exclude-manual` takes one file, so functions
      replaced in any other file, like `xonline_shim.c`, are listed in `manual_functions.json`)
- [x] Record the XDK version that `xbe_parser` reports, and anything `func_id` or `recomp`
      can't resolve, in `notes/`. (See `notes/recomp-report.md`.)
- Check: the `recomp_*.c` files are generated and the reports are written down.

### 4. First build
- [x] `cmake --build build --config Release` (about 4 min, 101 warnings, 0 errors).
- Check: `build\Release\<project>.exe` is produced (crashing on launch is expected).

### 5. Boot loop (run → trap/crash → fix → repeat)
Fixes go in `src/recomp_manual.c` (function overrides, registered in the
manual lookup table) or in the dispatch table. Log every fix in `notes/` with the reason.

Run from the repo root. `src/main.c` sets the runtime switches PSO needs as defaults
(why: `notes/recomp-report.md`). Seeds from observed ICALL
misses go in `config/seed_functions.json`.

The game opens on our launch screen; start the exe with `--play` to skip it. `RECOMP_HEADLESS=1` runs
without a window or launch screen. Player settings are in `pso.ini`, written on the first run.
In the game, Esc or L3+R3 (both stick clicks) opens the settings.

Checkpoints:
- [x] Reaches `main`
- [x] Gets past Xbox Live startup (2026-12-11, run25). Two parts:
      dashboard version check passes with copies of `dashupdate.xbe` at
      `private\disc\xboxdash.xbe` and `private\disc\XODash\xonlinedash.xbe`;
      `XOnlineGetUsers` (`sub_003CD1C1`) is replaced in `src/xonline_shim.c` with one
      fake account ("Hunter"), so PSO reaches GAME DATA / GAMERTAG select instead of
      launching the dashboard's account signup. The function must stay listed in
      `config/manual_functions.json`; sign-in for newserv goes in the same file.
- [x] D3D device created
- [x] First file read from disc
- [x] First frame presented (anything on screen): Now Loading, SEGA, Sofdec/ADX logos (2026-12-11)

### 6. Title screen
- [x] Fix textures / render states until it matches xemu.
      Title screen reached 2026-12-11 (run17); compared with a real Xbox by 2026-12-14.
- Check: title screen looks the same as in xemu, side by side.

### 7. Playable offline
- [x] USB pad and keyboard input
- [x] Menus, character creation, save and load
- [x] Reaches the Principal Tyrell scene
- [x] GPU renderer (pass 7)
- [x] ADX freeze: a real lock around CRI's audio (pass 8). 12 of 14 boots reached Tyrell and none
      froze, so this is good evidence but not proof.
- [x] Locked to the 30 fps PSO asks for (pass 9)
- [x] Startup crash in XPP's USB interrupt code (pass 10)
- [x] Startup crash from files loaded without their last part (pass 10)
- [x] Tyrell said "Are you Nort, the ?": three functions were missing from the recompile (pass 10)
- [x] Fog on fixed-function geometry. Specular isn't needed: PSO never turns it on (pass 11)
- [x] Butterfly wings and water effects drawn black (pass 13)
- [x] Disc scan at boot: about 6 s, not 2 min (pass 10)
- [ ] Audio compared with xemu
- [ ] Walk around Pioneer 2: reached, and the arrival area works (pass 10). Shops, the Hunter's
      Guild, the hospital and the bank are untested.
- Check: finish a Forest run, from Pioneer 2 and back, without a crash or freeze.

## Roadmap
Offline parity comes first. The order within each group after that isn't settled.

### Goal 1: offline parity with the Xbox version
Steps 1-7 above. Step 7's Forest run is the first milestone, not parity itself; the full list is in
`notes/parity-checklist.md`.
- [ ] Offline split-screen multiplayer, up to 4 players

### Near
- Online play through newserv (notes below)
- [x] High resolution (pass 29)
- [x] Widescreen (pass 30)
- [x] Renderer overhead: specialized combiner shaders, state caching, zero-copy present, FPS counter (pass 31)
- High frame rate by interpolation: the renderer draws in-between frames and the game keeps
  running at 30 fps, because changing the flip interval changes game speed (pass 9)
- Keyboard typing in every text input field, including chat. PSO has it built in: the XBE has
  `TWindowKeyBoardHard` beside `TWindowKeyBoardSoft`, and `TKeyBoardControl`. The SDK emulates only the USB
  pad, so PSO needs a keyboard to see: emulate a USB keyboard, or replace its keyboard read in `recomp_manual.c`.
- Gamertags (decided 2026-12-15, built on branch `gamertags`): Play asks for one when there are none;
  Settings > Gamertags creates and deletes them (not in the game: PSO reads them as it runs). At most 4, as
  PSO's system file keeps 4 accounts. Each gets a random XUID (`0x0009` + 48 random bits), never changed:
  newserv keys accounts on the XUID only, and saves the gamertag once, when it makes the account. They are kept
  in `gamertags.ini` in the save folder, beside `UDATA`, so the GAME DATA and its accounts copy or sync together.
  `frontend/gamertags.c` passes them to `xonline_shim.c` in `PSO_GAMERTAGS`; with none (`--play` or headless
  before any is made) the shim reports a `Test` account. For newserv the XNADDR's `account_id` must be non-zero
  too.
- Save folder (2026-12-15, same branch): Settings > Save folder picks it (before the game starts); `pso.ini`
  `[Saves] Folder`, passed to the SDK as `RECOMP_SAVE_DIR`, which moves only `UDATA`, `TDATA` and `TitleCache`.
  Default: the SDK's `%LOCALAPPDATA%\xboxrecomp`. A folder with saves (a synced one) is used as it is; an empty
  one gets a copy of the current saves; nothing is moved or merged. Saves move between installs because the SDK's
  console keys (`xbox_HDKey`, `xbox_SignatureKey`, ...) are all zero: every install is the same console.
  Sync from one PC at a time: `PSO_SYSTEM` is shared by all 4 GAME DATA.
  Later: importing and exporting single characters (`PSO_CHARACTER_0n`, `PSO_GUILDCARD_0n`, and its account).
- Closing while PSO saves (2026-12-15, same branch): Alt+F4 three seconds after a GAME DATA delete ended the
  process while PSO was writing the save again (it deletes the whole save, then writes it file by file); the next
  start found no `PSO_SYSTEM` and offered to delete all GAME DATA as damaged. (Later the same day a delete with
  no close left the same save without `PSO_SYSTEM`, so the Alt+F4 likely wasn't the cause; see GAME DATA below.
  The guard is still worth keeping.) Now `host_win32.c` watches
  `g_xbox_path_hook` for `\UDATA` paths, and a close (the window, Alt+F4, Exit game) waits until no save file has
  been touched for 2 s, with "Saving..." in the title; after 10 s it closes anyway. The files a delete removes
  inside a save don't pass the hook (opened relative to the save's folder), but the folder, opened first, does.
- [x] Bug: "Creating Game Data" hung for good after "All of the Game Data is damaged ... Is this okay?" > YES
  (2026-12-15), and a GAME DATA delete left the save without `PSO_SYSTEM`. Fixed 2026-12-15 in the SDK
  (`kernel_file.c`, Win32 `xbox_NtQueryDirectoryFile`; now upstream in the pinned SDK commit `e71693b`, so the
  hunk was dropped from `patches/sdk-local.patch` in pass 31). Cause: PSO's delete-one-file
  step, `sub_002F2DF0`, deletes the file (`DeleteFileA`), then `FindFirstFileA("<save>\*.*")` to see whether
  anything but `SaveMeta.xbx` is left; if nothing is, it deletes the whole save (`XDeleteSaveGame`). XAPI passes
  `*.*` to `NtQueryDirectoryFile` as an empty pattern, which means "everything"; the SDK searched `<dir>\` and
  found nothing, so the first file PSO deleted took the whole save with it. The game-side state machine
  (`sub_00015AB0`, from the dispatcher at `0x14A91`) then retried deleting `PSO_GUILDCARD_00` from a folder that
  no longer existed, every frame. With the fix PSO deletes the files one by one, remakes the full save with
  `PSO_SYSTEM` and reaches GAME DATA select (tested headless from a save with no `PSO_SYSTEM`). The GAME DATA
  menu delete goes through the same step; the user confirmed it fixed in play (2026-12-15).
  To reproduce headless: copy a save, remove `PSO_SYSTEM`, and play a pad movie pressing Start at the title and
  Up then A at the dialog (movie frames are absolute, not deltas; boot time varies, so repeat the presses).
  GAME DATA is tied to its account (2026-12-15): `PSO_SYSTEM` (in `%LOCALAPPDATA%\xboxrecomp\UDATA\4d53004a\
  <save>\`, beside `PSO_CHARACTER_00`-`03` and `PSO_GUILDCARD_00`-`03`) keeps 4 entries laid out as newserv's
  `PSOXBSystemFile::UserEntry`: XUID, flags, write time, "not present", gamertag. In our save the entries start
  at file offset 0x6160, not newserv's 0x118. GAME DATA whose account is gone stays in PSO's list and says the
  gamertag no longer exists. PSO matches GAME DATA to its account by XUID only: a `--play` run (`Test`, XUID
  ...0001) opened the Hunter GAME DATA (XUID ...0001) and played its character (2026-12-15). The gamertag
  stored in `PSO_SYSTEM` is a label, so renaming a gamertag (same XUID) is safe for saves.
  PSO's own delete removes an orphaned GAME DATA (2026-12-15), but `xbox_kernel.log` shows it deleted the whole
  save: every `PSO_CHARACTER_0n`, `PSO_GUILDCARD_0n`, `PSO_SYSTEM`, `SaveMeta.xbx` and the folder, then started
  a new save with only `PSO_CHARACTER_00` and `PSO_GUILDCARD_00`. So either one save folder is one unit to PSO
  (deleting any GAME DATA wipes the others too), or `PSO_CHARACTER_00`-`03` are one GAME DATA's 4 character
  slots and the "4 GAME DATA share one save" reading above is wrong.
  Two gamertags, one GAME DATA each, delete the first in PSO (2026-12-15 16:03): the second stays in PSO's menu.
  On disk PSO deleted the whole save again, then within 0.3 s wrote `SaveMeta.xbx`, `PSO_CHARACTER_00` and
  `PSO_GUILDCARD_00` back, but no `PSO_SYSTEM` (its read at 16:03:00.416 fails, file not found). That is the
  exact shape of the "damaged" save from 14:28, and this time nothing closed the game, so the damage is most
  likely PSO's delete itself here, not the Alt+F4. Copy kept in `private\repro\delete-one-of-two\` (UDATA, log,
  gamertags.ini). Explained by the `*.*` bug above (the first file deleted took the whole save); fixed and
  confirmed 2026-12-15.
- Import saves from a Memory Unit image, instead of emulating Memory Units (decided 2026-12-13)
- Test-only cheats and Sega's leftover debug tools (notes below)
- Custom frontend: options, profile management, control rebinding, and a guided first-time setup
  that recompiles the game from the user's own ISO (notes below)

### Further out
- P2P online with room codes, for easy co-op with friends
- Linux and Android (notes below)

### Furthest out
- Mod support

### Notes: mod support (idea, 2026-12-14)
Goal: custom episodes and content, so others can port from GameCube Plus and Blue Burst. We build the doorway, not the content.
1. **Content packs, no code:** quests, maps, textures and models loaded from a mods folder in place of the disc's. Quests are
   scripts in the game's own interpreter, so much content needs no new code (most of Plus's extra quests, for one).
2. **Code mods:** plugins (DLLs) that add enemy types, objects and area setup through a stable interface, grown out of the
   hooks in `recomp_manual.c`. A new episode, such as Blue Burst's Episode 4, needs this layer.

The hard part on our side: each episode has a fixed list of 18 floors, and the area, map and enemy tables are fixed-size and
read all over the code. New areas mean finding every place that assumes those sizes.
- GameCube Plus: its code is PowerPC, so it can't be lifted, but the decomp is exactly Plus USA, in C: porting is translating source.
- Blue Burst: x86 but machine code only, its engine differs from ours, and most of Episode 4 is code, not data. For a dedicated modder.
- Mods ship only their own code and patches; players supply the game files, as with the disc.

### Parked: a GameCube source port (2026-12-14)
A native port built from zeroz41/pso-decomp's C source (100% matched and linked), as a platform we could change from inside.
Parked for lack of time, not doubt. Related work, as of 2026-12-14: sumadeumas/pso-plus-recomp (static recompilation of
the GameCube version, playable, widescreen, free camera, texture packs, sockets), theanine3D/Caelum (Episode III, Aurora,
mods), scottlowry/pso-metal (from the decomp's source, very early). Rough size: a year or more for one person. The hard
parts are big-endian files loaded in place, and MusyX. First step if picked up: build one small unit (the PRS decompressor) for
PC and test it against the original. Ask the decomp's community first.

### Notes: test cheats and debug tools
Found by reading the code on 2026-12-12; apart from invincibility, the player's layout and area warp, nothing has been run. All of it would be off by default.
- [x] **Invincibility:** set `RECOMP_INVINCIBLE=1` (pass 17). Current HP is at `+0x330` (16-bit) and max HP at
  `+0x2BC`, for enemies and for the player (`TObjPlayer`), with its position as three floats at `+0x38`:
  writing that moves the player within the loaded area, which made testing pass 13 much quicker.
- **Free camera** (most useful for checking graphics): `sub_002B7AA0` creates `TFreeCamera`. It may expect a
  controller port or input we don't provide.
- **Other developer modes:** a table at `0x55F474` lists functions that create `TCameraEditor` (`0xB7B10`),
  `TFogEditor` (`0x16F050`), `TLightEditor` (`0xD29B0`), `TSeqVarsEdit` (`0xD2A00`), `TSetEvtScriptTest`
  (`0xD2A50`) and what look like object and enemy placement editors. Nothing found reads the table, so we
  would have to start a mode ourselves.
- **Debug text:** `sub_002F76A0` is empty but is called in about 900 places, often with a screen position in
  `ecx` and a format string in `edx`. Filling it in could bring the text back. It also stands in for other
  empty functions, so the calls need filtering.
- **Debug window:** `sub_0025A9A0` creates `TWindowDebug`; its only direct caller is `sub_00257F50`.
- [x] **Cheat file:** set `RECOMP_CHEAT_LIVE=<file>`, and each line appended to the file is done at once, by the game's own
  code (pass 23). In PowerShell: `$env:RECOMP_CHEAT_LIVE = "$PWD\cheat.txt"`, start the game, then for example
  `Add-Content cheat.txt "warp 11"`. Only in an area, not on the menus.
  - `warp <floor>`: go to a floor (table below)
  - `exp <amount>`: add EXP; the game levels up as far as it reaches. Not on Pioneer 2, where the game ignores EXP
  - `item <hex>`: an item into the inventory, as its data bytes: `item 00 06 00` is a Handgun, `item 03 02 09 00` a Foie Lv.10
    disk. Not Meseta
  - `meseta <amount>`: set the Meseta carried
  - `techs`: learn every technique the class can, at its highest level

  Floor numbers count in the episode being played:

  | Floor | Episode I | Episode II |
  |---|---|---|
  | 0 | Pioneer 2 | Lab |
  | 1, 2 | Forest 1, 2 | VR Temple Alpha, Beta |
  | 3, 4 | Cave 1, 2 | VR Spaceship Alpha, Beta |
  | 5 | Cave 3 | Central Control Area |
  | 6, 7 | Mine 1, 2 | Jungle Area North, East |
  | 8, 9 | Ruins 1, 2 | Mountain Area, Seaside Area |
  | 10 | Ruins 3 | Seabed Upper |
  | 11 | Dragon | Seabed Lower |
  | 12 | De Rol Le | Gal Gryphon |
  | 13 | Vol Opt | Olga Flow |
  | 14 | Dark Falz (warp from Pioneer 2, then walk to the obelisk) | Barba Ray |
  | 15 | Lobby (not tried) | Gol Dragon |
  | 16 | Spaceship (Battle) | Seaside's second map |
  | 17 | Palace (Battle) | Control Tower |
- newserv's `system/client-functions` has Xbox patches with addresses for our build. Its `$warp`, `$next` and
  `$infhp` commands need a connection to its server.

### Notes: custom frontend
One RmlUi frontend, drawn with D3D11 in the game's own window: the launch screen and the in-game menu are
the same screens. It sits in `frontend/` and builds without the SDK or any game code. The in-game menu blocks
the game's input but doesn't pause it, and going back to the launch screen restarts the program.
- [x] RmlUi builds with Zig and Visual Studio and draws the same picture (`frontend/frontend_test.c`,
      2026-12-12). A clean Zig build took 32 s, plus about a minute the first time Zig runs on a PC.
- [x] Our own window and D3D11 swap chain, open from startup, and `pso.ini` (pass 14)
- [x] Settings screen on the launch screen and over the game (pass 15)
- [x] Controls screen: rebinding for the keyboard and controller (pass 16)
- [ ] Controls for each player or controller; pass 16 lists what to add
- [ ] Volume and live graphics changes
- [x] Setup app in the same style (below, and pass 21)

### Notes: guided setup
Works (pass 21). `tools/package_setup.ps1` makes `out/Phorever-Setup.zip`; the player unpacks it, starts
`Phorever Setup.exe` and picks their ISO. From a clone, `python tools/setup_game.py <iso>` does the same work.
Still to do:
- [ ] Try it on a PC that has never had developer tools
- [ ] Updating an installed game without starting over
- [ ] An icon, and signing: Windows warns about unsigned programs from the internet

How it was planned:

The user picks their ISO and waits; the setup brings every tool it needs and builds the game on
their PC. We never ship a prebuilt game, because it would contain PSO's translated code. The same
goes for game content: artwork, icons and captured shaders (`shader_cache/`).
- Start from the installer in [Nightfire-Recomp](https://github.com/stefredcore/Nightfire-Recomp)
  (`installer/`, MIT). It bundles Zig as the C compiler, Python with capstone, CMake and Ninja, so
  users don't need Visual Studio.
- Add two things [Otogi XUnchain](https://github.com/Guuzzeji/otogi-xunchain) does: take the ISO
  directly (`sdk/tools/xiso` can unpack one) and check that it's the supported disc version.

To do first:
- [x] Build PSO with Zig: works with Nightfire's toolchain file (pass 10). Loading looked slower
      than with Visual Studio's build; not looked into.
- [x] Shorten the recompile: about 5 min 40 s for the whole pipeline plus 45 s to build with Zig
      (1 min 30 s with Visual Studio). It was about 20 min plus 5 min. Otogi's whole setup takes
      about 10 min.

### Notes: Linux and Android
The SDK already runs on Linux, ARM64 included: a POSIX version of the Win32 calls it uses
(`sdk/src/platform/win32_compat.*`), and SDL2 for the window, input and audio. It has no Android support.
Our kernel-layer patch, `main.c`, `recomp_manual.c`, `xonline_shim.c` and all the generated code pass a
syntax check with GCC on x86-64 Linux (2026-12-12). Nothing has been linked or run there.

Rules to keep it that way:
- Game fixes and `main.c` use only Windows calls that `win32_compat.h` also has, and `RECOMP_TLS` for
  thread-local variables. Code for one system goes in its own file, like `src/host_win32.c`.
- The renderer stays behind the SDK's `Nv2aBackend` interface. High resolution needs a way to show a frame
  without the 640x480 copy in guest memory; make that a general "present" step, not a D3D11 link to the window.
  Pass 31 added one: `guest_frame`'s `GuestSharedProvider` passes an opaque GPU texture handle (`uintptr_t`, a
  DXGI shared handle on Windows) from the back end to the window, with the CPU copy as fallback. A Vulkan back
  end and SDL window would provide their own handle type behind the same interface.
- Combiner pixel shaders are generated per combiner setup as HLSL (`psh_hlsl()`, pass 31), like the vertex
  programs; a Vulkan port needs a GLSL/SPIR-V emitter for both, with the generic uber-shader as the fallback.
- PSO's threads stay on one core, and our own fixes use real locks. ARM reorders memory accesses that x86
  doesn't.
- Keep the recompiled game code separable from the runtime, so it can become its own library.

Still needed:
- A `host_posix.c` (entry point and fault handler; example in `sdk/docs/runtime/README.md`) and CMake
  conditions around the Windows files and libraries.
- A POSIX version of `RECOMP_PGRAPH_TRAP`, which is an empty stub off Windows. The title sequence runs without
  it, but PSO hangs on a black screen after Start (2026-12-12): it locks a texture the GPU hasn't finished with,
  and D3D (`sub_0039E640`) queues `NO_OPERATION` 5 and waits with no timeout for its trap handler to set an
  event. The SDK's POSIX fault handler already emulates the AC'97 page's writes without single-stepping, so
  PGRAPH's page could go the same way.
- A second renderer, probably Vulkan. Ours generates HLSL and compiles it with `D3DCompile`. The SDK's
  software rasteriser could do for a first boot.
- ARM: the vertex worker pool in our SDK patch (`transform_span`) reads its `done` counter without a memory
  barrier.

Android: the PC builds a game pack from the user's ISO and the app imports it. Building on the phone might
come later. Before starting a native Linux build, try the Windows build under Proton.

Path to Android, in order (2026-12-14). Steps 2 and 3 are most of the work:
0. Optional quick check: run the Windows build in Winlator (Wine, Box64 and DXVK on Android) to see whether it
   plays on a phone at all. Not the product: translating x86-64 costs a lot of CPU.
1. Windows parity first, so bugs are found on the desktop, not on a phone.
2. Native Linux x86-64: `host_posix.c`, CMake conditions, the POSIX PGRAPH trap. First boot on the SDK's
   software rasteriser.
3. Vulkan renderer behind `Nv2aBackend`, built and checked on Windows against D3D11 frame by frame. Shaders
   become GLSL or SPIR-V compiled at run time (shaderc or glslang), since NV2A state decides them. Do the
   general "present" step here too.
4. Linux ARM64 (a Pi 5 or any ARM64 board): the `transform_span` barrier, memory ordering, and 16 KB host pages
   (more and more Android 15+ devices; the SDK already handles them for Apple ARM).
5. Android app: NDK build with SDL2's Android project; pause and resume, rebuilding the Vulkan swapchain when
   the surface is lost; a touch overlay, with Bluetooth pads as the main input; importing through the file picker.
6. Game pack: the PC setup cross-compiles the generated code for `aarch64-linux-android` (NDK clang; maybe Zig)
   into a `.so`, which the app imports with the disc data and loads. Google Play doesn't allow executable code
   from outside Play, so the app would be sideloaded or F-Droid-style, not on the Play Store.

### Notes: online via newserv
[newserv](https://github.com/fuzziqersoftware/newserv) already handles the PSO Xbox login (commands `DB`, `9A`, `9E`) and keys Xbox
accounts on gamertag, user ID and account ID. Approach: override XNet's Winsock-style
functions (`socket`/`connect`/`send`/`recv`, `XNetGetTitleXnAddr`, …) and forward them to
real Winsock. Fake the `XOnline*` sign-in with a made-up gamertag, user ID and XNADDR (the
Xbox network address). Don't emulate the NIC: XNet's encrypted secure sockets only work with
Insignia.
Open questions:
- Where are XNet's socket functions in the XBE?
- Does PSO find its server through XOnline matchmaking or a hardcoded hostname?
- ~~Which build is it?~~ US disc `4OED`: its memory allocator addresses match newserv's table.
- Should the game catch up after a late frame? Today it slows down, as on the console (pass 32). Put off until two
  clients can play through newserv. newserv's source shows no frame-rate check, only a ping after 30 s of silence and
  a disconnect after 60 s, but some commands give durations in frames, so a slow client falls behind the others. If
  added: shorten only the flip wait, never average more than 30 fps, win back a few frames at most, and forget the
  rest after loading or a long stall. Also find out what PSO uses its server time offset (`B1`, in frames) for.
