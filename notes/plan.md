# PSO Recomp Plan

Goal: Phantasy Star Online Episode I & II as a native 64-bit Windows executable that matches
the Xbox version 1:1 offline. Everything after that is in the roadmap at the end.
Status (2026-12-25): both episodes have been played to their endings in scripted runs, and offline parity is met for now
(2026-12-18; open items in `notes/parity-checklist.md`). It also runs natively on Linux, the Steam Deck included, and on Android
(RG476H). Two players have met and played through newserv over two real networks. What is left is at the start of the
roadmap. Details of every pass are in `notes/recomp-report.md`.

Tool: [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) (sp00nznet). It translates the
XBE's x86 code to C ahead of time. Only the Xbox kernel is replaced (with Win32). The
statically linked XDK libraries (D3D8, DSOUND, XAPI, XNet, XOnline) are recompiled along with
the game and drive emulated hardware: an NV2A pushbuffer executor, the MCPX APU and USB OHCI.
Drawing goes through a Direct3D 11 renderer from Nightfire-Recomp (`src/nv2a_d3d11_backend.c`),
or our Vulkan one (`src/nv2a_vk_backend.c`) on Linux, Android and with `RECOMP_GPU=vk`;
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
- [x] Local SDK edits are committed on the `phoreverx` branch of our fork, `viridian-softworks/xboxrecomp` (pass 91;
      `patches/sdk-local.patch` before that).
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
- [x] Pioneer 2: shops, tekker, bank, Hunter's Guild and Medical Center (scripted runs, 2026-12-15 and 16)
- Check: finish a Forest run, from Pioneer 2 and back, without a crash or freeze. Forest 1 and 2 and the Dragon were played
  through 2026-12-14.

## Roadmap

### What is left (2026-12-25)
Next is room-code co-op; the order of the rest isn't settled.

**Online**
- [ ] The rest of the two-network checklist (pass 75): the Dragon, 30 minutes in one session, cutting the link mid-game, both
      saves loading offline afterwards. All of it passed on one PC (passes 75 and 81); two real networks are left
- [ ] More networks: how often does a direct link fail, and is a TURN relay needed?
- [x] Rooms: the room-code bridge inside the game, with Host and Join screens (pass 84; "Notes: rooms" below)
- [x] A room across two real networks: Windows host at home, Android friend elsewhere, direct link, lobby reached (2026-12-27; no team or long session yet)
- [ ] Hosting on Linux and the Steam Deck: newserv has no ready-made Linux build
- [x] A letter lost in chat ("ou" for "you", 2026-12-23): fixed, and most symbols too (pass 81)
- [x] Typing a team name, a password and Guild Card text (pass 81)
- [ ] Typing the server on the settings screen
- [ ] newserv's client patches (command `B2`) would fail; voice chat isn't started (both in the newserv notes)

**Offline parity** (`notes/parity-checklist.md` has the full list)
- [ ] The freeze on changing GAME DATA, seen once (145 scripted changes didn't bring it back)
- [x] The crash in DirectSound's deferred routine, and a freeze when the PC is too busy (pass 83)
- [ ] Music hitches in the Forest: likely fixed (pass 24), to confirm by ear
- [ ] Finishing 12 of the 25 quests (4, 7-9, 15-17, 19-21, 23, 24), Battle rules 2-6, Challenge Stages 2-9, Ultimate's bosses and endings,
      four players' speed on Pioneer 2 (about 19 fps), quests and shops in the other languages (menus, chat and talking: pass 82), sound compared with xemu

**Android** (`notes/android-app.md`)
- [ ] The sync folder: lasting access to a folder the player picks
- [ ] The handheld's own buttons across Home and sleep; a faster setup (finding functions is half of it) and a smaller download
- [ ] Other devices: 16 KB pages, Adreno GPUs, a phone with a Bluetooth pad; then decide on touch controls

**Setup and frontend**
- [ ] The setup on a PC that has never had developer tools; updating an installed game; an icon and signing
- [ ] Controls for each player or controller; volume

**Saves and extras**
- [ ] Import and export of single characters; import from a Memory Unit image
- [ ] Changing a character's section ID, and the Monest fix, for Enhanced (`notes/future-features.md`)
- [ ] The clean HUD font (pass 80): its settings row, and by eye in a window
- [ ] Mod support, last

### Goal 1: offline parity with the Xbox version
Steps 1-7 above. Called met for now on 2026-12-18: nothing stood out in play, though most items were only checked by
scripted runs. The full list is in `notes/parity-checklist.md`; reopen this if a regression turns up.
- [ ] Offline split-screen multiplayer, up to 4 players

### Near
- [x] Online play through newserv (notes below). Logon, Ship Select and the lobby work against a local newserv
  (pass 35), including two clients in one team in the Forest, and between two real
  networks (2026-12-23). The server is `[Online] Server` in `pso.ini`
  (`PSO_SERVER` overrides it); not on the settings screen yet.
- [x] High resolution (pass 29)
- [x] Widescreen (pass 30)
- [x] Renderer overhead: specialized combiner shaders, state caching, zero-copy present, FPS counter (pass 31)
- [x] High frame rate by interpolation (passes 32, 34, 53, 69, 77): the renderer draws in-between frames and the game keeps
  running at 30 fps, because changing the flip interval changes game speed (pass 9)
- [x] Keyboard typing (pass 36). Chat goes through an emulated USB keyboard (Enter opens it; Esc empties, then
  closes). The on-screen keyboards (names etc.) get the typed text from `src/text_input.c`. Verified in lobby,
  Pioneer 2 and character name. Team name, password and Guild Card text: pass 81. Still to check: a windowed session. Tab is
  a second default Start key, for where Enter opens chat. Pass 38: 45 ms per key instead of ~110 ms, and a
  "Say:" label over the chat text while typing. Passes 81 and 82: each key stays until PSO has read it;
  accents and Japanese symbols work.
- [x] Analog movement (pass 37), optional and off by default: the angle and strength come from the raw stick
  with a round dead zone, instead of the Xbox's 50% dead zone per axis (which snaps near up, down, left and right
  and can't walk). Settings presets Pure / Enhanced; more can be added, such as graphics only, gameplay only or
  newserv-safe.
- [x] Right-stick camera (pass 39), optional: Off / Hybrid / Manual, yaw only. Mouselook (MouseCamera) confirmed by the user;
  tilt later if wanted.
- [x] Gamertags (decided 2026-12-15, built on branch `gamertags`): Play asks for one when there are none;
  Settings > Gamertags creates and deletes them (not in the game: PSO reads them as it runs). At most 4, as
  PSO's system file keeps 4 accounts. Each gets a random XUID (`0x0009` + 48 random bits), never changed:
  newserv keys accounts on the XUID only, and saves the gamertag once, when it makes the account. They are kept
  in `gamertags.ini` in the save folder, beside `UDATA`, so the GAME DATA and its accounts copy or sync together.
  `frontend/gamertags.c` passes them to `xonline_shim.c` in `PSO_GAMERTAGS`; with none (`--play` or headless
  before any is made) the shim reports a `Test` account. For newserv the XNADDR's `account_id` must be non-zero
  too.
- Save folder (2026-12-15; its setting was replaced by the sync folder on 2026-12-23, notes below): the SDK's
  `%LOCALAPPDATA%\xboxrecomp`. A folder chosen earlier (`pso.ini` `[Saves] Folder`, passed to the SDK as
  `RECOMP_SAVE_DIR`, which moves only `UDATA`, `TDATA` and `TitleCache`) still holds, and the Saves screen offers
  the way back to the usual one. Saves move between installs because the SDK's console keys (`xbox_HDKey`,
  `xbox_SignatureKey`, ...) are all zero: every install is the same console.
  Later: importing and exporting single characters (`PSO_CHARACTER_0n`, `PSO_GUILDCARD_0n`, and its account).
