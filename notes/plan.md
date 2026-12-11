# PSO Recomp Plan

Goal: boot Phantasy Star Online Episode I & II (Xbox) to the title screen as a native
64-bit Windows executable.
Long-term goal: fake the Xbox Live sign-in and connect to [newserv](https://github.com/fuzziqersoftware/newserv).

Tool: [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) (sp00nznet). It translates the
XBE's x86 code to C ahead of time. Only the Xbox kernel is replaced (with Win32). The
statically linked XDK libraries (D3D8, DSOUND, XAPI, XNet, XOnline) are recompiled along with
the game and drive emulated hardware: an NV2A pushbuffer executor, the MCPX APU and USB OHCI.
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
- [x] `tools.disasm --text-only --extra-sections D3D,D3DX,DSOUND,XONLINE,XNET,PSGSFD00,PSGSFD_I,PSGSFD_B,PSGSFD_P,XPP`
      (without the extra sections every XDK function becomes a no-op stub)
- [x] `tools.func_id`
- [x] `tools.abi_analysis` (don't skip)
- [ ] Optional: Ghidra naming (`run_ghidra.sh`, then `merge_names.py --apply`)
- [x] `tools.recomp --all --split 250 --gen-dir <repo>\src\recomp\gen`
      (`--split 1000` can run out of memory)
- [x] Record the XDK version that `xbe_parser` reports, and anything `func_id` or `recomp`
      can't resolve, in `notes/`. (See `notes/recomp-report.md`.)
- Check: the `recomp_*.c` files are generated and the reports are written down.

### 4. First build
- [x] `cmake --build build --config Release` (about 4 min, 101 warnings, 0 errors).
- Check: `build\Release\<project>.exe` is produced (crashing on launch is expected).

### 5. Boot loop (run → trap/crash → fix → repeat)
Fixes go in `src/recomp/recomp_manual.c` (function overrides, registered in the
manual lookup table) or in the dispatch table. Log every fix in `notes/` with the reason.

Run from the repo root. `src/main.c` sets the runtime switches PSO needs as defaults
(why: `notes/recomp-report.md`, passes 2-4). Seeds from observed ICALL
misses go in `config/seed_functions.json`.

Checkpoints:
- [x] Reaches `main`
- [x] Gets past Xbox Live startup (2026-12-11, run25). Two parts:
      dashboard version check passes with copies of `dashupdate.xbe` at
      `private\disc\xboxdash.xbe` and `private\disc\XODash\xonlinedash.xbe`;
      `XOnlineGetUsers` (`sub_003CD1C1`) is replaced in `src/xonline_shim.c` with one
      fake account ("Hunter"), so PSO reaches GAME DATA / GAMERTAG select instead of
      launching the dashboard's account signup. The recompile must pass
      `--exclude-manual ..\src\xonline_shim.c`; sign-in for newserv goes in the same file.
- [x] D3D device created
- [x] First file read from disc
- [x] First frame presented (anything on screen): Now Loading, SEGA, Sofdec/ADX logos (2026-12-11)

### 6. Title screen
- [ ] Fix textures / render states until it matches xemu.
      Title screen reached and renders plausibly (2026-12-11, run17); not yet compared
      side by side with xemu.
- Check: title screen looks the same as in xemu, side by side.

## Out of scope for now
Audio correctness, input, save data, and online play. Online play is the long-term goal,
covered below.

## Later: online via newserv
newserv already handles the PSO Xbox login (commands `DB`, `9A`, `9E`) and keys Xbox
accounts on gamertag, user ID and account ID. Approach: override XNet's Winsock-style
functions (`socket`/`connect`/`send`/`recv`, `XNetGetTitleXnAddr`, …) and forward them to
real Winsock. Fake the `XOnline*` sign-in with a made-up gamertag, user ID and XNADDR (the
Xbox network address). Don't emulate the NIC: XNet's encrypted secure sockets only work with
Insignia.
Open questions:
- Where are XNet's socket functions in the XBE?
- Does PSO find its server through XOnline matchmaking or a hardcoded hostname?
- Which build is it: US disc `4OED` or title update `4OEU`?