- [x] Closing while PSO saves (2026-12-15, same branch): Alt+F4 three seconds after a GAME DATA delete ended the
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
- [x] Save export, import (passes 78-79) and folder sync, which Android lacks (notes below)
- [ ] Import saves from a Memory Unit image, instead of emulating Memory Units (decided 2026-12-13)
- Test-only cheats and Sega's leftover debug tools (notes below)
- [x] Custom frontend: options, gamertags, control rebinding, and a guided first-time setup that recompiles the game from
  the user's own ISO (notes below)
- [x] Pausing the game in our menu, offline (pass 76)
- [x] A clean HUD font as an option (pass 80)

### Further out
- [x] P2P online with room codes, for easy co-op with friends: prototype (pass 40), one PC (pass 75), two real networks with a direct link
  (2026-12-23), then inside the game (pass 84). Open: how often a TURN relay is needed (Cloudflare Realtime TURN's free tier is the
  candidate for one of ours).
- [x] Linux and Android (notes below; what is left on Android is above)

### Notes: rooms
`rooms/` is a library in the game (C interface: `rooms.h`). Decided with the user on 2026-12-26, options in `notes/bridge-options.md`: on
threads of its own; the host's game starts newserv; no relay of ours; newserv downloaded on the host's yes, never shipped.
- **Finding each other.** The code (8 of 32 letters and digits) gives, through PBKDF2, the room's name on two public WebTorrent trackers and
  an AES-256-GCM key. Offers and answers, which hold IP addresses, are sealed with it, so the trackers' certificates needn't be checked.
- **The link.** One WebRTC connection per friend (libdatachannel); each of PSO's TCP connections is a data channel in it. PSO still speaks TCP to
  127.0.0.1: in a room `connect()` in `src/xnet_shim.c` goes to `rooms_port()`, whatever the address. Outside one, `[Online] Server` counts.
- **The server.** `rooms/server_win32.cpp`: one fixed release, checked by SHA-256, unpacked to `newserv/`. Its own `config.json` is edited to
  listen on 127.0.0.1 only and not to log what players send. It runs in a job that ends with the game. `server_none.cpp`: no hosting.
- **Tests.** `rooms_test` (`cmake -S rooms`; not into `build/rooms`, which is the game's). `PSO_ROOM=host` or `PSO_ROOM=<code>` for games without a
  window; `PSO_ROOM_LOG=1` for the library's log; `PSO_ROOM_TRACKER`, `PSO_ROOM_RELAY`.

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
the game's input, and pauses it offline if "Pause in this menu" is on (pass 76); going back to the launch screen restarts the program.
- [x] RmlUi builds with Zig and Visual Studio and draws the same picture (`frontend/frontend_test.c`,
      2026-12-12). A clean Zig build took 32 s, plus about a minute the first time Zig runs on a PC.
- [x] Our own window and D3D11 swap chain, open from startup, and `pso.ini` (pass 14)
- [x] Settings screen on the launch screen and over the game (pass 15)
- [x] Controls screen: rebinding for the keyboard and controller (pass 16)
- [ ] Controls for each player or controller; pass 16 lists what to add
- [x] Graphics changes while playing (anisotropic filtering still needs a restart)
- [ ] Volume
- [x] Setup app in the same style (below, and pass 21)

### Notes: guided setup
Works (pass 21). `tools/package_setup.ps1` makes `out/PhoreverX-Setup.zip`; the player unpacks it, starts
`PhoreverX Setup.exe` and picks their ISO. From a clone, `python tools/setup_game.py <iso>` does the same work.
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

### Notes: save export, import and sync

Planned 2026-12-22. Built 2026-12-23 (`frontend/savesync.cpp`): step 2 on Windows and Linux (pass 78), step 1 on all
three (pass 79; tried on the RG476H). Both are on the launch screen's Saves screen. Next: Android's
folder access. Decided: an import replaces the whole save, there are no
built-in cloud logins, Sync folder replaces the Save folder setting, and a newer snapshot loads without asking (the
launch screen says so).

**Why.** The Windows save folder can already be a synced one (Save folder, above), but the game then writes straight
into it, so a sync can catch a save half written. Linux has only `RECOMP_SAVE_DIR`, and Android's saves are in the
app's `Android/data` folder, which other apps generally can't reach.

**Snapshot.** One zip, such as `PhoreverX-2026-12-22-1845-Deck.zip`, with `UDATA`, `TDATA`, `gamertags.ini` and a
manifest: format version, snapshot ID, parent snapshot ID, device name, time, and a checksum for each file. No
`Partition*.img`, `Cache` or `TitleCache`. The checksums catch a partly synced file. It is written under a temporary
name and renamed when whole, where the platform allows that.

**Step 1: Export and Import**, on the launch screen, never while the game runs.
- Import checks the zip, shows its device and time, backs up the current save, then replaces all of it. No merging:
  `PSO_SYSTEM`, the characters and the gamertags' XUIDs must match.
- A failed or cancelled import leaves the current save as it was.
- Unpack only the expected paths, so a bad zip can't write outside the save folder.
- Windows and Linux use a file path; Android uses the system file picker (Storage Access Framework).

**Step 2: Sync folder.** The player picks a folder that Syncthing, Dropbox or the like already syncs. The game always
plays from its local save; only snapshots go in the sync folder.
- Launch: if the folder has a newer snapshot descended from the last one synced here, and the local save hasn't
  changed since, back up and load it.
- Exit: if the save changed, write a new snapshot once saving is done. Android also does so when it goes to the
  background, as it may never exit cleanly. Keep the last 10.
- Both changed: show both devices and times and ask which to keep; the other stays as a backup. Parent IDs decide
  this, not the clocks.
- A missing, unreadable or partly synced folder never stops the game: play the local save and say so.
- Android needs lasting access to a picked folder. Some cloud apps don't offer folders; those players use Export and
  Import.

**Not planned:** built-in Drive or Dropbox logins (accounts, tokens and upkeep for each service) and direct
device-to-device sync (both must be on at once). Single characters stay a separate, later feature: they need edits to
`PSO_SYSTEM` and a matching account.

**As built:** the zip isn't compressed (1.4 MB) and its own CRC-32s are the checksums. The manifest (`phorever.ini`)
lists every snapshot it came from (up to 200), so a device far behind still sees that a snapshot is newer. The answer
to the question is a snapshot that comes from all of them, so no other device asks again. `sync.ini` in the save folder
says which snapshot the save is, also after an export or import, so a save carried by hand to a device without sync and
back is still the same shared save; replaced saves go to `backups` there. With `RECOMP_SAVE_DIR` set, sync is off unless
`RECOMP_SYNC_DIR` gives a folder: test runs can't reach the player's. Headless runs never sync.

**Done when:** a snapshot goes Windows > Linux > Android > Windows with the characters, Guild Cards and gamertags
intact; a truncated zip is refused with the save untouched; and changes on two devices bring up the question. Test on
copies of the test save.

### Notes: Linux and Android
Both run: native Linux since pass 47 (30 fps on an RTX 3080, passes 50-61; the Steam Deck in Game Mode and Desktop Mode, passes
73-74), Android as an app since pass 68, which sets the game up on the device from the player's disc image (pass 71). The SDK
brought a POSIX version of the Win32 calls it uses (`sdk/src/platform/win32_compat.*`) and SDL2 for the window, input and audio.

Rules to keep it that way:
- Game fixes and `main.c` use only Windows calls that `win32_compat.h` also has, and `RECOMP_TLS` for
  thread-local variables. Code for one system goes in its own file, like `src/host_win32.c`.
- The renderer stays behind the SDK's `Nv2aBackend` interface. High resolution needs a way to show a frame
  without the 640x480 copy in guest memory; make that a general "present" step, not a D3D11 link to the window.
  Pass 31 added one: `guest_frame`'s `GuestSharedProvider` passes an opaque GPU texture handle (`uintptr_t`, a
  DXGI shared handle on Windows) from the back end to the window, with the CPU copy as fallback. A Vulkan back
  end and SDL window would provide their own handle type behind the same interface.
- Combiner pixel shaders are generated per combiner setup as HLSL (`psh_hlsl()`, pass 31), like the vertex
  programs; for Vulkan, glslang compiles the same HLSL to SPIR-V.
- PSO's threads stay on one core, and our own fixes use real locks. ARM reorders memory accesses that x86
  doesn't.
- Keep the recompiled game code separable from the runtime, so it can become its own library.

Building on Linux: `setup-linux.sh` builds the native game with the system's compiler and SDL2/OpenSSL/libepoxy packages (pass
54); `--proton` builds the Windows exe instead (pass 41), as the setup itself can't build under Proton (zig.exe vs Wine's
missing `NtLockFile`).

Path to Android, in order (2026-12-14). Steps 1-6 are done; from 4 on, other devices are left:
0. Optional quick check: run the Windows build in Winlator (Wine, Box64 and DXVK on Android) to see whether it
   plays on a phone at all. Not the product: translating x86-64 costs a lot of CPU.
1. Windows parity first, so bugs are found on the desktop, not on a phone.
2. Native Linux x86-64: `host_posix.c`, CMake conditions, the POSIX PGRAPH trap. First boot on the SDK's
   software rasteriser.
3. Vulkan renderer behind `Nv2aBackend`, built and checked on Windows against D3D11 frame by frame. Shaders
   become GLSL or SPIR-V compiled at run time (shaderc or glslang), since NV2A state decides them. Do the
   general "present" step here too. Approach (agreed 2026-12-18): adapt burnout3-sw's MIT Vulkan 1.3 renderer
   (`xboxrecomp/src/nv2a_vk/` and its GLSL generators `nv2a_gl/gl_vsh.c`, `gl_psh.c`; runs on Linux and the Switch's
   NVK, glslang at run time) to our `nv2a_backend.h`, keeping our executor, D3D11 and the `sync`/`cpu_access`/
   `present_sync` hooks. THPS2X's toolkit fork (almost-drowned-rat/xboxrecomp-vulkan, MIT) is a more developed
   descendant to borrow from. Their interface uses `draw_raw` instead of our program/FFP batches. Replace push
   descriptors (emulated on Mali-G57, the user's RG476H) with ordinary descriptor sets. Estimate: 8-12 sessions to
   D3D11 parity on Windows, then a bug tail.
   Decided 2026-12-19, instead: port our own D3D11 renderer's logic to `src/nv2a_vk_backend.c` on the same
   interface, with burnout3-sw and xboxrecomp-vulkan as references; the same HLSL generators (`src/nv2a_hlsl.c`)
   compiled to SPIR-V by glslang's HLSL front end; the existing Win32/D3D11 window, fed by CPU write-back first and
   a shared handle later; Vulkan-Headers, volk and glslang as submodules. `RECOMP_GPU=vk` selects it. Progress:
   - Done (pass 43): transformed batches (caps 0): simple and full (uber-shader) batches, textures, depth and
     stencil, blend, alpha test, polygon offset, W-buffer, window clip, render-to-texture sampled from the surface.
   - Done (pass 44): lazy write-back and early submits; 30 fps in Pioneer 2 like D3D11.
   - Done (pass 45): specialized combiner shaders; vertex programs and fixed-function on the GPU (CAP_PROGRAM,
     CAP_FFP). Less CPU than D3D11 on Windows.
   - Done (pass 46): SPIR-V and pipeline cache in `shader_cache/`.
   - Done (pass 47): native Linux x86-64 build (WSL) boots to the title at 30 fps on Vulkan, shown through the
     SDK's SDL window.
   - Done (pass 48): the PGRAPH software-method trap on POSIX; native Linux gets past Start and
     into Pioneer 2 (llvmpipe in WSL).
   - Done (pass 49): native Linux in the Forest; `pso.ini` read on Linux; POSIX sockets, online to the newserv
     lobby (WSL, software rasteriser: llvmpipe stalls after ONLINE GAME, not seen on Windows Vulkan).
   - Done (pass 50): 30 fps on Kubuntu's RTX 3080 (a real SuspendThread on POSIX); the launch and settings screens
     on Linux (SDL2 + OpenGL 3.3), with the D3D11-only settings grayed out there.
   - Done (passes 51-53, 57-61): widescreen, high resolution and interpolation on Vulkan; the Deck.
     Windows keeps D3D11 as its proven renderer.
   - Watch: glslang 16 marks its HLSL front end deprecated (removal in a future major version). Stay on 16.x, or
     emit GLSL from the same generators, if it goes.
4. ARM64, first as a command-line program on the RG476H (NDK, `adb`, headless with `RECOMP_VK_PROFILE=1`): is it right,
   has the device Vulkan 1.3, and is it fast enough? Pass 62 (2026-12-21): compiles and links for ARM64 Linux, with the
   `transform_span` and push-buffer ordering done. Passes 63-66: runs on an RG476H through adb (about 30 fps with FrameRate 30, De Rol Le included; a crowded Mine 1 room not measured again). Left: 16 KB host pages (more and more Android 15+
   devices; the SDK already handles them for Apple ARM).
5. Android app (`android-app.md`; done in passes 68 and 70, without the swapchain and the touch overlay): NDK build with SDL2's Android project; pause and resume, rebuilding the Vulkan swapchain when
   the surface is lost; a touch overlay, with Bluetooth pads as the main input; importing through the file picker.
6. Setup on the device: the app translates and compiles the game from the player's disc image, with no PC
   (done in pass 71, about 16 minutes; see `android-app.md`). Google Play doesn't allow executable code
   from outside Play, so the app would be sideloaded or F-Droid-style, not on the Play Store.

### Notes: online via newserv
[newserv](https://github.com/fuzziqersoftware/newserv) already handles the PSO Xbox login (commands `DB`, `9A`, `9E`) and keys Xbox
accounts on gamertag, user ID and account ID. Approach: override XNet's Winsock-style
functions (`socket`/`connect`/`send`/`recv`, `XNetGetTitleXnAddr`, …) and forward them to
real Winsock. Fake the `XOnline*` sign-in with a made-up gamertag, user ID and XNADDR (the
Xbox network address). Don't emulate the NIC: XNet's encrypted secure sockets only work with
Insignia.
Local dev server (set up 2026-12-17): newserv's prebuilt Windows release `v2026-12-10` (build `8de7553e`), from
`release.zip` on its GitHub releases page, unpacked to `private\newserv\` (gitignored; the macOS binary and the
`__MACOSX` folder are left out). `system\config.default.json` is the stock config. `system\config.json` changes:
`ServerName` `phorever-dev`, `LocalAddress` and `ExternalAddress` `127.0.0.1`, `DNSServerPort` 0, the
`PortConfiguration` entries trimmed to `"xb": [["127.0.0.1", 9500], "xb", "game_server"]`, and `IPStackListen`,
`PPPStackListen` and `PPPRawListen` set to `[]`. With only loopback listeners, Windows Firewall never prompts and nothing
is reachable from the LAN. Run it from `private\newserv\` (`.\newserv-windows.exe`): in a terminal it opens its
interactive shell (`help` lists the commands). On Windows, a NUL stdin counts as a terminal, so the shell starts, reads
EOF and shuts the server down. For a headless run, give it a pipe (`sleep N | ./newserv-windows.exe` in Git Bash). The
shell doesn't run, and the server keeps running after the pipe closes, so stop it by its PID. Checked: it logs
`Listening on 127.0.0.1:9500 as TG-9500-XB_V3-xb-game_server`, and a TCP connect gets the 256-byte `17` server init
(the "DreamCast Port Map. Copyright SEGA" banner, then the encryption keys). PSO connects to `[Online] Server` in
`pso.ini` (default `127.0.0.1:9500`, written on first run; `PSO_SERVER` in the environment wins).
How PSO finds its server (found 2026-12-17, static analysis of `default.xbe`): through the Xbox Live logon's service
list, not DNS or matchmaking.
1. `0x29E410` fills the service ID array at `0x633CD4` with `{9, 6, 8, 0x4D53004A}`. The last ID is PSO's title ID:
   Sega's game server, run as a Live title service.
2. `0x29EB6F` calls `XOnlineLogon(users 0x633ADC, services 0x633CD4, 4, event, &task 0x633C5C)` (thunk `0x3CBDA1`).
3. `0x29EDB9` (one ID at a time) and `0x29F1BC` call `XOnlineGetServiceInfo(id, out)` (thunk `0x3CBDC6`). Its results
   are 12-byte records at `0x633C94` (`XONLINE_SERVICE_INFO`: `+0` ID, `+4` IN_ADDR, `+8` WORD port). The title
   service is entry 3: IP at `0x633CBC`, port at `0x633CC0`. The error codes it checks are `0x80151100`-`0x80151102`
   and `0x80150007`.
4. `0x2BCDC9` formats that IP with `"%d.%d.%d.%d"` into `0x735AA8` and passes it and the port to `0x2DCA70` ->
   `0x2AD270`. A name that starts with a digit is parsed as a dotted IP into the connection's `+0x1C`; any other name
   goes to `XNetDnsLookup` (via `0x302280`). Then PSO's socket wrapper (`0x301E10`) runs `socket(2,1,0)` + `connect`.
   The server connection has no `XNetXnAddrToInAddr` step, because a Live service's IN_ADDR is used directly.
   The `.rdata` names `game01.st-pso.games.sega.net` (`0x43302C`) and `sg107634.sonicteam.com` (`0x433014`) have no
   code references by address; they're likely dev leftovers.
So for newserv, an `XOnlineGetServiceInfo` replacement that returns newserv's IP and port for `0x4D53004A`, plus XNet
sockets forwarded to Winsock, should be enough to reach its login.
The other XNet/XOnline state PSO keeps: it loops on `XNetGetTitleXnAddr(0x633C18)` (`0x29EEAA`) until the address is
ready, then copies the 0x24-byte XNADDR to `0x633BA8`. It registers a fixed key with `XNetRegisterKey(0x633B68,
0x633BF8)` (`0x2A0230`): XNKID and XNKEY are copied from `.data` `0x547B68` (24 bytes), with `0x80` OR'd into the
XNKID's first byte. `XNetUnregisterKey` is at `0x29F2AE`. `XNetXnAddrToInAddr(xnaddr, 0x633B68, out)` (`0x29F5F0`,
which logs `"XnAddrToInaddr (...)"`) appears only on the per-player path (`0x2C23E9`/`0x2C2536`, player slots at
`0x726980` + 0x4C each). That path also opens UDP `socket(2,2,0xFE)`, IPPROTO_VDP, so it's probably peer-to-peer voice
chat. It's out of scope for reaching newserv.

XNet API in the XBE. Each export is a thunk in the `XNET` section (`0x3E4D20`): `mov ecx,[0x599FEC]` (the XNet socket
object), then a jump into a method, which returns `0x276D` (`WSANOTINITIALISED`) if XNet isn't started. Names come
from the arguments at PSO's call sites; every address is already a generated `sub_` function, so each can be
replaced through `manual_functions.json`. PSO's socket wrapper is `0x3013A0`-`0x302450`, with a 16-entry socket
table at `0x58A3A8` (0x30 bytes each).

| Address | Function | PSO call sites / evidence |
|---|---|---|
| `0x3E5142` | `XNetStartup(params)` | `0x3013DD`, params size 0x0C |
| `0x3E5159` | `WSAStartup(0x202, &wsa)` | `0x3013F0` |
| `0x3E5247` | `XNetCleanup` | `0x30146E` |
| `0x3E5254` | `WSACleanup` | `0x301469` |
| `0x3E4E1C` | `socket(af, type, proto)` | TCP `(2,1,0)` `0x301DF2`; UDP `(2,2,0)` `0x301F2F`; VDP `(2,2,0xFE)` `0x302033` |
| `0x3E4E27` | `closesocket(s)` | `0x301EAF`, `0x302103`, `0x30216B` |
| `0x3E4E32` | `shutdown(s, how)` | how 1 then 2, `0x302151`/`0x30215C` |
| `0x3E4E48` | `setsockopt(s, SOL_SOCKET, SO_SNDBUF, ...)` | `0x301DA2`; real thunk at `0x3E4E4C` |
| `0x3E4E57` | `getsockopt(s, SOL_SOCKET, SO_RCVBUF, &v, &len)` | `0x301D33`; real thunk at `0x3E4E5B` |
| `0x3E4E66` | `bind(s, addr, 16)` | `0x301F86`, `0x30208A` |
| `0x3E4E71` | `connect(s, addr, 16)` | `0x301E54` |
| `0x3E4E7C` | `select(n, read 0x58A2A0, write 0x58A198, except 0x58A090, timeout)` | `0x301942`, `0x301989`, `0x3019D9` |
| `0x3E4EA5` | `recv(s, buf, len, 0)` | `0x301557`, after `__WSAFDIsSet` |
| `0x3E4EBF` | `recvfrom(s, buf, len, 0, &from, &fromlen)` | `0x3016CF`, `0x30184F` |
| `0x3E4ECE` | `send(s, buf, len, 0)` | `0x301AB8`, one call per buffer |
| `0x3E4EE8` | `sendto(s, buf, len, 0, &to, 16)` | `0x301BFF`, `0x301CBF` |
| `0x3E52E4` | `WSAGetLastError` | 9 sites after failed calls |
| `0x3E52E9` | `__WSAFDIsSet(s, set)` | `0x301540`, `0x3016A4`, `0x301824` |
| `0x3E4DEF` | `XNetDnsLookup(host, event, &xndns)` | `0x3022C1` |
| `0x3E4E06` | `XNetDnsRelease(xndns)` | `0x3022DE` and 3 more |
| `0x3E4E11` | `XNetGetTitleXnAddr(&xnaddr)` | `0x29EEAA` |
| `0x3E4DC2` | `XNetRegisterKey(&kid, &key)` | `0x2A0287` |
| `0x3E4DCD` | `XNetUnregisterKey(&kid)` | `0x29F2AE` |
| `0x3E4DD8` | `XNetXnAddrToInAddr(&xna, &kid, &ina)` | `0x29F5F8` |
| `0x3E4F31` | probably `XNetUnregisterInAddr(ina)` | `0x2AD225`, frees the per-player connection's `+0x86C` |

XOnline's own code also calls these thunks to reach the Live servers, so any socket replacement serves XOnline as
well as PSO.

PSO's Live module (traced 2026-12-17). Everything sits in `0x29C000`-`0x2A1400`; state is in `0x633AC8`-`0x633CE4`.
- Startup `0x29E350`: `0x29E410` (fills the service IDs), `0x3013A0` (`XNetStartup` + `WSAStartup`),
  `XOnlineStartup(NULL)`, then a critical section at `0x633C3C`. Shutdown `0x29E3D0`: `XOnlineCleanup`, then
  `0x301460` (`WSACleanup` + `XNetCleanup`). Networking starts only here, not at boot.
- Logon `0x29EB00`, called from the connect flow at `0x2D52DD`. It returns 0 on success, 7 for success with a Live
  message, or an error code that the caller stores in `[0x72573C]+0x24`.
  1. `XNetGetEthernetLinkStatus` (`0x33BFA0`, in `.text`; it reads the kernel's `PhyGetLinkState`) returns 0 -> result 1.
     `src/main.c` defaults `RECOMP_ETH_LINK=0`, so today the logon fails here.
  2. `XOnlineLogon(users 0x633ADC (4 x 0x70; the chosen user is copied from 0x633AF8), services 0x633CD4, 4, NULL,
     &0x633C5C)` must return `S_OK`. `0x80150008` gives NO MEMORY, `0x80150009` BUSY, `0x80151000` NO CONNECTION.
  3. Spins (calling `0x16C0F0` once per frame) until `XOnlineTaskContinue(task)` is non-zero. Then
     `XOnlineLogonTaskGetResults` must return `0x1510F0` (`XONLINE_S_LOGON_CONNECTION_ESTABLISHED`);
     `0x80151001`-`0x80151006` map to CANNOT ACCESS SERVICE, CONNECTION LOST, KICKED, SERVERS TOO BUSY, UPDATE REQUIRED
     and INVALID USER.
  4. `XOnlineGetLogonUsers()`: the first user with a non-zero XUID. Its `+0x6C` HRESULT: 0 means "All Services SUCCESS",
     `0x1512F0` "User has Message" (result 7), `0x80151200` Account Management (result 8). In its `+0x08` flags,
     `0x10000` sets bit 1 of `0x633AE8`, and `0x40000` gives result 9.
  5. `XOnlineGetServiceInfo` for all 4 IDs. `0x80151100` (NOT REQUESTED) and `0x80150007` (INTERNAL ERROR) fail, and so does
     `0x80151102` (TEMPORARILY UNAVAILABLE). `0x80151101` (NOT AUTHORIZED) on the title service gives result 3, which is
     probably the Hunter's License purchase path: Live authorized the title service only for subscribers. Any other
     code passes.
  6. `0x29FB90` (`XOnlineNotificationSetState`, presence), `0x29F650` (`XOnlineFriendsStartup` + `Enumerate`),
     `XOnlineMutelistStartup(NULL, &0x633C64)`, `0x29F590` (`XOnlineMutelistGet`). It then spins until the per-frame pump
     has finished the mute-list task (`0x633BD8` = 0) and closes the mute-list startup task.
  7. Spins until `XNetGetTitleXnAddr(0x633C18)` is non-zero (not PENDING), copies the XNADDR to `0x633BA8`, then calls
     `XNetRegisterKey` (`0x2A0230`).
- After the logon, the connect flow verifies the character name (`0x2A0130`: two wide copies of `char+0x370` ->
  `0x3CC019`, probably `XOnlineStringVerify`, waiting on the task); a failure gives result 9. Then
  `0x2BCDC9`/`0x2BCE0A` connects to the title service's IP and port.
- `0x29EF50` is a shorter logon (logon + title-service info + register key; no friends or mute list) used by the menu
  module (`0x29C580`, called from the `0x293A30` jump table; probably the Hunter's License/account screens).
- The per-frame pump `0x29E670` calls `XOnlineTaskContinue` on every open task. Each has a flag and a handle:
  logon `0x633BCC`/`0x633C5C` (`LogonTaskGetResults` every frame: `0x1510F0` stays connected, `0x80151001`-`5` set
  the lost/kicked states in `0x633AE4`); `0x633BD0`/`0x633C60` (started by `0x3CBFE9`); `0x633BF0`/`0x633C80` (started by
  `0x3CBEAA` at `0x2DADB9`); mute list `0x633BD4`/`0x633BD8`; friends `0x633BDC`/`0x633BE0` (on `0x1500F1`,
  `FriendsGetLatest(user, 100, 0x633C58)`); offering enumerate `0x633BE4`; offering details `0x633BE8`; purchase
  `0x633BEC`. A task counts as finished when `XOnlineTaskContinue` returns non-zero (`0x1500F1`, results available,
  is checked explicitly), and PSO then calls `XOnlineTaskClose`. Leaving online play (`0x29F280` > `0x29F6A0`) spins until
  the friends startup task returns `0x1500F2` (idle), then, after `0x3CBEDA`, until the enumeration returns `0x1500F0`
  (success); see pass 75. The current user index is `0x633C88`.

XOnline API that PSO calls. Each is a thunk in the `XONLINE` section (`0x3CBD80`): `mov ecx,[0x599FDC]` (the XOnline
object), then a jump into the method. Names come from the arguments and the debug strings; "Args" is the stdcall
byte count a replacement must pop (plus 4 for the return address).

| Address | Function | Args |
|---|---|---|
| `0x3CC1F9` / `0x3CC2DA` | `XOnlineStartup(NULL)` / `XOnlineCleanup()` | 4 / 0 |
| `0x3CBD80` / `0x3CBD8B` | `XOnlineTaskContinue(h)` / `XOnlineTaskClose(h)` | 4 / 4 |
| `0x3CBD96` | `XOnlineGetUsers` (already replaced at its method `0x3CD1C1`) | 8 |
| `0x3CBDA1` / `0x3CBDB0` | `XOnlineLogon(users, ids, n, event, &task)` / `XOnlineLogonTaskGetResults(task)` | 0x14 / 4 |
| `0x3CBDBB` | `XOnlineGetLogonUsers()` -> 4 x 0x70 `XONLINE_USER` | 0 |
| `0x3CBDC6` | `XOnlineGetServiceInfo(id, &info)` | 8 |
| `0x3CBE86` | `XOnlineNotificationSetState(user, flags, XNKID, cb, pb)` | 0x18 |
| `0x3CBEB9` | probably `XOnlineNotificationIsPending(user, type)` (result unused) | 8 |
| `0x3CBF9A` / `0x3CBF8B` | `XOnlineMutelistStartup(event, &task)` / `XOnlineMutelistGet(user, 250, event, &task, buf, &n)` | 8 / 0x18 |
| `0x3CBFA5`, `0x3CBFC7` | `XOnlineMutelistAdd` / `Remove(user, XUID)` (which is which unchecked) | 0x10 |
| `0x3CBEC4` / `0x3CBECF` | `XOnlineFriendsStartup(event, &task)` / `XOnlineFriendsEnumerate(user, event, &task)` | 8 / 0xC |
| `0x3CBEE5` / `0x3CBEDA` | `XOnlineFriendsGetLatest(user, 100, buf)` / `XOnlineFriendsEnumerateFinish(task)` | 0xC / 4 |
| `0x3CBF80` | `XOnlineFriendsGetAcceptedGameInvite(&inv)`, `S_FALSE` (1) = none | 4 |
| `0x3CBE70`, `0x3CBE7B` | title ID -> BOOL (`XOnlineTitleIdIsSameTitle`-like) | 4 |
| `0x3CBEF0` | probably `XOnlineFriendsGetTitleName(titleID, lang, 0x29, buf)` | 0x10 |
| `0x3CBEFB`, `0x3CBF06`, `0x3CBF28`, `0x3CBF49`, `0x3CBF6A`, `0x3CBF75`, `0x3CBFE9` | friends actions from menus (remove, request, answer, invite, ...), not yet named | 8, 0x10, 0x14, 0x14, 0xC, 0xC, 0x20 |
| `0x3CBE65` / `0x3CBE4B` / `0x3CBE5A` | `XOnlineOfferingEnumerateMaxSize` / `Enumerate` / `EnumerateGetResults` | 8 / 0x18 / 0x10 |
| `0x3CBE35` / `0x3CBDFD` / `0x3CBE2A` | `XOnlineOfferingDetailsMaxSize` / `Details` / `DetailsGetResults` | 4 / 0x24 / 8 |
| `0x3CBE40` / `0x3CBDDC` | `XOnlineOfferingPriceFormat` / `XOnlineOfferingPurchase(user, offerID, event, &task)` | 0x10 / 0x14 |
| `0x3CC019` | probably `XOnlineStringVerify` (character name, `0x2A0130`) | 0xC |
| `0x3CBEAA` | unknown; starts the `0x633C80` task from `0x2DADB9` (args `0, 4, &x, 0, &task`) | 0x14 |
| `0x3CBDD1` | unknown; called with 0 from `0x1F0A1` | 4 |

Peer channels and voice chat (traced 2026-12-17, static analysis; nothing implemented). GameCube PSO has no voice chat,
so the decomp doesn't cover any of this.
- When a player joins (`0x2C2380`, per player slot `0x726980` + 0x4C each), PSO makes two direct channels to that
  player. Both use the address `XNetXnAddrToInAddr` gives for the player's XNADDR (`0x2AD1A0`, which logs
  `"SetXnaddr error"` on failure), stored big-endian at the channel's `+0x1C`. Ports are `+0x20` local, `+0x22` remote:
  - `TVdpPacket` (vtable `0x441990`, list `[0x723F60]`): a VDP socket `(2,2,0xFE)` (`0x301FE0`) on UDP port
    5000 + client ID at each end. Voice only.
  - Plain UDP (vtable `0x4419B8`, list `[0x723F5C]`): `(2,2,0)` (`0x301EE0`) on port 4000 + client ID. Peer-to-peer game
    commands.
- Game commands go through the server or peer-to-peer, by the `disable_udp` byte of the join-game command
  (`0x2C0660` stores it in `[0x635C20]`). `0x2DD700`: 1 sends through the server, anything else appends to every
  plain-UDP channel (`0x2D7CD0`). newserv always sends 1, so games go through it (as in the two-client test), and the
  UDP channels stay unused.
- Voice is always peer-to-peer. `0x29C3A0` packs the frames waiting in `0x633A7C` (frame size `[0x633A74]`, count
  `[0x633A78]`) into a `6xB3` subcommand (`B3`, size/4, client ID, u32 byte count, frames). It sends one copy to each
  voice user in the 12 slots at `0x633A40`, skipping those with `+0x20 & 3` (probably muted). `0x2DDC10` finds the
  player's `TVdpPacket` (`0x2D7DC0` appends, at most 0x3F4 bytes), and the per-frame flush (`0x2DD8E0` -> `0x2D7E10`)
  sends it over VDP. Voice never goes to the server, although newserv knows `6xB3` (10-byte frames).
- Voice state goes through the server: `6xB4` (`B4 02`, client ID, u32), sent with `0x2DD700` from `0x29C347`. The
  value is 0 when bit 0 of `[0x633AE8]` is set, else the voice user's `+0x28`.
- Classes by name string: `TVoiceChatManager`, `TVoiceChatUser`, `TVoiceCreation`, `TVdpSocket`. The XBE links the
  XDK's `XVOICE` library (1.0.4831), so the codec is in the generated code.
What voice would need:
- `XNetXnAddrToInAddr` that returns a reachable IP for a player's XNADDR. Our `XNetGetTitleXnAddr` reports 127.0.0.1,
  which newserv passes on to the others in each player's lobby data. On one PC, answering 127.0.0.1 should be enough
  (the ports differ by client ID); untested. Across machines each client would report its own LAN or public address, and over the internet UDP
  5000-5003 must get through NAT (port forwarding, or both ends sending first so the NATs open).
- VDP sockets as plain UDP, as now. VDP's header (per the XDK, a 2-byte game-data length, unencrypted voice after it) is
  XNet's own framing; both ends are ours, so it doesn't matter.
- The Xbox Communicator: the game must see a headset on a controller port, with PC microphone input and earpiece
  output. That's the bulk of the work. How PSO finds and opens the headset (XPP, `XInputOpen` with the voice device
  types, DSOUND/XVOICE media objects) isn't traced yet.
Related risk: server command `B2` (handler `0x2DC980`, table `0x57C660` of command -> handler pairs) runs code the
server sends and answers with `B3`. newserv uses it for its client patches ("Patches" in its menu). In our build that
code isn't in the generated set, so it would fail as an `[ICALL]`. Don't use newserv patches until this is handled.

Open questions:
- ~~Where are XNet's socket functions in the XBE?~~ See the table above.
- ~~Does PSO find its server through XOnline matchmaking or a hardcoded hostname?~~ Neither: `XOnlineGetServiceInfo` for
  its title service, above.
- ~~What does PSO need from the rest of the logon before it moves on to `XOnlineGetServiceInfo`?~~ See "PSO's Live
  module" above.
- ~~Which build is it?~~ US disc `4OED`: its memory allocator addresses match newserv's table.
- ~~Does voice chat go through newserv?~~ No: voice is peer-to-peer over VDP; only its state (`6xB4`) uses the server.
  See "Peer channels and voice chat" above.
- Should the game catch up after a late frame? Today it slows down, as on the console (pass 32). It was put off until two
  clients could play through newserv, which they now can. newserv's source shows no frame-rate check, only a ping after 30 s of silence and
  a disconnect after 60 s, but some commands give durations in frames, so a slow client falls behind the others. If
  added: shorten only the flip wait, never average more than 30 fps, win back a few frames at most, and forget the
  rest after loading or a long stall. Also find out what PSO uses its server time offset (`B1`, in frames) for.
