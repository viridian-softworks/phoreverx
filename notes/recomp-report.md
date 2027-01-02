# Recomp pipeline report

Run from `sdk/` with `..\.venv\Scripts\python.exe`. Raw logs: `notes/logs/` (not committed).

## xbe_parser

`-m tools.xbe_parser ..\private\disc\default.xbe --json ..\private\disc\default_analysis.json`

The JSON **must** be named `default_analysis.json` (`<xbe stem>_analysis.json`), or disasm
won't find it.

- Title `PSO`, Title ID `0x4D53004A`, North America, built 2003-03-04, cert 2003-03-17.
- Debug path: `D:\Xbox\PsoV3\dsp\Release(Product US)\default.exe`.
- Entry point `0x00311FAE`, base `0x00010000`, image size 7.38 MB.
- XDK build 4831 for all 10 libraries (matches plan).
- 149 kernel imports.
- 18 sections. The code sections besides `.text` are:
  - `D3D`, `D3DX`, `DSOUND`, `XPP` (XDK graphics, audio, input)
  - `XONLINE`, `XNET` (Xbox Live and networking; what we hook later)
  - `PSGSFD00`, `PSGSFD_I`, `PSGSFD_B`, `PSGSFD_P` (CRI Sofdec movie decoder)
  - `DOLBY` (Dolby DSP microcode, not x86), `XON_RD` (XOnline read-only data)

The game's disc paths are `D:\dvd\...`, so the game dir is `private\disc` (which holds
`default.xbe` and `dvd\`).

## disasm

`-m tools.disasm ..\private\disc\default.xbe --text-only --extra-sections D3D,D3DX,DSOUND,XONLINE,XNET,PSGSFD00,PSGSFD_I,PSGSFD_B,PSGSFD_P,XPP -v`

`--text-only` alone would sweep only `.text`. Every XDK function would then become a
no-op stub that returns without running (see `sdk/tools/disasm/test_unswept_section_warning.py`).
So the library sections are added back explicitly. `DOLBY` and `XON_RD` are left out because
they aren't x86 code.

- 24,987 functions in 121 s. By section: `.text` 23,034; D3D 256; DSOUND 440; XNET 403;
  XONLINE 530; XPP 276; PSGSFD00 30; PSGSFD_B 4; PSGSFD_I 1; PSGSFD_P 1.
- The Sofdec sections are each reached by at least one function. The SDK docs warn that
  `PSGSFD_I`/`_P` are entered only through a table in `.data`, so check this if movies fail.

## func_id

- 12 CRT signatures matched. The rest is keyword and vtable heuristics (e.g. 687
  "game_network", 3 "game_vehicle"); 11,538 are unknown. These categories are only labels.
  None of the XDK functions got a real name.

## abi_analysis

- 24,987 entries, 5,357 detected as `thiscall`.

## recomp

`-m tools.recomp ..\private\disc\default.xbe --all --split 250 --gen-dir ..\src\recomp\gen`

- SEH helpers found: `__SEH_prolog` 0x00319D3C and 0x00374758, `__SEH_epilog` 0x00319D77.
- `setjmp` / `longjmp` were not found.
- Two functions were extended over inline jump tables (0x001A1F40, 0x001D8EC0).
- Took 875 s to load and analyse (about 15 min, peaking near 1.8 GB), then 44 s to translate.
- 25,003 functions (disasm's 24,987 plus 16 recovered jump-table arms), 0 failed.
  That is 2.7 M lines of C in 101 `recomp_NNNN.c` files, plus `recomp_dispatch.c`,
  `recomp_funcs.h`, `recomp_types.h` and `recomp_stubs_unresolved.c`.
- 1 unresolved call target, stubbed: `0x001D8E84` (called, but not detected as a function).
  Run with `RECOMP_STUB_LOG=1` to log the first time it's reached.
- 7 unimplemented instructions, emitted as `RECOMP_UNIMPL` runtime calls:
  `cli` and `sti` x2 (e.g. 0x003161EC and 0x003161F3), `int` (0x0041BDA0), `iretd` (0x002BD051),
  `verr` (0x0041BD4E). The ones at 0x0041xxxx are in `.rdata` range, so they're probably data
  mis-decoded as code. The `cli`/`sti` pair is near the entry point (0x00311FAE) and is worth
  checking if boot hangs early.
- Running it through an agent shell tool is unreliable (the output got lost). Run it from a normal
  terminal and expect about 15 minutes.

## First run (2026-12-11)

`build\Release\pso_recomp.exe`, run from the repo root with `RECOMP_ETH_LINK=0` and
`RECOMP_STUB_LOG=1`, killed after 60 s. Log: `notes/logs/run1.err.log`.

What works: the XBE loads, the 149 kernel thunks all resolve, and the CRT starts.
TDATA/UDATA for `4d53004a` are created, and the game opens every file under `d:\dvd\`
(probably building a file table). No crash.

Where it stops: worker thread #5 (`PsCreateSystemThreadEx` with ctx `0x00350390`) spins on
`NtYieldExecution` (kernel ordinal 238), about 70 M calls in 60 s. It's probably waiting
for work that never happens because of the failures below.

Indirect calls (ICALLs) to functions disasm never detected, so there's no generated code for them:
- `0x00342760` and `0x003427D0`: start routines for worker threads #3 and #4 (passed as ctx1 to the
  thread trampoline `0x0030EF5C`). Both threads exit immediately.
- `0x003FB09C`: in the XPP (input) section.

Next fix: seed these as functions and recompile (`tools.recomp.icall_feedback`, or a
hand-written `[{"start": "0x00342760"}, ...]` passed to `disasm --seed-functions`).

## Pass 2: seeded functions (2026-12-11)

Seeds are in `config/seed_functions.json` (the 3 run-1 ICALL misses), passed to disasm with
`--seed-functions ..\config\seed_functions.json`. All three became real functions:
`0x00342760` (112 bytes), `0x003427D0` (144 bytes), `0x003FB09C` (264 bytes). Disasm found
24,988 functions and recomp translated 25,004, 0 failed. The recompile took 19 min, the build 5 min.

What the two thread routines do (disassembled):
- Thread #3, `0x00342760`, is the VBlank tick. It calls `0x0039EC60` (D3D
  `BlockUntilVerticalBlank`, which waits on the KEVENT at device+0x2554), bumps a counter at
  `[0x5AC2EC]`, runs the slot-2 callbacks (`0x00349E30`), and resumes the thread whose handle
  is at `[0x7617B4]`.
- Thread #4, `0x003427D0`, is the frame tick. It bumps `[0x5AC2F0]`, runs the slot-5
  callbacks, can change that thread's priority, runs an optional callback (`[0x5AC2F8]`), and
  suspends the thread at `[0x7617B4]`.

Runs (60 s unless noted, logs `notes/logs/runN.err.log`):
- **run2** (seeds only): no ICALL failures, and the threads stay alive. But the VBlank wait
  returns at once, so #3 and #4 spin through suspend/resume (about 23 M calls each), which
  slows the main thread's file scan to about 40%.
- **run3** (`RECOMP_VBLANK=paced`): VBlanks fire and D3D's interrupt handler handles them,
  but the spin continues. The VBlank KEVENT was built by D3D writing its header directly, so
  the runtime doesn't recognise it, and every wait on it fails immediately.
- **run4** (`RECOMP_VBLANK=paced` + `RECOMP_TITLE_KEVENTS=1`): the spin is gone. Suspend and
  resume run about 2.5 k times a minute, once per VBlank, and the runtime logs
  `event 0x003AD0E4 built by the title: host event created`.
- **run5** (same switches, 180 s): the file scan finishes (2,242 files). Then thread #5
  (`0x00350390`) is spawned, the first real data read happens (`0x0030F764`, 7,432 bytes,
  magic `?XVM`, a PSO texture archive), and after that thread #5 spins on `NtYieldExecution`
  (137 M calls). That's the same symptom as run1 thread #5, so it's waiting for something
  else now.

Also seen: in run5 the two `NtCreateEvent` calls (handle_ptr 0x00FFFAD8 and 0x00FFFAE0) both
report host handle `0x00002678`. If two distinct events really get the same handle, any wait on
them is wrong. Worth checking.

Required environment for now: `RECOMP_ETH_LINK=0 RECOMP_VBLANK=paced RECOMP_TITLE_KEVENTS=1`.

## Pass 3: switches and the GPU fence stall (2026-12-11)

`src/main.c` now sets `RECOMP_ETH_LINK=0`, `RECOMP_VBLANK=paced` and `RECOMP_TITLE_KEVENTS=1` as
defaults (only if they aren't already in the environment).

Settled:
- **Duplicate NtCreateEvent handle (0x2678): benign.** Windows only hands out a live handle
  value once, so the first event was closed before the second was created. Per-call kernel
  logging is throttled by then, so the close wasn't printed.
- **Thread #5 (`0x00350390`) is the async file-request worker.** It polls a 32-slot table at
  `0x749020` (0x6C bytes per slot), services slots whose state is 1, and yields while
  `[0x5ACC84]` is set. The `NtYieldExecution` loop is by design.
- **`[0x7617B4]` is thread #4's own handle.** Thread #4 suspends itself each frame and thread
  #3 resumes it every VBlank. The main thread is never suspended.
- **The disc scan is just slow**, about 18 files/s, so roughly 2 min for 2,242 files. That's not
  host scheduling: pinning to one core (`RECOMP_GUEST_CPUS=0`) changed nothing, and
  `RECOMP_GUEST_LOCK=1` deadlocked (0 files).

The current stall (watchdog runs 9-12, `RECOMP_WATCHDOG_SECS=240`):
- After the scan, the main thread is in D3D's Present path: game `0x002FE9EC` ->
  `0x003A0A32` -> `0x003A0940` -> `0x003A0040` -> `0x0039E950` -> `0x0039E640`.
  `0x0039E640` is the fence wait, `BlockOnTime(time, flags)`, spinning in the loop at
  `0x0039E740`.
- The D3D device is static at `0x003AAB90` (pointer at `[0x003AA3E0]`). The current fence
  ("time") is at device+0x30, and device+0x34 points to the GPU-written completed fence at
  `0x80001000`.
- At the hang the current fence is 11 and the GPU-completed fence is **3**. D3D waits for 9.
- Without `RECOMP_PB_EXEC=1` nothing executes the pushbuffer at all. With it (plus
  `RECOMP_PGRAPH_TRAP=1`) there is 1 clear, 1 flip, 3 software-method traps (NOP data 0x09,
  0x09, 0x28), 239 unhandled methods (140 distinct; top: 0x0100 x21, 0x0110 x11, 0x0394/0x0398
  x8, 0x1D78/0x1D84 x4), and `USER PUT=GET=0x2A6C`. So the GPU consumed everything kicked, but
  the completed fence stopped at 3. Frame dumps (`RECOMP_FB_DUMP`) are black.

Next: find why fences 4..11 don't land. Either D3D still holds them unkicked (check
`0x0039E590` KickOff and the `0x0039E2D0` distance check in `0x0039E640`), or the executor
skips the semaphore releases (check `RECOMP_PB_EXEC_VERBOSE` for 0x1D6C/0x1D70 after PUT
0x2A6C).

## Pass 4: fence stall fixed, first frames (2026-12-11)

**Cause:** the executor writes `BACK_END_WRITE_SEMAPHORE_RELEASE` (0x1D70) only to an address
the *game project* registers with `nv2a_pb_set_semaphore_target()` (`sdk/src/kernel/nv2a_backend.h`;
nothing in the SDK calls it). We never did, so every release was dropped, the completed fence
stayed at 3, and D3D's fence wait spun forever. Fix in `src/main.c`:
`nv2a_pb_set_semaphore_target(0x80001000)`. That's the word device+0x34 points at, and it is
the first contiguous allocation, so the address is stable.

**Then:** DirectSound crashed with an access violation in its DSP effects-image download
(`0x003B18FA` -> `0x003B63B4`, garbage pointer `0x8B0C246C` from the zeroed APU aperture).
`RECOMP_AC97_READY=1` (emulated APU) fixes it.

**Now (run16, no env overrides, 220 s):** the "Now Loading" screen, then "Presented by SEGA",
then the Sofdec/ADX splash, all rendered correctly (frame dumps in `notes/logs/fb/`).
It reaches 912 flips at about 6-14 fps. The main thread is in the game's frame-pacing wait
(`0x003420D2`), so it's running, just slow. The executor reports 148 distinct unhandled methods.

`src/main.c` defaults are now: `RECOMP_ETH_LINK=0 RECOMP_VBLANK=paced RECOMP_TITLE_KEVENTS=1
RECOMP_PB_EXEC=1 RECOMP_PGRAPH_TRAP=1 RECOMP_AC97_READY=1`.

Open issues: low frame rate (software rasteriser plus one core burned by the file worker's
yield loop); the 2-minute disc scan; no window yet (`RECOMP_FB_WINDOW` or
`RECOMP_D3D_PRESENT` not tried).

## Pass 5: title screen (2026-12-11)

Run17 with `RECOMP_FB_WINDOW=1` (live window) for 6 min: the title screen ("PHANTASY STAR
ONLINE EPISODE I&II", emblem, scrolling text, PRESS START BUTTON, (c) line) appears about
30 s after the scan and stays up for about 2.5 min. Then it cycles to what looks like an
attract or intro sequence (dark screen with the title in text) and comes back. 1,888 flips at
about 6.6 fps. No input has been tested yet. Frame dumps: `notes/logs/fb/run17*`.

## Pass 6: into the game (2026-12-11)

Character creation, save and load work, and the game reaches the Principal Tyrell scene
(about 13 fps, 998 draws per frame). Two problems on the way:

**Freeze loading into the game (one run).** Near-black screen, a short audio sample looping.
- The main thread polls for `TextEnglish.pr2` (`0x0016DCF0`, waiting for status 3 from
  `0x00341A70`), but the VBlank thread (`0x00342760`) is stuck in `sub_00344500`, a `jmp self`
  that CRI's ring buffer calls on a fatal error (-3). That thread drives all ADX streaming.
- The ring buffer at `0x0075A760` had read index 0 and a free count of `0x31000 + 0x33C`: its
  full size plus the chunk being decoded, so it was reset mid-decode. CRI's lock
  (`0x0034CD00`/`0x0034CD20`) is only a counter, which is safe only on one core. Inferred: the
  main thread did the reset, probably stopping the menu music.
- Fix: `RECOMP_GUEST_CPUS=0` (title threads pinned to one core), now a default in `src/main.c`.
  Two runs out of two got past it. It's a race, so that isn't proof. **It isn't a full fix:**
  see pass 7.

**Black window in the Principal scene.** The game was rendering correctly; the window showed
the wrong surface.
- The SDK presents the biggest surface drawn since the last flip. PSO draws a 1024x1024
  texture (`0x01950000`, pitch 0x1000) before its 640x480 screen, and the window paints an
  unrecognised pitch black.
- Fix, local to the `sdk` submodule: `note_drawn()` in `nv2a_pb_exec.c` prefers a surface with
  the `AvSetDisplayMode` pitch, which `kernel_bridge.c` passes in. Confirmed in game.

Reading guest memory from outside: contiguous memory (framebuffers, pushbuffer) has its own
backing at guest `0x80000000`. The low alias of the same physical address holds other data.

Open: Tyrell says "Are you Nort, the ?", so a class or title name may be missing.

Local SDK edits (this fix and the `ohci.c` give-up deadline) are saved in
`patches/sdk-local.patch`, made against SDK v0.19.0. After a fresh clone, from the repo root:
`git -C sdk apply ../patches/sdk-local.patch`. After changing the SDK again, re-export with
`git -C sdk diff --binary --output=../patches/sdk-local.patch`.

## Pass 7: drawing on the GPU (2026-12-11)

The SDK rasterises on the CPU, which held PSO to 10-13 fps. `src/nv2a_d3d11_backend.c`, a
Direct3D 11 renderer taken from Nightfire-Recomp (MIT, see `THIRD_PARTY_NOTICES.md`), now draws
instead. It's the default; `RECOMP_GPU=cpu` goes back to the SDK's rasteriser.

It needs renderer-interface additions that only exist in that author's SDK fork
(`stefredcore/xboxrecomp` at `ae477a43`). They were three-way merged into our v0.19.0 and are part of
`patches/sdk-local.patch`. Left out: the fork's window, kernel and input changes, and its vertex
program decoder (v0.19.0 has its own). The renderer registers `be_flip` as upstream's
`present_sync`, so the SDK's own back-end tests still hold.

| Scene | CPU | GPU |
|---|---|---|
| Title | ~10 fps | ~57-60 fps |
| GAME DATA | ~12 | ~57-60 |
| Character select (660 draws) | ~10 | ~54-60 |
| Principal Tyrell (998 draws) | ~12 | ~55 |

**Checking it against the CPU:** `RECOMP_GPUBE_SHADOW=1` draws every frame both ways, counts the
pixels that differ and writes images to `logs/compare/`. Add `RECOMP_TEX_BILINEAR=1` and
`RECOMP_GPUBE_MIPMAPS=0`, or texture filtering alone makes them differ. Title and menus match but
for a few dozen pixels. In the Tyrell scene the one visible difference is the glowing pillars,
where the GPU is right: the CPU ignores polygon offset, which gave them a checkerboard pattern.

**The ADX freeze was still there.** One comparison run hung going from the title to GAME DATA, in
`sub_00344500` again, with `RECOMP_GUEST_CPUS=0` on. Pinning to one core only makes the race rare:
Windows can still switch threads mid-decode. Pass 8 fixes it.

Not done: specular, and fog on fixed-function geometry (see pass 11).

## Pass 8: a real lock for CRI's audio (2026-12-11)

**Cause of the ADX freeze.** CRI's lock (`0x00342640` / `0x00342680`) only raises the caller to
priority 15 and starts a spinning thread, so nothing else runs on the console's one CPU. The VBlank
thread's audio tick takes no lock at all. Windows doesn't keep to those priorities, so the main
thread could stop a stream while the tick was decoding it.

**Fix,** in `src/recomp_manual.c`: one real lock around CRI's lock and the two VBlank tick callbacks
(`0x00342450`, `0x00342460`). It's released while `0x003426B0` waits for the frame thread. All five
are only called through pointers, so `recomp_lookup_manual()` catches them and no re-lift is needed.
`RECOMP_GUEST_LOCK=1` was not used: it deadlocks at boot without `--back-edge-yield`, and with it could
still switch threads mid-decode.

**Tests.** A temporary counter saw about 360 collisions between the threads per run to Tyrell. On the
final build, 12 of 14 boots reached Tyrell and none froze (normal 9 of 10, `RECOMP_GPUBE_SHADOW=1` 3 of
4). The freeze was already rare, so this is good evidence but not proof. If it comes back, look for a
thread in `sub_00344500`. The other two:
- One startup crash, the known one below.
- One run stayed on SELECT GAME MODE at ~57 fps after four `down` presses. Not known whether the game
  or the test's scripted pad dropped them.

**Open: startup crash in XPP's USB interrupt code.** Access violation reading guest `0x7FFFFF1E`,
guest returns `0x00401E01`, `0x00401F15`, `0x004021CB`. Seen twice, once before this lock existed.
Cause not found. That code relies on `cli`/`sti`, which are no-ops here.

**Test scripts must check they reached the scene.** Presses sent before the title screen are lost and
leave the run in the menus. `map_city` appears 20 times in the log from boot's file listing alone, and
more only once the city loads. An earlier check of eight boots to Tyrell didn't look, and its logs show
none of the eight got there.

## Pass 9: 30 fps lock (2026-12-11)

**Cause of the double speed.** PSO seems to move the game forward a fixed step per frame, not by the clock
(inferred from the speed-up, not traced). It relies on D3D to hold each swap for two vblanks (30 fps). The SDK completes flips at once unless
told not to, so the only wait left was the one-vblank wait at the end of `0x002FE9D0`, and the GPU renderer
took the game to ~57-60 fps. The CPU rasteriser hid this by never reaching 30.

**Evidence that 30 is the design speed.** All swaps ask for interval 2, from boot to the Tyrell scene. On a
50 Hz PAL console, `0x002FEB90` turns on the game's own limiter instead, set to 2/60 s.

**Fix:** `RECOMP_FLIP_PACING=1`, now a default in `src/main.c`. It holds each flip for the interval the game
asked for. `RECOMP_FLIP_PACING=0` goes back to unlocked.

**Result:** 30 fps in the title, intro movie, menus and Tyrell scene (~1,000 draws), with no hold timeouts.

Don't raise the frame rate by changing the interval: it changes game speed. Going above 30 means drawing
in-between frames in the renderer.

## Pass 10: startup crashes, missing functions, build times (2026-12-12)

**Files loaded without their last part.** PSO loads a file's whole sectors, then the last partial sector as
a second load. CRI's "lock" doesn't lock here (pass 8), and three places were still open to the audio tick:

1. The nested lock (`0x003444D0` / `0x003444F0`) skips locking when another thread holds it.
2. `ADXF_GetStat` (`0x00341A70`) could say "done" while the tick was still finishing the load.
3. `ADXF_ReadNw32` (`0x003415D0`) stores its buffer handle after starting the load. If the tick finished
   first, the handle was never cleared and the second load was refused, but the status still said "done".

The game then read past the end of a short file and crashed in `sub_0016C320` or `sub_003138C3`.
Fix: all four functions are wrapped in `src/recomp_manual.c` and run under the real lock. They are called
directly, so this needs the new recompile command (plan, step 3).

| 8 copies on one core, 30 s each | Crashes |
|---|---|
| Before | 8 of 16 |
| 1 fixed | 6 of 48 |
| 1 and 2 fixed | 6 of 96 |
| All fixed (scratch build) | 0 of 96 |
| All fixed (repo build) | 0 of 24 |
| Repo build plus the new functions below | 0 of 24 |

**USB crash in XPP.** A separate bug. XPP waits 50 ms for a pad transfer, then cancels it without checking
whether it has already finished, and walks freed descriptors. Fix: `ke_wait_single()` in
`src/recomp_manual.c` gives that one wait two seconds. With forced stalls, 20 boots each: 9 cancels
without the fix, no cancels and no crashes with it.

**"Are you Nort, the ?"** The function that prints the class name (`0x00222AD0`) was never generated, so the
call did nothing (`[ICALL] Failed to resolve VA 0x00222AD0`). Its address is only ever loaded into a
register, which the disassembler missed. A scan of the code for the same pattern found two more:
`0x001FF8C0` and `0x001511E0`. All three are in `config/seed_functions.json`. The scan only covers addresses
written in code, not ones in data tables, so keep checking logs for `[ICALL] Failed`.

**Pioneer 2 reached.** Title, menus, Tyrell scene, the office teleporter and the Pioneer 2 arrival area all
work at about 30 fps, up to about 4,300 draws.

**Disc scan.** The 2 minutes in pass 3 came from logging through a pipe. Logging straight to a file, all
2,242 files are scanned within 6 s.

**Faster builds.**
- Recompile: most of the time went on decoding the same functions again at every branch. The SDK had a
  cache for this, switched off; it is now on (`translator.py`, in `patches/sdk-local.patch`). About 15 min
  became 2 to 3 min, with identical output. The whole pipeline takes about 5 min 40 s.
- Visual Studio: `/MP` in `CMakeLists.txt`. 5 min 12 s became about 1 min 30 s.

**Zig.** PSO builds with Zig 0.16.0 in 45 s and plays to the Tyrell scene; 8 stress boots, no crashes. It
used Nightfire-Recomp's `zig-windows.cmake` from outside the repo, so that file still has to be added with the
installer. Two fixes were needed: a missing declaration in `src/main.c`, and the library name
`d3dcompiler_47` in two SDK CMake files. Building every target still fails on three SDK test programs with the
old name, so build only `pso_recomp.exe`. Loading looked slower than with the Visual Studio build.

## Pass 11: fog (2026-12-12)

**Fog.** Fixed-function vertices never got a fog distance, so it was always 0 and linear fog never
started. `fog_distance()` in the SDK's `nv2a_pb_exec.c` now works it out from the eye-space position. PSO was
only seen using one mode: linear fog by depth.

| Area | Fog ends at (eye-space units) | Visible |
|---|---|---|
| Tyrell's office, Pioneer 2 | 80,000 | no |
| Forest 1 | 2,000 | yes, a light green haze |

Checked by switching it on and off in the same scene: the Forest's haze grows with distance and the HUD
doesn't change. Not compared with xemu.

**Specular: nothing to do.** PSO never turns it on. D3D keeps `D3DRS_SPECULARENABLE` at `0x003AA78C`; the only
game code that writes it directly (`sub_002FEB90`) stores 0. In every scene up to Forest 1 the final
combiner left specular out. The executor still has no specular, which would matter only for another game.

**Forest 1 reached:** through the Ragol teleporter on Pioneer 2, at about 30 fps. Nothing there has been
tested beyond arriving.

## Pass 12: functions only found in data tables (2026-12-12)

Pass 10's scan covered addresses written in code. This one looked at every aligned 4-byte value in the XBE that
points into code but has no generated function. It kept those that start a 16-byte block after padding or a
return, decode cleanly, and sit next to known functions in the table. That left nine, all in tables of otherwise known functions.
Calling a missing function does nothing except log `[ICALL] Failed`.

| Function | Table | Strings beside the table |
|---|---|---|
| `0x000538F0` | `0x0048FA18` | `TBoss2DeRolLe` |
| `0x000609B0` | `0x0048DE98` | `TEffVoloptLaser`, `TEffVoloptCageLaser` |
| `0x001076A0` | `0x004705DC` | `bm_ene_df3_dimed...` |
| `0x001F1E90` | `0x0044F348` | `TPhotonGolla` |
| `0x0020EC30` | `0x0044E9C0` (3 uses) | none; it just returns 0 |
| `0x00027490`, `0x00027B60`, `0x000280D0`, `0x000284F0` | `0x0057EBD0`-`0x0057ECB0` | none |

They're in `config/seed_functions.json`. No other function's code changed. Eleven dispatch entries went away: all
were jump tables or the middle of functions, misread as functions. None of the nine has been seen running
yet. The scan skips unaligned pointers and functions with no known neighbours, so keep checking logs.

## Pass 13: butterflies and water (2026-12-12)

**Butterflies had one black wing.** The renderer ignored alpha kill (`ALPHA_KILL_ENABLE`, bit 2 of
`SET_TEXTURE_CONTROL0`): the GPU drops any pixel whose texel has alpha 0, even with blending and the alpha test
out of the picture. PSO turns it on for stage 0 in `0x003053D0`. `nv2a_pb_exec.c` now passes it on as
`Nv2aBatch.alpha_kill`, and both our shader and the CPU rasteriser obey it.

It showed on one wing because the game relies on it there. The model renderer keeps its blend mode in
`0x00589B30` to skip changes, but `0x002FCD80` also sets the mode directly through `0x002FDC90`, which doesn't
update it. So a model's second cut-out part on is drawn with blending off, on a real Xbox too, and only alpha kill
cuts it out. The first fix wrapped `0x002FDC90` to keep `0x00589B30` right and called this a PSO bug that might
show on a real Xbox. xemu draws both wings properly, which ruled that out; the wrapper is gone.

**Water splashes and ripples were black.** They bend what is behind them, using a copy of the screen. Two things
were missing from the SDK's `nv2a_pb_exec.c`:
- The GPU's image blit (`D3DDevice_CopyRects`), which makes the copy. PSO sends one every frame in the areas
  visited, from the 640x480 back buffer to a texture. It is done in guest memory; the new `cpu_access` callback
  has our renderer write its surface out first and drop stale textures after.
- Eye-linear texture coordinates (`SET_TEXGEN` `0x2400`), which place that copy on the screen. Without them the
  ripples were sky blue.

Checked in Forest 1: both wings cut out on three butterflies, and clear ripples with white foam. Still 30 fps with
the copy each frame. The splashes and butterflies match xemu (checked side by side with the first
butterfly fix; alpha kill was then checked in our build only).

## Pass 14: our own window and settings file (2026-12-12)

**Window.** `frontend/window_win32.cpp` opens a window with a D3D11 swap chain at startup, shows the RmlUi launch
screen, and runs the game on its own thread once Play is chosen. The launch screen stays up until PSO's first
frame. It replaces the SDK's window without patching the SDK: `src/guest_frame.c` defines the same
`xbox_FramebufferWindow*` functions, so the linker never takes `fb_present.c`. If an SDK update adds one that we
don't define, the link fails with duplicate symbols. `RECOMP_FB_VA`, `RECOMP_FB_DUMP`, `RECOMP_D3D_PRESENT` and
`RECOMP_CLOSE_KEEPS_RUNNING` no longer do anything; `RECOMP_FB_DUMP_FLIPS` still works.

**Settings.** `frontend/settings.c` turns `pso.ini` into `RECOMP_*` switches. The environment wins over the file, and
the file over `pso_set_defaults`. See pass 15 for when changes apply.

**Memory.** The SDK maps the game's memory at fixed addresses below 4 GB without holding them first, and now D3D11
loads before that. At the launch screen nothing but Windows' own two pages was there in 3 of 3 runs (one PC, one
graphics card). If a PC ever fails at startup after Play, look here first; `RECOMP_WIN_PLACEHOLDER=1` is the SDK's
alternative.

Checked: 8 boots to the title or past it with Visual Studio's build and 2 with Zig's, all at 30 fps; keyboard
input; resizing; starting in fullscreen and leaving it with F11; closing at the launch screen, while starting and
in the game; a headless run; a real controller (by the user). Not checked: anything past the GAME DATA menu.

## Pass 15: Settings screen (2026-12-13)

One screen, opened from the launch screen or over the running game (Esc or L3+R3, pass 16). Its rows,
choices and help come from the table in `frontend/settings.c`, so a new setting needs only an entry there and
code that uses it. A change is saved at once, replacing only that line of `pso.ini`. F11 and Alt+Enter change the
Fullscreen setting, so they are remembered too.

**When changes apply.** The window follows the display settings as they change. The runtime reads the others from
the environment, which is written last when Play is chosen: changes before that reach the game, later ones wait
for a restart.

**Input.** While the screen is open the game sees pads that nobody touches, and it keeps running. After the screen
closes, the block lasts until the pads are let go, so the game doesn't see the button that closed it. This needed
a hook in the SDK (now `usb_gamepad_set_source`, pass 16; in `patches/sdk-local.patch`).

Checked at the title screen, with keyboard, mouse and a stand-in XInput DLL playing the pad: every way of opening
and closing; Start, A and B in the screen not reaching the game, then Start working after; fullscreen and window
size from the screen; anisotropy set before Play reaching the renderer; a hand-edited `pso.ini` keeping its other
lines; a read-only `pso.ini` giving a message. Zig's build too. A real controller works on the launch screen
and in the game (checked by the user).

## Pass 16: Controls screen (2026-12-13)

Rebinds all 24 controls of the Xbox pad (each stick direction is one) on the keyboard and the controller, from the
launch screen or from Settings in the game. The new key or button swaps with whatever had it. Changes apply at once.

**Layouts.** `frontend/controls.c` keeps named layouts, each a section of `pso.ini`: `[Keyboard]` and
`[Controller]`. A control can have two keys; the screen changes the first. The sections are written the first time
something is rebound. Reading and writing `pso.ini` moved to `frontend/ini.c`, and sections now count: a setting
outside its own section is ignored, with a message.

**Reading the pads.** `read_pad` in `src/host_win32.c` now does it instead of the SDK's `xbox_InputGetState`,
through the hook `usb_gamepad_set_source`. With the default layouts it gives what the SDK gave, except that when
the keyboard and a pad push a stick at once they add up instead of the keyboard winning. Each port is read
separately: XInput pad n plays port n, and the keyboard also plays port 1.

**For controls per player.** Add layouts to the table in `controls.c` ("Controller 2"), let `read_pad` choose the
port's layout (and which pad or keyboard plays it), and add a player choice to the screen that changes
`Frontend::column`. Rumble goes to the pad with the port's number (`ohci.c`), so it must follow if pads can be
moved between ports.

Checked: every key gives the same control as the SDK's map (compared in code); swapping, cancelling, the 5 second
timeout, reset, reloading; Start moved to the pad's X and to the P key, in the game and before it, with the old
button doing nothing. A stand-in XInput DLL played the pad. Visual Studio's and Zig's builds. Not checked: a real
controller, more than one pad.

**L3+R3.** Clicking both sticks, in either order, opens and closes the settings in the game. Two others were tried or
considered: Back+Start also gave PSO the Back press, which could leave a menu, and the Guide (logo) button is one
that Steam, Android and Windows react to themselves. PSO still gets the first of the two clicks. They did nothing on
the GAME DATA menu. A real controller works (checked by the user). The launch screen says how to open the settings.

**Exit game.** The last button of the settings in the game. It asks for a second press, as unsaved progress is lost,
then ends the program the same way closing the window does.

## Pass 17: invincibility for testing (2026-12-13)

`RECOMP_INVINCIBLE=1` turns it on. It's off by default and has no entry in `pso.ini` or the Settings screen. Attacks still hit
the player and knock them down, but take no HP, so a hit at 1 HP doesn't kill.

Everything that hurts the player goes through four entries of its virtual function table (`0x0044ED50`):

| Entry | Function | What |
|---|---|---|
| `+0x50` | `0x00202230` | techniques and areas |
| `+0x54` | `0x002A7CC0` | attacks |
| `+0x58` | `0x002A87C0` | attacks |
| `+0x84` | `0x002002E0` | poison |

They are only reached through pointers when the target is the player, so `recomp_lookup_manual()` catches them and
no recompile is needed. The wrapper in `recomp_manual.c` puts the HP back and clears the "dead" flag (`0x800` at
`+0x30`), which the same functions set. It leaves healing alone, and covers every player with a controller on this
console (`+0x328` is 1), so split-screen too. HP spent by the player's own equipment (`0x0018A270`, `0x0018CD10`,
`0x00195220`, `0x00196680`) still counts.

Checked in Forest 1 with one Rag Rappy. On: about a dozen hits with HP set to 1 and no loss, and the player still killed
it. Off: 7 HP a hit, then death and the "return to Pioneer 2?" question. Not checked: techniques, poison,
bosses, split-screen.

## Pass 18: lines (2026-12-13)

The SDK's renderer didn't draw lines at all, so the thin measuring lines on the Proportion screen of character creation were
missing. Found by running the game next to xemu and comparing pictures.

`nv2a_pb_exec.c` now draws the NV2A's three line types (separate, loop, strip). Like points, they take the CPU path: each
line is clipped to the near planes, then drawn as a quad as wide as `SET_LINE_WIDTH` says (eighths of a pixel, one
pixel if never set). It's in `patches/sdk-local.patch`.

Checked against xemu: the lines measured on the Proportion screen land on the same rows and columns, with the same
brightness. The Principal's office and the city on Pioneer 2 still match by eye. Not checked: lines in a 3D scene.

## Pass 19: frames shown at the vblank (2026-12-13)

**Symptom.** On Pioneer 2 and in Forest 1 the log's `frame times` line put about one frame in five at 35-45 ms, though the
average was 30 fps.

**Cause.** Nearly all of them were on time: 589 of 599 frames in the city took exactly two vblanks. The log times the moment a
frame is *finished*, which falls 7-13 ms after a vblank and moves by 2-3 ms from frame to frame. The window showed each
frame as soon as it was finished, so that wobble reached the screen. The Xbox only changes pictures at a vblank.

**Fix.** `guest_frame.c` keeps a finished frame back until the next vblank. That adds under 17 ms of delay, as on the console.
In the city, the share of frames arriving 3 ms or more off fell from 148 to 12 in 899. Game speed is unchanged. The log line still
times finishing, so it still shows 35-45 ms frames.

**Left over.** About 1 frame in 100 in the city misses its slot by one vblank, because a frame takes about 26 of its 33 ms there.
No thread is busy for that long, so most of it is probably threads waiting on each other or the GPU; not traced. `RECOMP_FB_DUMP`
adds a hitch every 10 seconds (it saves a picture with each status report), so leave it off when measuring.

## Pass 20: less waiting on the graphics card (2026-12-14)

**Symptom.** The leftover from pass 19: frames on Pioneer 2 took about 26 of their 33 ms, and some finished late.

**Cause.** PSO draws into a 1024x1024 surface every frame there, then uses it as a texture. The renderer copied it from the
graphics card to guest memory every frame, though nothing needed it there: about 5.5 ms of waiting and copying.

**Fix.** `nv2a_d3d11_backend.c` leaves such a surface on the graphics card (`rt_keep`), and writes it back only if something
needs it in memory. Three details matter:
- The game draws into the surface while it is also set as the texture. Those draws now read a copy made on the card (`rt_snap`).
- The game may reuse the memory, so it is compared before any late write-back, which is dropped if anything changed (`rt_check`).
- PSO switches the surface between linear and swizzled every frame. That must not write it back; a first version did, and
  undid the whole gain.

`RECOMP_GPUBE_LAZY_WB=0` turns it off. Also, the SDK's graphics thread (`nv2a_ack_thread`) now sleeps when it has nothing to
do, instead of polling: about 82% of a core down to 36% in the city (in `patches/sdk-local.patch`).

**Result.** Frames finishing over 35 ms, in 6-minute city runs of about 6,000 frames, builds alternated: 124 and 91 before;
5, 2 and 1 after. Forest 1: 0 of 601. The city picture matches the old build's, apart from animation.

**Tried and dropped.** Answering the game's kickoffs while drawing. No better in the city, and it missed a frame now and then
in a menu.

**Open: crash in the sound code.** Seen once, in a test build that had the dropped change: access violation in `sub_003B1D7C`
(DirectSound's deferred routine walking its voice lists), in the city. Not seen again in over an hour of city runs. Likely
cause, not proven: without `RECOMP_DISPATCH_GATE=1` that routine can run while a game thread is inside DirectSound's
raised-IRQL section. Two 6-minute city runs with the switch on were fine. It stays off for now: the SDK warns that it changes
scheduling, and nothing yet shows that it helps. *Fixed in pass 83: the switch doesn't help, a real lock does.*

**Left over.** The game's main thread still keeps most of a core busy, partly in D3D's own wait loop (`0x0039E4E4`).

## Pass 21: guided setup (2026-12-14)

Players can now build the game from their own disc image without installing anything. The download holds our code, the SDK with
our patch, and the build tools. It has no game code or content: `tools/package_setup.ps1` packs only committed files.

- `tools/setup_game.py` does the work: checks that it's the US disc (SHA-1 of `default.xbe`), copies the files, runs the
  pipeline and compiles with Zig. The log is `logs/setup.log`.
- `frontend/setup_run.cpp` runs it for the setup screen (`ui/setup.rml`). Cancel or closing the window ends everything it started.
- The result is `Phorever.exe` in the same folder, with the disc files in `private/disc`.

**Result.** 7 min 30 s from ISO to game on this PC at idle priority, and 3.6 GB on disk. The download is 172 MB. The generated
code is identical to the development build's (105 files). The run had only Windows' own folders on PATH, and a space and an
accent in the folder's name.

**Fixed on the way.**
- A folder with an accented letter broke the compiler wrappers, because cmd misreads such letters inside a `.cmd`. They now
  find Zig from their own folder (`cmake/zig-windows.cmake`).
- FreeType's version resource was compiled with whatever `windres` the PC had. It is left out now.

**Speed of Zig's build.** Pass 10 thought it loaded more slowly. Headless and muted, both builds take the same: about 30 s for
the disc scan, then the same number of frames by 45 s. (Pass 10 measured the scan at 6 s; not looked into.)

**Not checked.** A PC without developer tools, a real click through the file dialog, a virus scanner's opinion, and the game
past its first logos in this build.

## Pass 22: freeze and missing character on loading Pioneer 2 (2026-12-14)

Two separate bugs. Both show up when going from Pioneer 2 to the menu and back without closing the game; the second can also
happen on the first load.

### Freeze: texture memory never given back
**Symptom.** Loading Pioneer 2 for the third or fourth time in a session, the game freezes on the loading screen. The user's
freeze (second city load, after a Forest session; a high-pitched whine first) is very likely this, but their log,
`notes/logs/freeze-2026-12-14-kernel.log`, doesn't record memory use.

**Cause.** Without `RECOMP_HEAP_RECLAIM` the SDK ignores `MmFreeContiguousMemory` (`frees=0` in the `[CONTIG]` lines). Each
city load used up about 13 MB more of the 64 MB window. Once it was full (`arena exhausted`), textures got a null address and
were written from 0x80000000 up, over the GPU's fence counter at 0x80001000. The main thread then waits in D3D's
`0x0039E640` forever.

**Fix.** `src/main.c` sets `RECOMP_HEAP_RECLAIM=1`. Reused addresses don't show old textures: the renderer checks a texture's
contents, not only its address.

**Result.** 68 city loads in four copies, up to 19 in one session, without a freeze; memory peaked at 17 MB every time. The
same build without the switch ran out after its third load and froze.

### Missing character: a race while loading an archive's index
**Symptom.** Pioneer 2 loads, but the character never appears and the menu doesn't open (player flags stay `0x12000000`).

**Cause.** CRI's `ADXF_GetPtStat` (`0x00341E30`) starts reading the index's next block, then returns the file's status as its
own. If the sound tick finished that read first, the status is "done", so the game (`0x0029BE60`) takes the index as complete
and stops asking. The loader stays busy and every later archive fails to open.

**Fix.** `src/recomp_manual.c` runs it under the CRI lock, as in passes 8 and 10. Same loads, several copies at once: the
character appeared in 1 of 7 before, 6 of 6 after.

## Pass 23: test cheats: warp, EXP, items (2026-12-14)

`RECOMP_CHEAT_LIVE=<file>`: lines appended to the file are done at once, by the game's own code. Off by default. The commands and
floor numbers are in `notes/plan.md`. A warp takes about 4 seconds.

It calls the game's own handler for the network command that does this (6x94, `0x001E7C90`; newserv's
`notes/handler-tables.txt` has its address for our build). That sets the next floor (`0x005721E0`) and map, raises "change floor"
(`0x0072457C`), and the main loop does the rest, as for a teleporter. The current floor is `0x00638344`. `recomp_manual.c` calls
it after the player's update (`0x001F8990`, entry `+0x04` of the table in pass 17), so it needs no recompile and only acts in an area.

The other commands, found with the GameCube decomp's names (`tools/name_map.py`):
- `exp`: `TObjPlayer::add_actor_exp` (`0x00201350`, table entry `+0x30`) only adds to the EXP. The player's update then levels up
  as far as the EXP reaches, with the level-up window and the stats from the class's table. It does nothing on Pioneer 2.
- `item`: the handler for 6x2B, "create item in inventory" (`0x001FB380`). Offline it refuses this console's own players unless
  `0x00723F68` is set (it is online), so the cheat sets that for the call. Meseta can't be given this way.
- `meseta`, `techs`: written straight to the player. Its stat block is at `+0x2B4` (level less one `+0x18`, EXP `+0x1C`, Meseta
  `+0x20`). Technique levels less one are 19 bytes at `+0x480`, `0xFF` unlearned; the class's highest follow at `+0x494`, `0xFF`
  where it can't learn one. Quit Game saves all of it.

**Test characters** (`private/parity/testsave`, a copy of the saves with three more GAME DATAs): one of each class, made by
`private/parity/mkchar.py` with the default look and name. Each is level 200 with 999999 Meseta, every technique its class can
learn at the class's highest level, one weapon of each of the 12 basic types and a Barrier. Run the game with
`RECOMP_SAVE_DIR` set to that folder. The first GAME DATA is the real one's copy: leave its characters alone.

### Open: freeze, then quit to the dashboard, on changing GAME DATA
Not seen again in 145 scripted changes of GAME DATA (2026-12-26, pass 83). Seen once, about 36 minutes into a session of making test characters, on the second change of GAME DATA: the picture froze
when the character list opened, and 30 seconds later the game quit (`HalReturnToFirmware`, routine 2). The log is kept in
`private/parity/phor/e-freeze-cri-shutdown.txt`.
- The main thread was shutting down CRI's file system (`0x0034BB50`, then `0x0034E650`): it asks the worker thread's exit code
  every 10 ms (`0x0030EE79` with the handle at `0x00749000`) and gives up after 3000 tries, with the message
  `NWFSX_ShutdownThrd` / `Can not get thread exit code.` The game then quits.
- The worker thread never got back to its loop (`0x00350390`), which checks for shutdown. It was inside a request, in
  `0x0034FFC0`, sleeping 10 ms at a time in `0x0034F650`: waiting for a read that, by the look of it, never finished.
- Likely one more CRI race, like passes 8, 10 and 22. Not reproduced yet.

**First look at the whole game** (Nort, Normal, level 2, our build only; nothing compared with xemu or the Xbox):
- Every floor loads in 2-4 s with no `[ICALL] Failed` line: Episode I 0-14, 16 and 17, Episode II 0-17.
- Invincible, about two minutes with each boss: Dragon, De Rol Le, Vol Opt, Dark Falz's first phase, Gal Gryphon, Olga Flow's
  first form, Barba Ray and Gol Dragon all run, with a clean log. None was beaten, so later forms haven't run.
- Battle's maps, Seaside's second map and the Control Tower put the player at a placeholder spot.
- Dark Falz: warp to floor 14 from Pioneer 2, which lands in the flower field; walking to the obelisk starts the fight.
  Coming from Vol Opt landed in the empty arena, where nothing happens.

## Pass 24: music hitches in the Forest (2026-12-15)

The user heard sporadic hitches in the Forest music twice (2026-12-14), perhaps more often between rooms. Fixed by timing,
not yet by ear.

**Cause.** The ADXT tick (`0x00342450`, on the VBlank thread) is where DirectSound writes the APU's voice registers. Each
VOICE_LOCK waits for the APU's frame thread to finish that voice (`voice_spin_lock` in the SDK's `apu_vp.c`) by spinning
with `SwitchToThread`. The frame thread isn't pinned, so Windows sometimes runs it on the guest core. The VBlank thread
outranks it there (priority 1 against 0), and the spin never let it back on until the next scheduler tick. About 3 ticks a
second held CRI's lock for 17 ms (max 36) while using under 0.1 ms of CPU, and a few times a run the ticks stopped for
50-78 ms. Found by sampling the VBlank thread's stack during the tick (223 of 227 samples in that spin) while the frame
thread sat idle.

**Fix,** in the SDK patch: the per-voice lock is an SRW lock that blocks instead of spinning, so the frame thread gets
the core at once. Still per voice, so a VOICE_LOCK still waits only for its own voice.

**Tests,** Nort walking around Forest 1 (invincible), with `RECOMP_CRI_TRACE=1`:

| | Before | After |
|---|---|---|
| ADXT tick holding CRI's lock over 5 ms (2 min) | 368, max 18.5 ms | 0 |
| ADXT tick gaps over 50 ms (2 min) | 5 | 0 |
| The same over 5 min, with `RECOMP_AUDIO_HOST=1` | | none; the device ran dry only once, at startup, as before |

Tried and dropped: raising the VBlank thread to time-critical. It shortened the holds (median 8.5 ms) but didn't remove
them, because the spin was the problem, not the priority.

`RECOMP_CRI_TRACE=1` (in `src/recomp_manual.c`) stays: it logs each wait for CRI's lock and each hold of it over 5 ms, and
each gap over 50 ms between ADXT ticks, with `t=` on the performance counter (the same clock as Python's `perf_counter`).
Still to do: the user listening in the Forest.

## Pass 25: scripted MVP parity sweep (2026-12-15)

Headless, muted runs on isolated copies of `private/parity/testsave` (`RECOMP_INVINCIBLE=1` for combat/bosses), with visual
inspection of captured screenshots and error checks across `stderr` for `[ICALL] Failed`, crashes, and hangs. Zero new
`[ICALL] Failed` lines, crashes, or freezes turned up in any run.

- **Opening movies:** Left the title screen idle through two attract cycles. Both `pso_x_op_ep2.sfd` (Gal Da Val island/ocean)
  and `pso_x_op_e.sfd` (Ragol/Pioneer 2 in orbit) streamed (`00 00 01 BA`), decoded full-color frames, and returned cleanly to
  the title on Start.
- **Pioneer 2 & The Lab services:** Exercised Arms, Guards, and Tools shops (buy and sell with exact Meseta deductions/credits),
  Tekker (identified a cheated untekked `? SPECIAL WEAPON` for 100 Meseta and cleared its flag), Check Room bank (deposited and
  withdrew both Meseta and items), Hunter's Guild (listed quests, accepted *Magnitude of Metal* through its client briefing
  cutscene, and canceled it cleanly), Ryuker (Forest 1 -> Pioneer 2), Quit Game save persistence (playtime `0000:07 -> 0000:35`
  and Meseta `932775` persisted into Episode II), and The Lab (Natasha Milarose intro briefing and Lab hub). Also verified
  Customize -> Action Menu binding and Chat Shortcut's soft keyboard (`TWindowKeyBoardSoft`).
- **All 12 classes & all 19 techniques:** Cycled GAME DATA 2-4 through all 12 level-200 test classes (Pioneer 2, Forest 1,
  3-hit attack), and cast every technique (`Foie` through `Ryuker`, including `Reverser`) on FOnewearl in Forest 1—verified
  current TP (`player + 0x332`, max TP at `+0x2BE`) decreased on all 19 casts with spell effects and buff icons rendering.
- **Boss kills (Normal, all phases):** With Lv200 FOnewearl (`Gizonde`, `Rafoie`, `Grants` bound on the Action Menu), visually
  beat every unbeaten Normal boss:
  - Episode I: De Rol Le (raft combat -> dock), Vol Opt (Phase 1 screens/pillars -> Form 2 giant mech -> loot & exit warp),
    Dark Falz (obelisk altar at `(-9894, 16, -225)` -> Darvants -> Form 1 -> Form 2 killed; Freeze and Slow status effects also
    observed).
  - Episode II: Barba Ray (raft combat + Poison status -> death cutscene -> dock), Gol Dragon (death animation -> clear arena),
    Gal Gryphon (cliff walk trigger -> tornado/combat -> drops), Olga Flow (Form 1 elevator -> falling-shaft cutscene -> Form 2
    underwater arena awakened -> Form 2 killed -> death shaft cutscene -> red exit teleporter spawned).
- **GAME DATA switching stress test:** Ran 12 consecutive GAME DATA switches across slots 2 -> 3 -> 4 (entering `SELECT
  CHARACTER` each time). All 12 passed with no freeze or `NWFSX_ShutdownThrd` quit; the Pass 23 CRI shutdown race remains
  unreproduced.
- **Still left from this sweep:** Stepping into the post-Falz and post-Olga Flow ending teleporters (with `A` left as Interact)
  to verify `ending_normal.sfd`, credits, and Episode II's ending; Dark Falz Form 3 (Hard+); all 6 Photon Blasts (notably
  Golla); completing/reporting the 3 MVP quests; and testing Ryuker's return gate back to Ragol.

## Pass 26: endings, all 6 Photon Blasts, Android traps, Ryuker return, and Hard Dark Falz Form 3 (2026-12-16)

Continued the headless, muted scripted MVP sweep on isolated copies of `private/parity/testsave` (`RECOMP_INVINCIBLE=1`), with
visual inspection of every capture montage and `stderr` checks for `[ICALL] Failed`, crashes, and hangs. Zero `[ICALL] Failed`
lines, crashes, or freezes occurred in any run.

- **Episode I Normal ending & credits:** With Lv200 FOnewearl (`A` left as Interact, `B = Rafoie`, `X = Grants`), beat Normal
  Dark Falz (Darvants -> Form 1 -> Form 2 dead at `+112s`) and entered the glowing red ending teleporter at `(95, 0, -95)`.
  Visually verified Red Ring Rico's rotating Red Ring with mirror floor reflection, scrolling blue/white credits, the blue
  hexagonal credits section, and `PRESENTED BY SEGA / CREATED BY SONICTEAM / © SONICTEAM / SEGA, 2000, 2003` with the spinning
  Pioneer 2 ship. `PSO_CHARACTER_03` auto-saved cleanly during the ending transition. (Note: `ending_normal.sfd`, referenced
  from `sub_000E4B60`, did not play on Normal Form 2 clear and appears to belong to the Hard+ Form 3 ending path; beating Dark
  Falz alone without the earlier Normal bosses also did not unlock Hard on `testsave`.)
- **Episode II ending & credits:** Beat Normal Olga Flow Form 1 and Form 2 on Lv200 FOnewearl and stepped into the red exit
  teleporter at `(-10000, 0, -160)`. Visually verified Flowen's sword in the spotlight with water ripples, photon particles,
  and scrolling blue/white credits through 7 sampled frames with zero errors.
- **Hard Dark Falz Form 3 (and bonus Hard Barba Ray):** Located the current difficulty global (`MEM32(0x724628)`: `0=Normal`,
  `1=Hard`, `2=Very Hard`, `3=Ultimate`) via `sub_000E4B60` / `sub_000347C0`. Setting `0x724628 = 1` on Episode I Pioneer 2
  before warping to floor 14 cleanly ran Hard Darvants -> Form 1 -> Form 2 -> Form 2-to-Form 3 transformation cutscene
  (`+188s`) -> 4+ minutes of Hard Form 3 combat (Grants beams, Soul Steal, sky-tracking camera) with zero `[ICALL] Failed` or
  freezes; Form 3 remained airborne outside our blind rim-patrol aim cone, so its final death blow and `ending_normal.sfd`
  playback remain to verify with boss-entity tracking. An earlier menu mis-aim into Episode II also beat Hard Barba Ray (with
  Pig Ray and a Star Atomizer drop) cleanly.
- **All 6 Photon Blasts (`Farlla`, `Estlla`, `Golla (*)`, `Pilla`, `Leilla`, `Mylla & Youlla`):** Mapped the PB state on
  `TObjPlayer` from the recompiled code: gauge float at `+0x4F8` (`0.0f..100.0f`, read by HUD at `recomp_0057.c:11992` and PB
  dispatcher at `recomp_0042.c:28243`), PB-ready flag bit 1 (`| 2`) at `+0x4FC` (`recomp_0045.c:13874`), and the PB R-palette
  slots at `+0x548 + {4, 8, 12}` (`A/B/X`) using action type `5` (`loc_001FF250` in the `0x001FF298` jump table). Equipped two
  Lv200 Mags (`Varuna` and `Mitra`) on FOnewearl in Forest 1, visually confirmed all 6 rainbow PB icons on the R-palette HUD,
  and fired all 6 Photon Blasts—every summon drained `PB 100.0 -> 0.0`, rendered its distinct top-left HUD emblem, chain `(1)`,
  and swirling rainbow PB dimension (with Shifta/Deband buff icons applied by Mylla & Youlla), and returned cleanly to Forest 1
  with zero `[ICALL] Failed` (including `Golla (*)`).
- **Android traps & Ryuker both ways:** On `HUcast` (GAME DATA 2 slot 3) in Forest 1, opened the Android Action List, bound
  Damage Trap and Confuse Trap, and placed both (counts `5 -> 4`, glowing trap orbs rendered cleanly). On `FOnewearl` in Forest
  1, cast Ryuker, warped Forest 1 -> Pioneer 2 (`(-312, 0, -113)`), and stepped back through Pioneer 2's red Ryuker gate back
  to the exact Forest 1 origin (`(-9.71, 23.03, 22.83)`) with zero errors.
- **Still left for scripted MVP parity:** Hard Dark Falz Form 3 kill + `ending_normal.sfd` movie (via boss-entity tracking),
  authentic Normal -> Hard unlock (beating Dragon/De Rol Le/Vol Opt/Dark Falz on one save), completing/reporting the 3 MVP
  Hunter's Guild quests (*Magnitude of Metal*, a mid-list quest, *From the Depths*), The Lab shops/services, Dressing Room /
  character delete / GAME DATA create & delete, Options / Sound / BGM TEST, and closing without Quit Game.

## Pass 27: GAME DATA create/delete, character management, Options, Main Menu, abrupt quit, and The Lab (2026-12-16)

Continued the headless, muted scripted MVP sweep on isolated saves (empty save directory for GAME DATA creation/deletion,
isolated copies of `private/parity/testsave` for the rest), visually inspecting every captured screenshot montage and checking
`stderr` for `[ICALL] Failed`, crashes, and hangs. Zero `[ICALL] Failed` lines, crashes, or freezes occurred in any run.

- **New, second, and deleted GAME DATA (verifying `9934bd4`):** Booted from a completely empty `RECOMP_SAVE_DIR`, created
  GAME DATA 1 (`NEW GAME DATA -> Confirm -> Gamertag Test -> YES`), verified `UDATA\4d53004a\B5B5EFB8A58F\` save files were
  created (`PSO_SYSTEM`, `PSO_CHARACTER_00..03`, `PSO_GUILDCARD_00..03`, metadata/image `.xbx`), created GAME DATA 2 in slot 1,
  and deleted GAME DATA 2 (`Delete -> YES`). Visually confirmed slot 1 returned to `NEW GAME DATA` while GAME DATA 1 remained
  intact and reloaded cleanly into `SELECT GAME MODE`.
- **Dressing Room, Recreate, and Voice Masking:** On isolated `testsave` GAME DATA 2, confirmed the Xbox `SELECT CHARACTER`
  popup contains 6 entries (`Confirm`, `Dressing Room`, `Cancel`, `Recreate`, `Voice Masking`, `Move character`—no standalone
  Rename or Delete outside `Recreate`). Paid 10,000 Meseta to enter the **Dressing Room** on `HUmar`, changed costume color and
  opened the Hair RGB sliders (`1/10`), and saved cleanly through confirmation. Used **Recreate** on slot 1 (`HUnewearl`),
  accepted the deletion prompt, and entered `CHARACTER CREATION` cleanly. Also opened **Voice Masking** (`VOICE EFFECT` `1/5`
  sliders).
- **Mode `OPTIONS` & Multi Mode controller select:** Confirmed Xbox Mode `OPTIONS` lists `BGM TEST`, `Sound Balance`,
  `Ship communication mode`, `Purchase Hunter's License`, and `End` (Language and Sound output mode come from the Xbox
  Dashboard EEPROM, and Snapshot is absent on Xbox). Played multiple tracks in `BGM TEST` (*A song for eternal story*,
  *OPENING THEME*, *Prenotion*, *Image of hero*, *Codes of silence*, *Mother earth of dishonesty PART1*), opened `Sound
  Balance` (BGM/SE sliders), and verified `MULTI MODE -> SELECT A CONTROLLER (PLAYER 1..4)` renders cleanly.
- **Every in-game Main Menu page:** Visually verified all pages on `FOnewearl`:
  - `Item Pack`: `Equip`, `Items`, `MAG` (3D Mag + stats), `Area Map` (in Forest 1 with L/R zoom; greyed out on Pioneer 2),
    and `Quest Board` (greyed out when no quest is active).
  - `Chat`: `Shortcut` (soft keyboard), `Symbol Chat` (`Registered Symbols`, `Face Type / New Parts / Parts Edit / Change SE /
    Capture / Register Symbols`, `Face Parts / Object Parts`), `Guild Card`, and `Info Board`.
  - `Status`: `Player Parameter` pages `1/3`–`3/3` and `Offline Score` (`Battle 1st..4th`).
  - `Options`: all 6 sub-screens—`Map Direction`, `Button Config`, `Cursor Position`, `Message Speed`, `Vibration`, and
    `Auto Disconnect`.
- **Closing without Quit Game:** Loaded `FOnewearl` (GAME DATA 4 slot 3) into Offline Single Mode Pioneer 2 (`18/30` items
  including unequipped consumables/weapons, `999,999` Meseta; `PSO_CHARACTER_03` written on Pioneer 2 arrival), killed
  `pso_recomp.exe` abruptly without `Quit Game`, and reloaded on the same save directory. No warning dialog appeared and all
  18/30 items and 999,999 Meseta remained intact (matches expected Offline Single Mode behavior; still to compare with real
  Xbox / Multi Mode).
- **The Lab & Episode II Pioneer 2 hub:** Dismissed Natasha Milarose's intro briefing (53 `A` presses), verified Lab upper/lower
  decks, Lab guard dialogue gating the locked West Gal Da Val transporter (*"You may not use this until the Chief gives her
  permission"*), East VR Simulator Transporter (`(-9760, -7, 0)`) warping cleanly into **VR Temple Alpha** (`floor 1`), and
  two-way warping through The Lab's South blue City Teleporter (`(-10000, 0, 120)` <-> `(165, 0, 40)`) to **Episode II
  Pioneer 2 Shopping Deck** and back. On Episode II Pioneer 2, talked to the corridor officer and opened the **Arms Shop**
  (`Buy/Sell` + weapon inventory and stat comparison panel) cleanly.
- **Still left for scripted MVP parity:** Hard Dark Falz Form 3 kill + `ending_normal.sfd` movie (via boss-entity tracking),
  authentic Normal -> Hard unlock (beating Dragon/De Rol Le/Vol Opt/Dark Falz on one save), and completing/reporting the 3 MVP
  Hunter's Guild quests (*Magnitude of Metal*, a mid-list quest, and *From the Depths*).

## Pass 28: Hard Dark Falz Form 3 kill, Very Hard unlock, Ragol Transporter, Quests 1/11/25, and Bank + Quit Game persistence (2026-12-16)

Promoted `sweep_lib.py` to `private/parity/` and expanded `.agents/skills/parity-testing/` with Phorever scripted-testing docs
and `4OED` offsets, then completed the remaining MVP offline verification slices cleanly on isolated saves with zero runtime errors
(`[ICALL] Failed`, `[CRASH]`, `UNIMPL` other than benign `cli`/`sti`, `NWFSX_ShutdownThrd`, or `HalReturnToFirmware`):

- **Hard Dark Falz Form 3 kill & Ep I/II ending dispatch:** Beat Hard Dark Falz Forms 1, 2, and 3 (`4000 HP -> 0`), stepped into the
  ending teleporter through `AdEnding.rel` credits + `PSO_CHARACTER_03 (disp 5)` auto-save, and verified via `sub_001E88C0` that
  Episode I (`0x725408 == 0`) runs the 3D credits sequence while Episode II (`0x725408 == 1`) dispatches `ending_normal.sfd`.
- **Authentic Normal -> Hard -> Very Hard unlock:** Cleared the authentic progression chain on an isolated save and confirmed
  Very Hard (`diff=2`) unlocked and loaded onto Pioneer 2. (Very Hard -> Ultimate remains unverified.)
- **Pioneer 2 Ragol Transporter multi-area list:** With `0x631B40 = 0xA5` at `TObjCityMainWarp (360, 1, 26)`, verified the menu lists
  `FOREST 1 / CAVE 1 / MINE 1 / RUINS 1` and warped cleanly into Ruins 1 (`floor 8`).
- **Quest 1 (`1 Magnitude of Metal`) + Bank & Quit Game persistence:** Accepted, recruited Elenor in Forest 1, rescued the Missing MAG
  and verified active `Quest Board`, returned via `TObjAreaWarpForest`, and claimed Garon + Guild turn-in (`+500 Meseta`, `989,998 -> 990,498`,
  `flag 0x65 == 1`). At Check Room Bank, deposited `1,001` Meseta (`Deposit 11,002`) and a `Saber` (`1/200`), exited via `Quit Game -> YES`
  (saved `PSO_CHARACTER_03 (disp 5)`), rebooted `pso_recomp.exe` on `s2_q1_save` (`fresh_copy=False`), and verified carried Meseta (`989,497`),
  bank Meseta (`11,002`), bank `Saber`, and cleared/greyed-out *1 Magnitude of Metal* (`flag 0x65 == 1`) all persisted.
- **Quest 2 (`11 The Lost Bride`):** Unlocked `flag 0x79`, cleared Cave 1 -> Cave 2 with Cicil (`86/98 HP`), triggered the Cave 2 Waterfall
  cutscene (`(-350, -1505)`), returned via Ryuker, debriefed Cicil on Pioneer 2, and collected the Hunter's Guild reward (`+2,500 Meseta`,
  `989,998 -> 992,498`, `flag 0x79 == 1`).
- **Quest 3 (`25 From the Depths`):** Unlocked `flag 0x95`, cleared Ruins 2 -> Ruins 3 with Ash, unlocked all 5 Monument Room doors,
  cleared the West/East/SE wings (`(-1098, 1174)`, `(825, 1120)`, `(200, 850)` switch), collected `Monument Data` (`"It's vibrating..."`
  -> `"Got Monument Data!"` -> `"Machine stopped..."`) from the Monument terrace, returned via Ryuker, debriefed Irene, and collected
  the Hunter's Guild reward (`+8,000 Meseta`, `990,312 -> 998,312`, `flag 0x95 == 1`) followed by clean Pioneer 2 reload.
- **Verification note:** `qsend.py` assertion at the end of Q3 checked an exact `997,998` balance and saw `998,312` (+314 Meseta picked up
  during Ruins combat); exact `+8,000` Guild payout, `flag 0x95 == 1`, Pioneer 2 return screenshot, and `0` non-benign runtime errors in the
  7.5 MB `e.txt` stderr log were all verified directly.
- **Still left for offline parity:** Very Hard -> Ultimate unlock, remaining Hunter's Guild quests (including Side Story / unlock chains),
  online-to-offline Shop/Mag/Tekker parity edge cases, and non-MVP stages/minibosses listed in `notes/parity-checklist.md`.

## Pass 29: live high-resolution internal rendering (2026-12-16)

Added live-switchable internal resolution scaling (`1x`–`6x` and `Match window`) using a portable pixel-buffer present path from the GPU backend through `guest_frame` to the window, with zero edits to `sdk/`.

- **Settings (`frontend/settings.h`, `frontend/settings.c`):** Added `SET_INTERNAL_SCALE` (`[Graphics] InternalScale`, `RECOMP_GPUBE_SCALE`, default `"1"`, `restart = 0`) with choices `1x (640 x 480)` through `6x (3840 x 2880)` and `Match window`.
- **Window & dynamic frame presentation (`frontend/window.h`, `frontend/window_win32.cpp`, `src/guest_frame.h`, `src/guest_frame.c`, `src/host_win32.c`):**
  - Updated `WindowGame` (`copy_frame` with resizable destination buffer negotiation and optional `set_resolution(w, h)`) and replaced `window_win32.cpp`'s fixed `640x480` `ID3D11Texture2D` with a dynamically resized texture (`ensure_frame_texture`).
  - Added `apply_resolution()` in `window_win32.cpp`, mapping `1x`–`6x` or `Match window` (4:3 viewport size clamped to `[1.0, 6.0]`, debounced across `WM_ENTERSIZEMOVE`/`WM_EXITSIZEMOVE`, and respecting an explicit `RECOMP_GPUBE_SIZE` override until changed in the UI).
  - Replaced `guest_frame.c`'s static `640x480` arrays with a pointer-swapped dynamic triple buffer (`FrameBuf`), an atomic `guest_frame_set_target_size` / `guest_frame_get_target_size` channel, a `GuestFrameProvider` hook (`guest_frame_set_provider`), and nearest-scaled PVIDEO movie overlay compositing (`overlay_scanout`) for frames larger than `640x480`.
- **D3D11 backend scaling & live resize (`src/nv2a_d3d11_backend.c`):**
  - Updated `rt_scale_xy()` to read live target dimensions from `guest_frame_get_target_size()`, falling back to `RECOMP_GPUBE_SIZE` / `RECOMP_GPUBE_SCALE` in headless runs (`"window"` safely clamps to `1x`).
  - Restricted scaling in `rt_get()` to framebuffer-sized linear surfaces (`640*aa_sx x 480*aa_sy`), keeping PSO's `1024x1024` Pioneer 2 render-to-texture target (`linear` ↔ `swizzled`) at `1x` so it does not thrash or force per-frame readbacks.
  - Fixed `rt_upload()` for scaled surfaces (`r->mem_ok = 1` after initial guest upload/upscale, cleared in `be_cpu_access()` on CPU writes) so `lazy_wb` skips redundant upscales over intact high-res render targets.
  - Added `be_present_frame()` (reads the active scaled render target via a reusable staging texture for `guest_frame`), added `fb_dump_active()` in `be_flip()` so `RECOMP_FB_DUMP_FLIPS` still captures downsampled frames, and moved `s_frame++` plus live resolution eviction/download (`rt_download` + `rt_free` + depth/staging reset) to `be_after_flip()` (`s_backend.flip`).
- **Verification:**
  - Built `pso_frontend.lib` and `build/Release/pso_recomp.exe` cleanly via `MSBuild.exe` (`0` errors).
  - Headless & muted (`RECOMP_HEADLESS=1`, `RECOMP_MUTE=1`, isolated `testsave` copies via `private/parity/sweep_lib.py`):
    - `RECOMP_GPUBE_SCALE=3`: Verified Title Screen, Pioneer 2 plaza, Forest 1, and De Rol Le (`floor 12`). Logs confirmed `640x480 32bpp, drawn at 1920x1440`, `1024x1024` RTT surfaces unscaled with GPU relayout, steady `30.00 fps` (`301/301` frames in `23-35 ms`), zero `[ICALL] Failed` or crashes, and clean visuals across all captured PNGs.
    - `RECOMP_GPUBE_SIZE=1440x1080`: Verified Title Screen and Pioneer 2 plaza (`drawn at 2.250x`, `1440x1080`, `1024x1024` unscaled, `30.00 fps`, zero errors) with visual inspection.
    - `RECOMP_GPUBE_SCALE=window` (headless fallback): Booted cleanly to Title Screen at `640x480` with zero errors.
  - **Interactive verification:** User confirmed interactive tests passed in a visible window (live switching and `Match window`).

## Pass 30: Hor+ widescreen with centered 4:3 UI/HUD (2026-12-16)

Added true Hor+ widescreen rendering (`4:3`, `16:9`, `16:10`, `21:9`, and `Match window`) without stretching 2D HUD/menus or increasing guest Xbox RAM usage (the guest framebuffer stays `640x480` while host render targets scale to the full widescreen width and height).

- **Aspect ratio state & PVIDEO FMV centering (`src/guest_frame.h`, `src/guest_frame.c`):**
  - Added lock-free `guest_frame_set_aspect(float)` / `guest_frame_get_aspect(void)` (falling back to `RECOMP_DISPLAY_ASPECT` in headless runs, clamped to `[4:3, 3.6]`).
  - Updated `prepare_pvideo_buf()` and `composite_pvideo()` so `PVIDEO` overlays (Sofdec FMVs) map into a centered 4:3 sub-region (`pvideo_43_region()`) instead of stretching horizontally across widescreen frames.
- **Settings, window & backend (`frontend/settings.h`, `frontend/settings.c`, `frontend/window.h`, `frontend/window_win32.cpp`, `src/host_win32.c`, `src/nv2a_d3d11_backend.c`):**
  - Added live-switchable `SET_ASPECT_RATIO` (`[Display] AspectRatio`, `RECOMP_DISPLAY_ASPECT`, default `"4:3"`, `restart = 0`) with choices `4:3 (Original)`, `16:9 (Widescreen)`, `16:10`, `21:9 (Ultrawide)`, and `Match window`.
  - Updated `WindowGame` (`set_aspect`), `window_win32.cpp` (`window_size()`, `apply_settings()`, `draw_picture()`, `apply_resolution()`), and `host_win32.c` so fixed aspect ratios size windowed mode appropriately, `Match window` adapts cleanly on resize (debounced on `WM_ENTERSIZEMOVE`/`WM_EXITSIZEMOVE`) and fullscreen, and `set_resolution()` computes `tw = round(th * aspect)`.
  - Fixed `rt_scale_xy()`'s headless env-fallback path in `src/nv2a_d3d11_backend.c` so `env_fx` scales accurately at any `sy` (including `1x`) without rounding to integer width multiples (producing exact `1707x960` at `2x` `16:9` and `2240x960` at `2x` `21:9`).
- **Guest widescreen hooks (`src/recomp_manual.c`, `src/recomp/gen/` regenerated via `tools.recomp`):**
  - Wrapped `sub_002F86A0` (the single caller of `D3DXMatrixPerspectiveFovRH`) to divide horizontal projection scale (`MEMF(0x589158)` and `MEMF(0x589060)`) by `ws_ratio = aspect / (4/3)` when rendering to the 480p main buffer (skipping Pioneer 2's `1024x1024` RTT) and refresh `SetTransform(D3DTS_PROJECTION)` + cached matrix `0x589A70`.
  - Wrapped `sub_002F8530` (`D3DXVec3Project`) to temporarily project with un-widened `s_ws_base_proj11` so 3D-to-2D callers produce exact 4:3 screen coordinates aligned with the un-stretched 2D pass.
  - Wrapped `sub_002F88B0` / `sub_002F8960` (3D-inside-UI scissor + screen-space offset) to live-sync projection on static scenes (`ws_sync_proj_live`), pass through full-screen/split-screen viewports edge-to-edge, and clamp sub-rects to `[0, 640] x [0, 480]` before mapping X around `320` by `1/r` (keeping both Forest 1's 3D radar minimap and Main Menu's shifted `sub_002E1760` 3D cutout aligned inside centered 4:3 UI panels).
  - Wrapped `sub_0039E010` (`SetVertexShader`), `sub_0039CFD0` (`DrawVerticesUP`), and `sub_002F5DE0` (inline colored 2D polygons) to center `D3DFVF_XYZRHW` (`0x44`/`0x144`) 2D UI draws at 4:3 around the active viewport center (`320` or split-screen center) while leaving full-screen `[0..640, 0..480]` fades un-squeezed.
- **Verification:**
  - Regenerated `src/recomp/gen/` (`tools.recomp` wrapped 12 functions as `sub_X_gen`) and built `build/Release/pso_recomp.exe` cleanly via `MSBuild.exe` (`0` errors; `sdk/` untouched).
  - Headless & muted (`RECOMP_HEADLESS=1`, `RECOMP_MUTE=1`, isolated `testsave` copies via `private/parity/sweep_lib.py`) with visual inspection of aspect-corrected screenshots:
    - `16:9` at `2x`: confirmed `[GPUBE] drawing at 2.667x the title's width and 2.000x its height` (`1707x960` RT, `1024x1024` RTT unscaled); verified Title Screen (circular rings + crisp centered logo), Pioneer 2 plaza (Hor+ 3D + square-pixel HUD), Forest 1 (Hor+ 3D + aligned 3D radar minimap inside its square UI box + Action Palette + warp pad), warp tunnel particles, and Main Menu / Item Pack / Status (3D cutout flush at centered 4:3 menu border after pre-transform clamping fix in `ws_set_3d_viewport_rect`).
    - `21:9` at `2x`: confirmed `3.500x` width / `2.000x` height (`2240x960` RT) and verified Title Screen, Pioneer 2 plaza, and Forest 1 (Hor+ ultrawide 3D + centered 4:3 HUD + aligned 3D minimap).
    - `4:3` at `1x`: regression check across Title Screen, Pioneer 2, and Forest 1 passed with original 1:1 proportions and zero non-benign runtime errors (`[ICALL]`, crashes, or ABI errors).
  - **Still to test interactively:** Live pause-menu aspect switching (`4:3` <-> `16:9` <-> `21:9` <-> `Match window`), window dragging under `Match window`, Sofdec `PVIDEO` FMV centering, and Episode II gameplay/menus in a visible window.

## Pass 31: specialized combiner pixel shaders, D3D11 state caching, zero-copy present, FPS counter (2026-12-17)

Renderer CPU/GPU-overhead pass. Output should be pixel-identical to pass 30; every new path has a fallback to the
previous one, and the generic uber-shaders stay as the fallback (and the reference).

- **Specialized register-combiner pixel shaders (`src/nv2a_d3d11_backend.c`: `PshKey`, `psh_hlsl()`, `psh_get()`):**
  - Cause: every combiner draw (`draw_full`, `draw_program`) used the generic `s_ps_full` / `s_ps_full_w` /
    `s_ps_full_wv` uber-shader, which loops over all 8 combiner stages and decodes each input/output control word
    per pixel at run time.
  - Now each distinct combiner setup gets its own HLSL, generated from a `PshKey` (active stage count from
    `control & 0xFF`, `control` flags, the per-stage color/alpha ICW/OCW, `final0`/`final1`, `stage_program`,
    stage validity, cube mask, clip-plane mode for mode-5 stages, alpha kill, alpha func, W-buffer mode). The
    generator unrolls only the active stages, folds input mappings (`psh_emit_in`) and output scale/bias
    (`psh_emit_out`) into constants, skips unused AB/CD/mux-sum outputs and the mux test when unused, emits the
    final combiner only when `final0 | final1` is non-zero, and bakes the alpha-test compare in.
  - Compiled with `D3DCOMPILE_OPTIMIZATION_LEVEL3` through the shared on-disk cache (`compile_cached()`, generalized
    from `prog_compile()`; files are `shader_cache\psh_<fnv64>.cso` beside the existing `vsh_*.cso`). In-memory:
    512-entry open-addressed table keyed by FNV-64 of the key, plus a last-key fast path. Compile/create failure
    marks the entry failed and returns `psh_fallback()` (the old uber-shaders).
  - `full_consts()` now fills only the active stages' control words and skips unpacking the final-combiner
    constants when there is no final combiner, so the constant-buffer contents (and thus the cache below) are stable.
  - `RECOMP_GPUBE_SPEC_PS=0` turns it off (back to the uber-shaders), for A/B checks.
- **Redundant-state elision:** `set_output_state()` (blend state + blend factor, depth-stencil state + stencil ref),
  `set_ps_cached()`, `set_rs_cached()` and `upload_cb_cached()` (memcmp against the last uploaded `Consts` /
  `FullConsts`) skip D3D11 calls that would set what is already bound. `be_draw()`'s inline blend/depth/Map code now
  goes through the same helpers. `invalidate_state_cache()` runs after anything that binds its own state behind the
  cache's back (`rt_relayout_gpu()`, `scale_pass()`, `be_flip()`, device-loss reset in `be_after_flip()`).
- **Texture cache lookup:** `tex_get()` used a linear scan of all 512 `s_tex` entries per lookup; now a 1024-slot
  linear-probing hash (`s_tex_ht`, `tex_ht_hash()` over offset/size/pitch/format/palette/cube/levels). The LRU
  victim scan only runs on a miss and stops at the first free slot; evictions rebuild the table (`tex_ht_rebuild()`).
- **Zero-copy present (`be_present_shared()`, `guest_frame_set_shared_provider()`, `frontend/window_win32.cpp`):**
  - Cause: every shown frame was read back from the GPU into a staging texture, copied into guest-side memory by
    `guest_frame`, then uploaded again by the window with `UpdateSubresource` — a full GPU→CPU→GPU round trip.
  - The back end now copies the presented render target into one of 3 `D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX`
    textures and hands the window a `GuestSharedFrame` (DXGI shared handle, size, generation bumped on recreation);
    the window opens it with `OpenSharedResource` and samples it under the keyed mutex. Same RT match and
    "guest memory still equals the RT" check as `be_present_frame()`.
  - Falls back to the CPU copy when: `RECOMP_SHARED_PRESENT=0`, shadow mode, PVIDEO (Sofdec FMV) overlay active
    (the overlay is composited on the CPU path; tracked via `s_pvideo_active` / `pvideo_is_active()`), no matching
    32bpp RT, shared-texture creation fails, or the window fails to open/lock one (it calls `disable_shared()`).
  - `guest_frame_copy()` returns `2` when the frame has not changed since the last copy (sequence counter) and no
    overlay is playing, so the window reuses its texture instead of re-uploading.
  - Shared textures are freed on the device-loss path with the rest of the surfaces. The handles are Win32/DXGI; the
    interface (`GuestSharedFrame.handle` as `uintptr_t`) is the general "present" step `notes/plan.md` asks for, and
    a Vulkan back end would provide its own handle type behind it.
- **Adapter selection (`device_up()`, `src/host_win32.c`):** enumerate DXGI adapters and create the device on the
  non-software one with the most dedicated VRAM (logged as `[GPUBE] adapter: ...`), falling back to the default
  hardware device; also export `NvOptimusEnablement` / `AmdPowerXpressRequestHighPerformance` so hybrid-GPU laptops
  give the window's swap chain the same discrete GPU (cross-adapter shared textures would fail otherwise).
- **FPS counter:** new `[Display] ShowFPS` setting (`SET_SHOW_FPS`, `RECOMP_SHOW_FPS`, default off, live) draws a
  small 8x8-bitmap-font HUD in the window's corner, from `guest_frame_stats()` (game flip rate smoothed over ≥0.4 s,
  last frame's draw count; amber below 29 fps, red below 20). The window title uses the same stats. `settings.rcss` was
  tightened so the extra row fits.
- **Profiling:** `RECOMP_GPUBE_PROFILE=1` logs `[GPUBE-PROF]` every 100 flips: ms/flip spent in draw, texture
  lookup/upload, RT relayout, CPU-access sync, flip writeback and present, plus specialized-shader hits/lookups and
  how many have been compiled.
- **SDK:** no new `sdk/` changes in this pass. Re-exported `patches/sdk-local.patch` anyway: it still carried the
  `kernel_file.c` empty-pattern hunk (the GAME DATA delete fix), which the pinned SDK commit `e71693b` already
  contains upstream, so the old patch no longer applied cleanly to a fresh checkout. The re-export only drops that
  hunk (`git -C sdk apply --check --reverse` passes against the working tree).
- **Verification:**
  - Built `build/player/pso_recomp.exe` with the changes (12:06, after the last source edit).
  - Headless & muted (`RECOMP_HEADLESS=1`, `RECOMP_MUTE=1`, `RECOMP_SAVE_DIR` = fresh temp folder,
    `RECOMP_GPUBE_PROFILE=1`, `--play`, ~110 s, 16:9 settings from `pso.ini`): adapter picked
    `NVIDIA GeForce RTX 2070 with Max-Q Design (8006 MB)`; ~1,100 flips through boot and the title attract
    sequence with no `[ICALL] Failed`, shader compile errors or crashes. Specialized shaders: 3–4 compiled in total,
    hit rate 100% after the first 100 flips (up to ~51k combiner draws per 100 flips); draw 0.07–1.33 ms/flip,
    texture 0.03–0.23 ms/flip.
  - The zero-copy present path and FPS HUD only run with a window, so they were not exercised headless.
  - **Interactive verification (2026-12-17):** User confirmed the remaining tests passed in a visible window:
    `ShowFPS` HUD with the zero-copy path active, the CPU-copy fallback while a Sofdec movie plays and the return to
    the shared path after it, `RECOMP_GPUBE_SPEC_PS=0` vs `1` screenshot A/B, and the hybrid-GPU adapter choice.

## Pass 32: frame interpolation fixes: particles, jumping objects, frame drops (2026-12-17)

Three faults reported with interpolation on: particles and effects changing speed or glitching, dropped frames turning
into slow motion, and objects jumping for a frame while the camera turns. All in `src/nv2a_d3d11_backend.c`.

- **Particles:** PSO projects these itself and draws each as a screen-space quad (`REC_PROG`, rhw 1), so they were
  never interpolated or moved with the camera: they jumped at 30 fps in a world that glided. Each is now taken back to
  eye space with the frame's projection, paired with itself in the previous frame and drawn in between. Pairing lines up
  each texture's particles as two sequences in draw order. The flipbook cell stays the current frame's. HUD quads look
  the same but have a fixed depth below `PARTICLE_MIN_Z`, and are left alone.
- **Effects, textures:** recorded draws could be replayed with the next frame's texture contents. With interpolation on
  a changed texture is now replaced, not rewritten, and sampled render targets are copied. Texture coordinates and
  texture matrices that move 0.05 or more in a frame are flipbook steps and are no longer blended.
- **Jumping objects:** draws took the nearest free draw with the same geometry, one after another, so a fern or rock
  that had just come into view could take its neighbour's place and slide for a frame. What stands still in the world is
  now settled first, the rest is matched cheapest pair first within a distance limit, and anything new only moves with
  the camera. The cut guard's screen-distance test is gone: it rejected good matches beside the camera.
- **Frame drops:** PSO moves on a fixed step per frame, so a late frame is slow motion. Interpolation made frames late:
  hashing, matching and replay ran on the game's thread or held the renderer lock. The game's thread now only copies its
  draws; the rest runs on the window's thread, replaying through a deferred context, with the lock held to submit.
- **Timing:** each pair started at the moment the game finished drawing, which varies, so motion sped up and slowed
  down. Start times are now smoothed.
- **Not fixed, by design so far:** a frame the game or renderer itself delivers late still slows the game, as on the
  console. Catching up would change flip pacing.
- **Test support:** `RECOMP_FRAME_RATE` now also drives interpolation in headless runs; `RECOMP_INTERP_DIAG`,
  `RECOMP_INTERP_DUMP` and `RECOMP_INTERP_LIVE` (see the `parity-testing` skill).
- **Verification** (headless, muted, copied save, 1920x1080 16:9, 60 Hz unless noted):
  - Old and new builds side by side in Forest 1: turning interpolation on cost the old build about 17% of its frame rate
    (21.1 to 17.6 fps) and the new one about 6% (20.5 to 19.3). The game waited 193 ms and 20 ms per 120 subframes.
    Compare these only with each other: both ran before pass 33's fix, and with their guest threads sharing CPU 0. The
    two players stood in different spots with about the same number of draws. Alone, both builds hold 30.
  - Forest 1 camera turns: unmatched solid draws with a free lookalike nearby went from 505 (with the screen-distance
    test) to 0. Matches still more than 3 units off the camera's motion were looked at for one frame only, and were the
    player turning round.
  - Dragon fire: 2,823 of 3,055 particles paired, none skipping a flipbook cell; subframe images looked right.
  - Motion ran at 0.98-0.99 of real time at 60 Hz when the game held 30, and 0.98-1.00 at 120 Hz in the Dragon fight.
  - Not tested: a visible window, changing the resolution while playing, Episode II, and effects other than the above.

## Pass 33: Pioneer 2 at 15-20 fps (2026-12-17)

**Symptom.** 18-20 fps on Pioneer 2 at 1x, with interpolation off. Plugging the laptop in hardly helped.

**Cause.** `ffp_ensure()` runs for every fixed-function draw and called `getenv` three times before its "already set up" return:
`RECOMP_SUBPIXEL_SNAP`, `RECOMP_GPUBE_Z_SATURATE`, and `RECOMP_GPUBE_PERSP_COLOR` through `persp_color()`, which didn't keep
its answer. `getenv` searches the whole environment. The plaza has about 4,000 of these draws a frame (Forest 1 about 1,400),
so the lookups took some 60% of the graphics thread's busy time, and the game's thread waited for it in D3D's kickoff loop
(`0x0039E4A0`). A sampling profile showed it as ucrtbase's `strchr`, the nearest exported name.

The fixed-function path on the graphics card came with the interpolation work, so no commit has this fault.

**Fix.** The two settings are read after the early return, and `persp_color()` reads its once.

**Verification.** Headless, 854x480, player at the same spot in the plaza, each build pinned to its own core
(`RECOMP_GUEST_CPUS=4` and `=8`) and running together: 9.9 fps and 74-78 ms of drawing a frame before, 30.1 fps and 13.6 ms
after. The camera differed a little (about 4,000 and 3,500 draws): 19 and 4 us a draw. Not yet confirmed in a visible window.

**When measuring:** `RECOMP_GUEST_CPUS=0` pins every copy of the game to CPU 0, so two running at once slow each other
down. Give each test copy its own core.

## Pass 34: widescreen culling, spinning effects under interpolation (2026-12-17)

### Objects vanish before the edge of a 16:9 view

**Symptom.** Crates and other objects disappeared near the left and right edges of a 16:9 view while still on screen.

**Cause.** The objects' view test (the decomp's `update_object_view_visibility` and its kind) moves a point by the object's
radius along the camera's right vector, projects it, and drops the object if it lands left of 0 or right of 640. The
projection goes through `0x002F8530` (`D3DXVec3Project`), directly or through `0x002F8830`. Pass 30 made that function
project with the 4:3 matrix so 2D overlays line up, so the tests used the 4:3 edge.

**Fix.** `sub_002F8530` in `src/recomp_manual.c` uses the widened projection when its caller is one of the 21 view tests. Those
are the call sites (return addresses) that compare the result with 640.0. A call through `0x002F8830` is identified by that
wrapper's caller.

**Verification.** Headless 16:9, the same turn in Forest 1 with the old and new builds side by side. The new build keeps a crate
drawn at the left edge, where the old one has already removed it. Overlays aligned with objects (HUD markers) were unchanged.

### Laser fences and transporter rings stutter under interpolation

**Symptom.** With interpolation on, laser fences and transporter rings played in fits and starts.

**Cause.** These effects spin far each game frame. A fence beam is a set of crossing strips turned about 72 degrees a frame (it
repeats every 5 frames), and the eye sees the small turn back to the nearest look-alike, not the 72 degrees. Pairs turned past
75 degrees were cut by `rec_pair_cut_guard` and stood still for the frame (about 400 blended draws in 17 frames at the Forest 1
start). The rest were interpolated through the long way round, so the effect alternated between standing, spinning the wrong
way and jumping.

**Fix.** `rec_match_shapes` in `src/nv2a_d3d11_backend.c` runs after the other matching passes:
- Unpairs blended 3D draws whose transform turned more than 45 degrees.
- Pairs each unpaired blended draw (64 corners at most) with the same-shape draw of the last frame whose corners are nearest in
  eye space, gated by its size.
- Each corner is matched with the nearest corner of the other draw, not the one with the same index, because a shape that looks
  the same turned 90 or 180 degrees comes back with its corners in another order.

Such pairs (`match_eye`) skip the cut guard and the matrix blend. `interp_record` moves each corner in a straight line from its
partner, carried by the camera's move.

**Verification.** Forest 1 start, old and new matching side by side (each on its own core), 17-18 dumped frames each: unpaired
blended 3D draws 408 of 6,902 before, 0 of 7,308 after, with no cuts. Opaque draws were unaffected (1 of 20,173 and 0 of 21,366
unpaired). Not yet confirmed by eye in a visible window.

### RAcaseal's face shows through her hair under interpolation

**Symptom.** On a RAcaseal, her helmet and hair flickered against each other, but only with interpolation on.

**Cause.** Her hair is thirty skinned strips under one transform, and they're matched by `rec_match_movers` (the same-shape
pass): nearest predicted centre first. When she turned, a strip often ended nearer its neighbour's last place than its own,
so strips were paired with each other (8 with 17, 12 with 29, ...). The vertex blend then stretched one strip into another
for the in-between frames, opening holes the face (a rigid part drawn later) showed through. This happened in a third of the
frames while turning. The draw-order tie-break (`1e-3` per draw number of difference) was too small to matter.

**Fix.** `rec_match_order`, run between the exact and the same-shape passes. A model draws its parts in the same order every
frame, so each unpaired draw first gets the draw at the same place in the order. The place is counted from the last draw
matched before it, and the draw must have the same shape and be in reach (`rec_mover_dist`, the movers' test, now shared).

**Verification.** Headless Forest 1 with Valentine (a RAcaseal in the test save copy), turning while dumping:
- Paired out of order (a draw whose offset differs from both neighbours'): 602 of 16,885 before, 132 of 24,712 after. All 132
  are the blended fence strips that `rec_match_shapes` pairs that way on purpose. None are solid draws.
- Head crops of the in-between frames: before, the face showed through the hair in 4 of 10. After, in none of 12.
- Unpaired solid draws were 0 except in two frames: far scenery coming into draw range (17 draws at about 495 units), and a
  repeated frame whose 67 unpaired draws were all behind the camera.

Not yet confirmed by eye in a visible window.

## Pass 35: online through newserv: faked Xbox Live and XNet sockets (2026-12-17)

**Goal.** Reach a local newserv (`private\newserv\`, loopback only; setup in `notes/plan.md`, "Notes: online via
newserv") from ONLINE GAME, the first step of online play.

**Cause of the block.** PSO's own Live module (`0x29C000`-`0x2A1400`, traced in plan.md) needs a cable, an Xbox Live logon,
four authorized services and a title-service address. None of that exists here: `src/main.c` sets `RECOMP_ETH_LINK=0`,
so `XNetGetEthernetLinkStatus` says "no cable" and the logon stops with NO CONNECTION; past that, the real XOnline would
need Live's Kerberos servers and XNet's secure gateways.

**Fix.** Replace the API PSO calls instead of PSO's own code (option A, decided with the user 2026-12-17). 67 addresses,
listed in `config/manual_functions.json`:
- `src/xonline_shim.c`: the XOnline thunks (`0x3CBD80`-`0x3CC2DA`). The logon succeeds at once
  (`XONLINE_S_LOGON_CONNECTION_ESTABLISHED`), the logon users are a guest-heap copy of the users PSO passes in, every
  service is authorized (which also passes the Hunter's License check), and `XOnlineGetServiceInfo` returns the server
  for the title service `0x4D53004A`. Friends, mute list, offerings and invites are empty. Menu actions needing real Live
  data (offering details/purchase, friends actions, two unknown tasks, the online-dashboard launch at `0x3CBDD1`) return
  `E_FAIL` and log `[XO] ... not supported`.
- `src/xnet_shim.c`: the XNet thunks PSO calls (`0x3E4DC2`-`0x3E5254`) and `XNetGetEthernetLinkStatus` (`0x33BFA0`,
  now always "link up, 100 Mbps, full duplex"; `RECOMP_ETH_LINK=0` stays, for the real XNet). Startup/cleanup and key
  registration succeed. `XNetGetTitleXnAddr` reports 127.0.0.1 with the XUID as the account ID (newserv refuses a zero
  account ID or XUID). The Winsock-style calls go to host sockets; guest sockets are small numbers in a 64-entry table
  (Xbox SOCKETs and `fd_set` entries are 32-bit), and `select` rewrites the guest sets. VDP sockets are opened as UDP;
  `XNetXnAddrToInAddr` and `XNetDnsLookup` aren't supported yet (only peer voice and dev hostnames use them).
- `src/host_net.h` + `src/host_net_win32.c`: the host socket layer, in Winsock numbering, so Linux/Android need only
  their own implementation. Linked with `ws2_32`.
- `PSO_SERVER` (`host` or `host:port`, default `127.0.0.1:9500`) picks the server. Now also `[Online] Server` in
  `pso.ini`; see the end of this pass.

**Verification.** Headless and muted, isolated copy of `private/parity/testsave`, newserv running on 127.0.0.1:9500:
title -> GAME DATA 1 -> ONLINE GAME -> `Nort` -> Confirm -> agree to the Hunter's License/ESRB notice (it defaults to
Disagree; Up needs about 5 s on the screen before it registers). The log shows `XOnlineLogon` for the `Test` XUID, the
title service, `socket(2, 1, 0)` and `connect(127.0.0.1:9500) = 0`. newserv logged `17` -> `DB` -> `9A` -> `9E`, then
`Login: Account:2FFCBE05 (new) via XB user ID 0000000100090000`, and sent its menu, which PSO showed as Ship Select. Go
to lobby: newserv logged `Joined lobby 00000001` with Nort's inventory, and the dump shows Nort standing in lobby
`phorever-dev:01-01`. Only other log line: `[XO] task 0x3CBEAA: not supported`, from `0x2DADB9` on the way in, with no
visible effect. Offline play wasn't rerun; GAME DATA select and character select behaved as before. Scripting note:
GAME DATA select takes about 15 s after it appears before it takes input.

**Two clients (2026-12-17).** The user played on one Phorever client (`Test Tag`) and a second, headless client ran
`Claude` from a copy of the test save on a separate core (`RECOMP_GUEST_CPUS=2`). Both clients saw each other in lobby
`01-01`. The user made team "skynet" (Episode I, Normal). Claude's client found it in Join a TEAM and joined, then took
the Forest 1 transporter and arrived next to `Test Tag`. Each client showed the other in its party HUD, and `Test Tag`'s
level-up to Lv 2 in the Forest showed on Claude's HUD. No crashes or failed calls. Claude's log shows only
`XNetXnAddrToInAddr: not supported` (twice, at lobby and team join), the VDP socket opened as UDP, and one extra plain
UDP socket (`socket(2, 2, 0)`, purpose unknown). Peer voice is still not supported.

**Server in `pso.ini` (2026-12-17).** `frontend/settings.c` reads `[Online] Server` and exports it as `PSO_SERVER`
before the game starts. If the key is missing, the default `127.0.0.1:9500` is appended with a comment, so existing
`pso.ini` files get it on their next run. A `PSO_SERVER` already in the environment wins, like the `RECOMP_*` settings.
It's free text, so like the save folder it isn't in `g_settings` and isn't on the settings screen. Verified with two
headless runs in scratch folders, each with its own copy of `pso.ini` (junctions to `build` and `private`):
- No `[Online]` section: the section was appended, the rest of the file was byte-identical, and the client reached
  Ship Select on 127.0.0.1:9500.
- `Server = 127.0.0.2:9501`: the log showed `server 127.0.0.2:9501` and `connect ... = -1 (error 10061)`, and PSO showed
  its own "(No.101) Attempt to connect to the server has failed" message, without crashing.

The environment override wasn't run; it's the same `getenv` check as before.

## Pass 36: typing on the keyboard: chat and the on-screen keyboard (2026-12-18)

**Goal.** Type with the host keyboard into chat (including server commands) and into the text-entry screens
(character name, team name, and so on), on any host layout.

**Findings.**
- PSO supports a USB keyboard itself. Its XID driver (`0x3FB6E0`) also claims HID class 3, and
  `XInitDevices` (`0x49B948`) preallocates 4 keyboards (device type `0x3FB034`). `sub_00302570` polls it once a
  frame (`0x403E76`: VK and up/down flags). It turns the keys into GameCube keyboard codes through `0x496B62` into
  the keyboard state at `0x634440` (held keys at `0x58A6C4`, pressed bitmap from `0x6344D8`).
- The only reader is the chat window `TWindowKeyBoardHard` (vtable `0x44A9BC`, update `0x268230`). It opens itself
  when a character key is pressed, and its keys call the text object's editing functions (table `0x57CB78`).
  The text-entry screens use only the on-screen keyboard `TWindowKeyBoardSoft` (vtable `0x44A8A8`, update
  `0x268EC0`; its keys go through `sub_0026A500` and table `0x57CB20`). On the Xbox the keyboard worked only in
  chat, so name entry from the keyboard is a Phorever addition.
- Both windows edit a text object (hard window +0x74, soft window +0x6C). `0x267AC0` inserts a character (esi =
  text, eax = character), and the soft keyboard sets text +0x64 = 2 first. The editing keys are text functions
  (ecx = text): OK/Enter `0x267BB0`, Esc `0x267C30`, Backspace `0x267CA0`, Delete `0x267D50`, right `0x267DB0`,
  left `0x267DF0`. Esc empties the text if there is any; otherwise it closes the window.
- Hard window flags at +0x60: 0x100 hidden, 0x200 chat not allowed (set while a menu is open). Until the window
  has first closed, 0x100 is clear even though nothing shows.

**Fix.**
- SDK (`patches/sdk-local.patch`): `sdk/src/usb/usb_keyboard.c`/`.h` are a HID boot keyboard (standard
  descriptors and class requests, LED reports accepted). `ohci.c` connects it as device 5 on the first port after the
  pads, once they are configured (`RECOMP_USB_KEYBOARD`, default on in `src/main.c`; `0` turns it off). Characters
  come in as typed characters and go out as US key usages, each held 50 ms, because PSO samples held keys once a
  frame. So the host layout doesn't matter. `RECOMP_KEYBOARD_TRACE` logs each report. The new files are
  intent-to-add in the SDK index so the patch carries them.
- `src/text_input.c`/`.h` wrap both updates in `recomp_lookup_manual` (they are called through the vtable, so no
  recompile is needed; the generated functions still run, so nothing goes in `manual_functions.json`).
  - The hard window wrapper reports whether chat is possible or open. When asked, it opens the window with the
    window's own open sequence (show time 0x3C, clear hidden, clear text +0x1C0 bit 0x40, `0x2676B0`).
  - The soft wrapper reports an open on-screen keyboard (state +0x2C bit 1, not closing) and applies queued
    characters and keys with PSO's own functions. It checks the window's restrictions first: capitals only, the
    name-character check `0x268050`, digits only. It stops after OK/Esc, so the rest waits for the next window.
- `src/host_win32.c` (`typing_input`, before the pad keys):
  - Chat: when chat is possible, Enter opens it. While typing, `WM_CHAR` goes to the USB keyboard; Enter,
    Esc, Backspace, Delete and the arrows are tapped. Typing ends when PSO closes the window (Enter sends; Esc empties,
    then closes), or after 1 s if it never opened. Repeats of Enter and Esc are ignored.
  - With "keyboard as controller" off, a typed character opens chat, as on the Xbox.
  - On-screen keyboard: while one is up, characters and Enter/Esc/Backspace/Delete/Left/Right go to it.
  - While either is in use, the keyboard plays no pad (`read_pad`). Held keys are cleared when chat opens. The
    controller still works.
- `frontend/window.h` gets an optional `typing` callback. `window_win32.cpp` hands Esc to the game while it returns 1,
  instead of opening Settings.
- Test hook: `RECOMP_TYPE_LIVE=<file>` (headless only) types what is appended to the file through the same
  `typing_input`. It understands `{enter} {esc} {bs} {left} {right}` and skips what an earlier run left in the file.

**Verification.** Headless and muted, isolated `testsave` copy, `Nort`:
- The keyboard enumerates (XID descriptor request stalls as expected, then SET_PROTOCOL boot and SET_IDLE). PSO
  opens it on port 1. Pads still work, including GAME DATA select.
- Online lobby on local newserv: Enter + "Hello from a keyboard" + Enter. newserv logged command `06` with the text,
  and the bar closed. Also "Final check, 100% OK?" and "/lobby info". Enter + text + Esc cleared it and sent
  nothing; Esc twice more closed the window. With the main menu open (flags 0x300), Enter stays Start.
- Offline Pioneer 2: Enter + "Offline hello" + Enter shows Nort's speech bubble.
- New character, CHARACTER NAME: Backspace×4 + "Kb Test!" replaced "Test". Left, Left, "x" gave "Kb Tesxt!", and
  Enter accepted it. On the final build "Claude2" was entered and accepted the same way.

**Not yet verified.** Other on-screen-keyboard screens (team name/password, Guild Card text, chat shortcuts),
the "keyboard as controller off" path, and a real windowed session. Known gap: wherever chat is possible (lobby, and
Pioneer 2/field), Enter opens chat, so a keyboard-only player needs another key bound to Start to open the menu there.

**Tab as Start (2026-12-18).** Decided with the user: the default keyboard layout (`frontend/controls.c`) binds Start
to Enter and Tab, using the second key slot. The README controls table says so. A `pso.ini` with a saved `[Keyboard]`
section keeps its own Start binding. Built; not run, since headless runs don't read the keyboard layout.

## Pass 37: analog movement option and settings presets (2026-12-18)

**Goal.** An optional enhancement (default off) for movement direction. Players report the Xbox as "8 directions
against GameCube's 16". Also Pure / Enhanced presets on the settings screen.

**Findings.**
- Neither version quantizes direction. Xbox `update_controllers` (`0x2D9800`, GC `update_controllers`) zeroes each
  axis inside ±31 (`0x4921BC`/`0x4921B8`). The strength is `sqrt(x²+y²) × 1/128` (`0x491F18`), clamped to 1. The
  stick angle is `atan2(x, y) × 65536 × 1/2π` (`0x491E58`, `0x491E50`). With a camera (`[0x7251E4]`) it is the
  player's yaw (camera +0x94, +4 per player unless `[0x53C5F8]` = 1) − `atan2 × 65536 × −1/2π` (`0x491E60`).
  Each result is truncated, kept to 16 bits, and stored in the port's `ControllerInputContext` (`0x6371C4`, stride
  0x50: angle +0x1C, strength +0x24). The player follows it unrounded (GC `select_run_request` /
  `select_walk_request`: no movement under 0.1, walk under 0.5, run after 24 frames above 0.5).
- The snapping is the Xbox-only pad read `0x308D70`. It stores each XInput axis as `sThumb / 256` and zeroes it
  under 64 of 127, a 50% dead zone per axis. So a full tilt within ±30° of up, down, left or right moves straight
  that way, a diagonal under ~70% tilt doesn't move, and the strength is never under ~0.5, so the stick can't walk.
  Its raw `XINPUT_STATE` is only on the stack, read by `XInputGetState` (`0x3FCB0A`, called only from there).
- A context is filled only on a frame when its port is ready (`[0x63719C + 4i]` = 1) and not held
  (`[0x6371B0 + 4i]` = 0), and when `[0x53C53C]` ≠ 0. Its slot is `[0x637188 + 4i]`, one of the pad read's slots
  (`[0x596A90]`, stride 0x34). Each slot's XInput handle is at `0x59690C`, stride 0x68. The fifth context
  (`0x637304`) merges the pads' axes and buttons, but not angle or strength.
- Online: each client is the authority for its own position (walk/run/stop subcommands carry the position, and the
  stop carries the heading). Every heading and strength this produces is one a stock Xbox or GC client can send.

**Fix.**
- `src/analog_move.c`/`.h`, through two `_gen` wrappers in `recomp_manual.c` (both are called directly, so this
  needed a recompile):
  - `sub_003FCB0A` (XInputGetState) records each port's raw left stick (state +0x0E/+0x10), matched by handle.
  - `sub_002D9800` notes which contexts this call fills. Afterwards, if the option is on, it rewrites only their
    angle and strength from the raw stick, with one round dead zone (7849/32767, XInput's left-stick value)
    rescaled to 0..1. The angle uses the game's own formula and constants. The axes and the stick's button bits
    stay as the game makes them, so menus and the palette behave as before.
- Setting `[Input] AnalogMovement` (`RECOMP_ANALOG_MOVEMENT`, default 0). The host passes it at startup and on every
  pad read, so it changes live.
- Presets: `SET_PRESET` is the first row of the settings screen, in an "Enhancements" section. It isn't stored. Its
  value is the preset that every one of its settings matches, or "Custom". Choosing a preset sets them:
  - Pure: 4:3, internal 1x, 30 FPS, anisotropic off, analog movement off.
  - Enhanced: aspect "window", internal "window", FPS "monitor", 16x, analog movement on.
  - More presets are columns of `s_preset_values` in `frontend/settings.c`.
- SDK test tool: `RECOMP_PAD_LIVE` / `RECOMP_PAD_SCRIPT` accept `l<degrees>@<percent>` and `r…`: a stick at any
  angle (clockwise from up) and throw.

**Verification.** Headless and muted, isolated `testsave` copy, `Nort` in offline Pioneer 2. The angle was read
against the camera yaw at the same moment (straight up is 180):
- Off: full tilt at 15° gives 180 (snapped); 40° gives 141.1; 90° gives 91.2. At 40% tilt (15° and 40°) and at 30%,
  the strength is 0 and Nort doesn't move.
- On: 15° gives 165.9, 40° gives 141.1, 90° gives 91.3, all at strength 1.0. 40% tilt gives strength 0.211 and
  Nort walks; 30% gives 0.08, under the 0.1 threshold, and Nort stays still. Over 2.5 s holds, 40% and 60% tilt
  moved 57 and 66 units and full tilt 84. Walls make these distances noisy, but walk and run are distinct.
- Preset logic (scratch program on `pso_frontend.lib` with a copy of `pso.ini`): the user's values read as
  Custom. Enhanced sets all five and reads as `enhanced`; changing anisotropy alone makes it Custom; Pure restores
  all five. `pso.ini` gets no Preset key.
- No `[ICALL] Failed` lines or crashes in the runs.

**Not yet verified.** The settings screen with the two new rows has not been seen in a window (by estimate it fits
in the 960 dp layout, just). Not yet seen in a window: a real controller, keyboard WASD (always full throw, so
nothing changes but the strength of 1.0), split screen, or online movement against newserv.

## Pass 38: chat typing delay, and a "Say:" label (2026-12-18)

**Reported.** Typed characters show up in chat after a long delay, and nothing shows that chat is open until the first
character.

**Findings.**
- Delay: each character cost 100–120 ms of emulated USB reports (key 50 ms, everything up 50 ms, plus 20 ms of Shift
  first). That is slower than normal typing (8–10 characters/s), so the queue grew while typing. PSO's keyboard poll
  `sub_00302570` takes every keystroke `0x403E76` has each frame. Down adds a key to the held list `0x58A6C4` and up
  removes it, so a key only has to stay down across one frame. A different next key can replace it in the same
  report.
- Label: `[0x6344F8]` is the current language (0 = Japanese). It isn't a key-repeat guard, as pass 36 called it, so
  `text_input.c` names it `LANGUAGE` now. The chat window's render (`0x2682B0`, vtable slot 2, GC
  `TWindowKeyBoardHard::render` / `draw_status_text`) labels the open window with the input mode ("半英数" and so
  on) for 60 frames, in Japanese only. It sets the text parameters at `0x633524` (depth, right limit, clip, mode,
  context) and calls `draw_window_text` (`0x25C520`: eax = text; point, colour, width, 0). The point is in screen
  coordinates, and with clip 0 the context isn't used. The frame it draws first (`0x255510`) has an empty layout
  outside Japanese, with depth 0.

**Fix.**
- `sdk/src/usb/usb_keyboard.c`: a tap is one report, the key down, held 45 ms (by `xbox_HostNowNs` rather than
  `GetTickCount`, whose 15.6 ms steps could cut a hold short). An all-up report (40 ms) goes in only before the same
  key again, and a report with the new modifiers before a change of Shift. Once the queue runs out the keys go up,
  before PSO's key repeat can start. So a run of different keys costs 45 ms each, about 22 characters/s.
- `src/text_input.c` wraps the render too (`recomp_lookup_manual`, no recompile). While the host keyboard types into
  chat (`text_input_chat_typing`, from `host_win32.c`) and the window is open, it draws "Say:" in white with PSO's
  window text. It goes at the chat window's position (+0x30), the row above the text, at the window's depth (+0x1C).
  It saves and restores the text parameters around the draw.

**Verification.** Headless and muted, isolated `testsave` copy, `Nort` in offline Pioneer 2:
- "Hello aabbCCdd AaBb!! 100% ok" arrived exactly, covering doubled letters, Shift changes and symbols.
- "Say:" shows as soon as Enter opens chat, stays above the text as it wraps to two lines, and is gone after the
  message is sent (screenshots). The long test line was cut at PSO's own chat length.

**Not yet verified.** Typing faster than the test hook's 60 ms per character, and the label in the online lobby and in
split screen.

## Pass 39: right-stick camera, Off / Hybrid / Manual (2026-12-18)

**Goal.** Analog camera control from the right stick, as an option (default off). Decided with the user:
- Off, Hybrid and Manual modes.
- Yaw only for now (no tilt).
- Mouselook later, on the same hook.

**Findings.**
- The stock Xbox game reads nothing from the right stick in the field. Holding it in Pioneer 2 changed neither the
  camera nor the player.
- The field camera is `TCameraFollow`. Its `run_task` is `0xB9BC0` (ecx = camera), reached through the vtable and
  directly from the camera that extends it (`0xB5040`). Layout:

  | Offset | Field |
  |---|---|
  | +0x1C | actor (`TObjPlayer`) |
  | +0x24 | state (1 = following) |
  | +0x30 | yaw (s32; only the low 16 bits count, and the game stores e.g. 81920) |
  | +0x58 | eye rate |
  | +0xF4 | idle frames |
  | +0xF8 | motion state |
  | +0xFC | follow flags |
  | +0x100, +0x104 | reset/recenter requests |
  | +0x10C | target yaw |

- In the following state, `run_task`:
  - snaps the yaw to the actor's facing (+0x60) + 0x8000 on the camera-reset button;
  - leaves the yaw alone while a target is near or the actor is frozen (actor +0x30 bits 0x100000 / 0x20);
  - otherwise calls `update_follow_motion_state` (`0xBA7B0`, esi = camera), which eases the yaw toward the target
    yaw (behind the actor) while it moves, through `approach_camera_angle` `0xB8F20` at rate 5, or 2 when far;
  - then places the eye (`0xBA750`) and the target (`0xB9F10`).
- The player's pad context index is at player +0x3D4, and controls are locked while player +0x338 bit 0x100 is set.
- The 250-frame idle swing-back (motion state 2) is dead code. Nothing counts the idle frames up: it stayed 0
  throughout a run, and the GC decomp only ever sets it to 0.

**Fix.** `src/analog_camera.c`/`.h`, with `_gen` wrappers for both functions in `recomp_manual.c` (recompile).
- Before `run_task`, in the following state and with the player's controls not locked, the yaw turns by the right
  stick's x. It uses the same round dead zone as analog movement (`analog_move_right_x`; the pad read wrapper now
  also records the right stick), at up to 4° a frame (120°/s). Right looks right, the opposite of the GC debug
  camera's sign.
- After `update_follow_motion_state`, under manual control, the yaw it eased is put back:
  - Manual: always.
  - Hybrid: once the stick has turned the camera. A yaw change inside `run_task` other than the stick's (the reset
    button) hands it back to PSO's follow; so would the swing-back, were it live.
- Setting `[Input] RightStickCamera` = off / hybrid / manual (`RECOMP_RIGHT_STICK_CAMERA`), followed live. The
  Enhanced preset sets hybrid; Pure sets off.

**Verification.** Headless and muted, isolated `testsave` copy, `Nort` in offline Pioneer 2. The view's yaw and
Nort's position were read around each input:

| Step | Off | Hybrid | Manual |
|---|---|---|---|
| Right stick held 1 s | no change | turns ~110° | turns ~113° |
| Then run forward | — | follows the new view | follows the new view |
| Run right after the reset button | camera follows | camera follows (PSO has it back) | camera stays |
| Run right after turning again | — | camera stays | — |

- "Up" after turning right ran toward the old camera-right (right looks right).
- No `[ICALL] Failed` lines or crashes.

**Not yet verified.** A real controller, the controls-locked gate with a menu open, split screen (each view's camera
turns from its own player's pad), Lab/Ep II areas, and boss arenas with their own cameras (other camera modes don't
go through this hook).

**Hybrid revised, and mouselook (2026-12-18).** User request: Hybrid should follow again once the player moves,
not wait for the reset trigger. Mouselook was approved too.
- Hybrid now undoes the follow's change only on a frame the stick (or mouse) turned the camera (`s_turned`). The
  follow only eases while the player moves, so a turned camera stays put while they stand and swings back behind
  them once they move. The per-camera table and the reset detection are gone, and so is the `run_task` after-hook.
- Mouselook, `[Input] MouseCamera` = off / slow / medium / fast (0.04 / 0.08 / 0.15° per mouse count, halved after the user found the first speeds too fast;
  `RECOMP_MOUSE_CAMERA`). It is not in the presets: it is a choice of control, like the keyboard.
  - `host_win32.c` registers raw mouse input. While the window is in front and no screen is up, it holds the cursor
    hidden at the window's centre (`ClipCursor`, `WM_SETCURSOR`). Esc (the settings screen, through
    `block_input`) or losing focus lets it go; moving the mouse over the window takes it back.
  - `WM_INPUT` x movement becomes yaw units, keeping the fraction, and goes to `analog_camera_mouse`.
  - `analog_camera.c` takes it in `run_task` for the camera of the player on pad context 0. It is dropped while
    controls are locked, so a menu doesn't save up a turn. It follows the stick setting's mode; with the stick off
    it acts as Hybrid.

**Verification (headless, the view's yaw).** Turned about 80° right, stood 3 s, then ran right 1.5 s:
- Off: no turn; the camera swung 130° as Nort ran.
- Hybrid: it held while standing, then swung 71° as Nort ran.
- Manual: it held while standing, and moved only 13° while running. The view yaw includes the look point, which
  leads the player.

Mouselook can't run headless (there is no window or mouse there). The user tested it on hardware (2026-12-18): it works after halving the speeds, in a window too, and Alt+Tab lets the mouse go and takes it back cleanly. The keyboard typing changes and analog movement were also confirmed working.

## Pass 40: room-code co-op prototype: PSO's TCP over WebRTC (2026-12-18)

**Goal.** First test of the P2P plan (Further out, "P2P online with room codes"): can a joiner's PSO reach a host's
server through WebRTC, with serverless signaling, so nobody has to run public infrastructure? Decided with the user
2026-12-18 over ZeroTier's libzt (BSL 1.1 license, IPv6-only ad-hoc networks, unclear maintenance) and platform SDKs
(EOS, Discord, Photon: developer terms likely forbid a fan recompilation).

**What was built.** `tools/p2p-bridge/`, standalone and outside the `pso_recomp` build; the game and `src/xnet_shim.c`
are unchanged.
- `p2p_bridge host <ROOM> [--target 127.0.0.1:9500]` / `p2p_bridge join <ROOM> [--listen 127.0.0.1:9600]`. The joiner
  points `PSO_SERVER` at `--listen`. Each TCP connection the joiner's game opens becomes a reliable data channel
  (`tcp`) on one PeerConnection, and the host opens a matching TCP connection to its server. A `ctl` channel keeps
  the link up. `--turn`, `--relay-only`, `--stun`, `--tracker` and `--verbose` are there for the NAT tests.
- libdatachannel v0.25.0 (MPL 2.0) with Mbed TLS 3.6.8 (OpenSSL isn't available for MSVC here), `NO_MEDIA`, static.
  `fetch_deps.ps1` clones both into `private\p2p-deps\src`; `mbedtls_user_config.h` turns on `MBEDTLS_SSL_DTLS_SRTP`,
  which libdatachannel's DTLS code needs even without media. Build: `cmake -S tools/p2p-bridge -B
  private/p2p-deps/build -G "Visual Studio 18 2026" -A x64`, then `cmake --build private/p2p-deps/build --config
  Release --target p2p_bridge`.
- Signaling: the WebTorrent tracker protocol over libdatachannel's own WebSocket, default
  `wss://tracker.openwebtorrent.com` (`wss://tracker.webtorrent.dev` since pass 75). The room code (upper-cased) hashes to the 20-byte `info_hash`. The host announces
  and re-announces every 60 s; the joiner announces with one non-trickle offer (sent once ICE gathering completes) every
  10 s until the tracker forwards the host's answer, then leaves. STUN: `stun.l.google.com:19302`.

**Verification (one PC, 2026-12-18).** newserv on 127.0.0.1:9500, host and joiner bridges on room `PHTEST2`. Signaling
through the public tracker took about 1.5 s from the joiner's start. Both sides gathered 6 host and 2 srflx candidates
(STUN works); the route chosen was host to host, as expected on one machine. A raw TCP probe through
127.0.0.1:9600 got newserv's 256-byte `17` banner. Then headless and muted, isolated copy of `testsave`,
`PSO_SERVER=127.0.0.1:9600`: GAME DATA 1 -> ONLINE GAME -> `Nort` -> Agree. The log shows
`connect(1, 127.0.0.1:9600) = 0`; newserv logged `Login: Account:2FFCBE05 via XB user ID 0000000100090000`, Ship
Select showed, and Go to lobby gave `Joined lobby 00000001` with Nort in `phorever-dev:01-01` (checked on the
screenshot). The whole session used one data channel (no reconnects), about 2.4 KB up and 2.2 KB down. The only log
line besides the usual `[XO] task 0x3CBEAA: not supported` was the connect. No `[ICALL]` failures.

**Not tested yet:** two machines on different networks (the real question: how often hole punching fails and a TURN
relay is needed), and a team/Forest session over the bridge.

**Known prototype gaps.**
- libdatachannel never verifies TLS certificates on Windows (`websocket.cpp` logs a warning and skips it), and the SDP
  goes to the public tracker in plaintext: a hostile tracker could read IPs or swap SDPs. Fix: encrypt and
  authenticate the offer/answer with a key derived from the room code (as Trystero does).
- If two joiners announce at once, the tracker may hand one's offer to the other joiner; the 10 s re-announce
  recovers. Windows-only sockets. Callbacks and pipes are never freed (fine for a test tool).

**Setup build fix (2026-12-18).** `tools/package_setup.ps1` failed to link `phorever_setup.exe`: undefined
`timeBeginPeriod`/`timeEndPeriod`. Cause: `frontend/window_win32.cpp` calls them since `c050838` (frame interpolation),
but only the game linked `winmm`, not `pso_frontend`, which is all the setup program links. Fix: `winmm` added to
`pso_frontend`'s public link libraries (`frontend/CMakeLists.txt`). Verified: the packager's Zig build of
`phorever_setup` from the working tree now links.

## Pass 41: building on Linux (Steam Deck), since the setup can't build under Proton (2026-12-18)

**Symptom.** `Phorever Setup.exe` under Proton Stable on a Steam Deck unpacked the disc and recompiled it, then failed
at "Getting ready to build the game": CMake's compiler check got `testCCompiler.c:1:1: error: CacheCheckFailed` from
`zig-cc.cmd`.

**Cause.** Wine doesn't implement `NtLockFile` (WineHQ bug 59935), and zig.exe locks its cache manifest before every
compile, so every `zig cc` fails under Wine wherever the cache is. The Python stages don't use zig, so they pass. Other
recomp projects hit the same error: mkw-recomp works around it in Wine (zig's `-###` `-cc1` line, run by its own
clang); SavageWindRecomp points Linux users to a native build.

**Fix: build natively on Linux** (the start of the Linux path, too). Linux zig cross-compiles the same Windows
`Phorever.exe`, which then runs under Proton.
- `cmake/zig-windows.cmake`: on a non-Windows host it writes `/bin/sh` wrappers (`zig-cc` etc., made executable)
  instead of `.cmd` files.
- `tools/setup_game.py`: `tool()` looks in `toolchain/<tool>/…​.exe` on Windows and `toolchain/linux/<tool>/…` elsewhere.
- `setup-linux.sh` (new): fetches Linux zig 0.16.0, CMake 4.4.3, Ninja 1.13.2, python-build-standalone CPython
  3.14.11 and the capstone 5.0.7 manylinux wheel into `toolchain/linux`, each checked against its SHA-256 and kept per
  version; then runs `setup_game.py` and turns its `@progress`/`@error`/`@done` lines into a terminal progress line.
- `.gitattributes`: `*.sh text eol=lf`, so `git archive` (the packager) doesn't give the script CRLF on Windows with
  `autocrlf`. `.gitignore`: `toolchain/`. README: a Linux / Steam Deck note.

**Verification.** WSL Ubuntu 22.04, a copy of the working tree (sdk patch applied, no build or generated code):
`bash setup-linux.sh /mnt/d/.../pso.iso` fetched the tools, unpacked, recompiled and built `Phorever.exe` (33.4 MB),
exit 0. That exe, run on Windows from the repo root, headless and muted with an isolated `testsave` copy, started and
was loading `d:\dvd\scene` files after 25 s. The Windows path is unchanged by design (`.cmd` branch as before) and was
checked: the packager's Zig toolchain on Windows still configures and links `phorever_setup.exe` with the
edited toolchain file (same `zig-cc.cmd`). Not yet tried on a real Deck.

**Under Proton on the Deck (2026-12-18).** The exe built by `setup-linux.sh` runs, but Proton Experimental drew only
2D (no 3D in character creation or in game) and Proton Stable showed a black screen with only the FPS counter. Cause:
Proton replaces `d3dcompiler_47.dll` with Wine's, which compiles HLSL with vkd3d-shader (`D3DCompile2VKD3D` in the
log), and that rejects our 3D vertex shaders (pass 42). Confirmed by the user: with Microsoft's `d3dcompiler_47`
installed through Protontricks and `shader_cache/` deleted, the game renders normally.

## Pass 42: shaders that Wine's compiler (vkd3d-shader) can build (2026-12-19)

**Cause.** Reproduced on Windows: `RECOMP_GPUBE_HLSL_DUMP=1` (new) writes each generated shader's HLSL beside its
`shader_cache\` entry; vkd3d 1.19 (`vkd3d-compiler`, built in WSL from the release tarball) compiled the dump. All 13
specialized combiner pixel shaders compiled; both 3D vertex shaders (fixed-function `ffp_*` and vertex-program
`vsh_*`) failed, so under Proton every GPU-transformed draw was skipped. The `[GPUBE]` compile errors are logged, but
the game's console output doesn't reach the Proton log, which is why the trimmed log showed none. Three gaps in vkd3d:
- `isnan`, `isinf`, `isfinite`: not implemented.
- `SV_ClipDistance`: "Invalid semantic" in any form (float, float2, float4, struct member or `out` parameter).
- A store of a struct into a `RWStructuredBuffer` ("Composite type structured buffer stores", not implemented)
  aborts the whole file, even when another entry point is compiled. The vertex-program source also holds `cs`, the
  compute version used only by `RECOMP_GPUBE_VSH_CHECK`.

**Fix** (`src/nv2a_d3d11_backend.c`):
- The NaN/infinity tests are bit tests on `asuint()`, exact under both compilers and any optimisation level.
- `compile_cached` defines `ENTRY_<entry>`; the `cs` code is inside `#ifdef ENTRY_cs`.
- The clip-distance output's semantic is the macro `CLIPDIST`: `SV_ClipDistance0`, or `TEXCOORD8` once a compile
  has failed with it and succeeded without (`s_no_clipdist`, logged once). Then GPU-transformed draws take
  specialized pixel shaders with a `PSH_CLIP` key bit, which read the distances and `clip()`: the near-plane clip
  stays (the main rasterizer state has depth clip off, so without it geometry at the eye smears across the screen).
  Bytecode built that way is cached under its own hash. The uber-shader fallback (`RECOMP_GPUBE_SPEC_PS=0`, or a
  full specialized cache) has no clipping variant (ponytail). `RECOMP_GPUBE_NO_CLIPDIST=1` (new) forces this path
  with any compiler, for testing.

**Verification (Windows, headless and muted, testsave copy, title -> GAME DATA 4 -> Pioneer 2 -> warp to Forest 1).**
- vkd3d 1.19 now compiles every generated shader seen on that route (13 `psh`, `ffp`, `vsh`, with the `TEXCOORD8`
  fallback for the two vertex shaders) and every fixed one: the renderer's 13 `compile_src` shaders (with 2x internal
  resolution for the scaler) and the window's and HUD's 4.
- vkd3d's bytecode, put in `shader_cache\` under the same names, renders as Microsoft's does: Pioneer 2 differs in
  77 pixels; in the Forest, frames from the same spot differ only in the moving laser-fence beams and animated HUD
  icons. The forced fallback with Microsoft's compiler matched the normal path in Pioneer 2 and the Forest.
- The normal path on Windows (Microsoft's compiler, `SV_ClipDistance`) is unchanged: same pictures as before.
- Seen along the way, not caused by this: the warp lands the camera at different angles from run to run (timing:
  a run that compiles shaders lands differently from one that loads them all from cache). At one of those angles,
  with the camera in the Forest 1 laser fence, its beams cross the screen as wide cyan bands on every path,
  Microsoft's compiler included. Not looked into.
- Not tested yet: on the Deck itself; Proton Stable, whose vkd3d is older than 1.19.

## Pass 43: Vulkan renderer, steps 1-2: transformed batches (2026-12-19)

**What.** A Vulkan renderer behind `Nv2aBackend`, selected with `RECOMP_GPU=vk` (D3D11 stays the default). Design
agreed with the user: port our D3D11 renderer's logic rather than adopt burnout3-sw's; reuse the HLSL generators;
present through the existing window by writing surfaces back to guest memory; dependencies as submodules.
- `extern/Vulkan-Headers` and `extern/volk` (vulkan-sdk-1.4.370.0), `extern/glslang` (16.7.0, built without its
  optimizer or tools). volk loads `vulkan-1` at run time, so no SDK is needed to build or run.
- `src/nv2a_hlsl.c`/`.h`: the HLSL generators moved out of `nv2a_d3d11_backend.c` unchanged (with `Consts`,
  `FullConsts`, `PshKey`). `src/nv2a_tex.c`/`.h`: texture sizes, mip levels, hashing and decoding, likewise. D3D11's
  generated HLSL is byte-identical (no new `shader_cache` entries) and `RECOMP_GPUBE_TEXCHECK` found 0 mismatches
  in 3,255 decodes after the move.
- `src/nv2a_vk_backend.c`: Vulkan 1.3 (dynamic rendering, synchronization2), one command buffer submitted and
  waited for when guest memory must hold the drawing (flip, sync, CPU read, a texture made from a dirty surface)
  or when the 64 MB ring for vertices, constants and uploads fills. Simple batches use the fixed shaders, full ones
  the combiner uber-shader (`ps`/`ps_w`); pipelines are keyed by blend, depth, stencil, depth bias and formats.
  Ported from D3D11: blend/compare/stencil mappings, samplers (mip filters, LOD bias, anisotropy), alpha test,
  polygon offset, W-buffer (`ps_*_w`), window-clip scissor, depth clamp instead of clipping, depth surfaces
  (D24S8, or D32S8 where it is missing, as on AMD), clears, swizzled surfaces, and `tex_from_surface`: a texture
  that reads a surface exactly samples its image, a swizzled target its copy from when it was bound (`rt_snap`).

**Bugs found on the way.**
- Device lost on the first textured draw: glslang's C API applies `shift_binding` only in
  `glslang_program_map_io`, which the standalone compiler always calls and we did not. Textures and samplers landed
  on binding 0, the constant buffer. Found by bisecting with a submit after every draw, before a validation
  layer was available.
- Found by the validation layer: glslang turns HLSL `discard` into `OpDemoteToHelperInvocation`, which needs
  `shaderDemoteToHelperInvocation` (core in Vulkan 1.3, now enabled).
- The city ran at 1 frame per 13 s: it samples a 1024x1024 swizzled surface (0x812C7000) while drawing into it,
  and each such draw wrote every surface back and re-uploaded the texture. Fixed by the D3D11 behaviour above.

**Verification (Windows, RTX 3080, headless and muted, testsave copy, title -> Pioneer 2 -> Forest 1).**
- No device loss or Vulkan errors through boot, menus, Pioneer 2 and Forest 1, with Khronos's validation layer
  (`RECOMP_VK_VALIDATION=1`, which now logs its messages as `[VK] error:`/`warning:`, each once) and again with
  synchronization validation (`VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true`). The layer has to be built with MSVC: a
  MinGW build (CMake picked GCC from PATH) crashed at instance creation. Built from vulkan-sdk-1.4.370.0 with
  `-G "Visual Studio 18 2026" -DUPDATE_DEPS=ON`, loaded with `VK_ADD_LAYER_PATH=<build>\layers\Release`. Pioneer 2 and the Forest render as
  on D3D11 (same scene; the pixel difference is the camera landing elsewhere from run to run). D3D11 still renders
  both as before.
- 28.4 fps in Pioneer 2 against D3D11's 30.0: 70 of 300 frames over 35 ms, from the full stall and CPU write-back
  at every flip. The Zig build (the setup's toolchain) builds the new files without warnings.
- Not done yet: specialized combiner shaders, GPU vertex programs and fixed-function (all of PSO's draws arrive
  CPU-transformed here), lazy write-back, the shared-handle present, Linux and Deck testing.

## Pass 44: Vulkan at D3D11's frame rate in Pioneer 2: lazy write-back and early submits (2026-12-19)

**Cause.** `RECOMP_VK_PROFILE=1` (new: the renderer's time per frame, every 300 frames) in Pioneer 2 at 28 fps
showed 13 submit-and-wait round trips a frame: 9.4 ms waiting for the GPU and 5.9 ms copying surfaces back into
guest memory, on top of 6.8 ms recording draws. 12 of them were `sync`, which the executor calls before each of
PSO's semaphore releases: each wrote every dirty surface back, including the 1024x1024 swizzled render target at
0x812C7000. D3D11 does none of that by default (`RECOMP_GPUBE_LAZY_WB`): its sync only completes copies queued
earlier, linear surfaces go back at the flip, and swizzled targets stay on the GPU (`rt_keep`) until the CPU reads
their memory or writes over it (`rt_check`). The remaining waits were the CPU recording the whole frame before
the GPU started on any of it.

**Fix** (`src/nv2a_vk_backend.c`):
- Lazy write-back as D3D11's, under the same switch: `write_back(va, bytes, force)` replaces the write-everything
  flush. At the flip, linear surfaces go back and swizzled ones are kept (`surf_keep`, with a copy of guest memory);
  a CPU read (`cpu_access`), a texture that overlaps a dirty surface without reading it exactly, or a surface
  over the same bytes writes back only the surfaces in that range. `surf_check` drops a kept surface's drawing
  when the CPU has written its memory since, once a frame, as `rt_check`. `sync` writes nothing back.
- Early submits: 32 command buffers between waits. `sync` hands what is recorded to the GPU without waiting
  (`cmd_flush`); the ring, descriptor sets and retired images are reused only after the wait (`cmd_finish`), and
  the fence of the last submit covers the earlier ones.

**Verification (Windows, RTX 3080, headless and muted, testsave copy, title -> Pioneer 2 -> Forest 1).**
- Pioneer 2: 28.4 -> 30.0 fps; frames over 35 ms 70 -> 7 of 600. Per frame: 4 waits instead of 13, GPU wait
  3.3 ms (was 9.4), write-back copy 1.6 ms (was 5.9). Forest 1 at 30.0 fps.
- Pictures in Pioneer 2 and Forest 1 as before. Validation, with synchronization validation, reports nothing.
- For comparison, D3D11's own profile in the same spot: 4.3 ms drawing, 2.3 ms CPU access, 1.4 ms at the flip per
  frame, with its vertex work on the GPU (CAP_FFP/CAP_PROGRAM), which Vulkan still leaves to the CPU executor.
- Left: surfaces are read back in every frame (1.2 ms; a memory compare could skip unchanged ones), and moving
  vertex work to the GPU, which matters more on the Deck than here.

## Pass 45: Vulkan renderer, step 3: vertex programs and fixed-function on the GPU (2026-12-19)

**Why.** With Vulkan at caps 0, the executor transformed and lit every vertex on the CPU before handing batches
over. D3D11 runs that work on the GPU (CAP_PROGRAM, CAP_FFP, passes 31-36). It matters more on the Steam Deck
than on a desktop.

**Change** (`src/nv2a_vk_backend.c`, `src/nv2a_hlsl.h`):
- The back end claims CAP_PROGRAM and CAP_FFP when the device has `shaderClipDistance` (otherwise caps 0 and the
  CPU path, as before). Vertex programs compile from `nv2a_hlsl_prog` into a vertex shader per program and input
  mask (1024-entry cache, as D3D11's `prog_get`); fixed-function batches use the one `nv2a_hlsl_ffp` shader. Both
  read cbuffer b2 (`ProgConsts`, `FfpConsts`, moved from the D3D11 file to `nv2a_hlsl.h` so both back ends share
  one layout), through a new descriptor binding 2. Indices go in the ring, drawn with `vkCmdDrawIndexed`.
- Every register-combiner draw, transformed or not, now uses a pixel shader compiled for its combiner setup
  (`nv2a_hlsl_psh`, `PshKey` as D3D11's `psh_get`, `RECOMP_GPUBE_SPEC_PS=0` for the uber-shader); the back end also
  compiles the uber-shader's `ps_wv` entry, its fallback for GPU-transformed batches with the W-buffer.
- Pipelines are keyed by their shader modules, entry names and vertex layout; the lookup is now a hash table
  (it was a linear search over up to 512 keys per draw). The pipeline is not bound again when it has not changed,
  and constant blocks identical to the previous draw's reuse its copy in the ring (D3D11's `upload_cb_cached`).
- `RECOMP_VK_PROFILE=1` also reports the GPU's busy time per frame (timestamps around each command buffer) and
  pipeline binds, barriers and render passes per frame.

**Bugs on the way.**
- glslang's C API names a SPIR-V entry point after the HLSL function and cannot rename it
  (`glslang_shader_set_source_entry_point` only applies to GLSL): every shader failed to compile with "no matching
  overloaded function". The pipeline key now carries each stage's entry name.
- `vkGetQueryPoolResults` with a 16-byte stride for 8-byte results overran its stack buffer and ended the process
  silently a minute in; the validation layer named it.

**Verification (Windows, RTX 3080, headless and muted, testsave copy, title -> Pioneer 2 -> Forest 1).**
- Pictures as D3D11's and pass 44's in Pioneer 2 and Forest 1. 30.0 fps throughout.
- CPU per thread over 20 s (Pioneer 2 / Forest 1, % of one core): the executor's thread 53 / 47 with CPU
  transforms, 37 / 34 now. The whole process: Vulkan 100 / 101, Vulkan with CPU transforms 125 / 114, D3D11
  145 / 140.
- The validation layer (with synchronization validation) reports one warning, of no consequence: vertex shaders
  write `wv` at location 8, which pixel shaders without the W-buffer do not read.
- Measured and left alone: on this GPU the specialized pixel shaders show more GPU time per frame than the
  uber-shader (8.8 against 5.0 ms). Per-draw timestamps put the draws themselves at about 2 us each with either
  shader, and with a 1x1 scissor (almost no pixels) the uber-shader's frame took 9.1 ms too: the GPU clocks down
  when a 30 fps frame gives it little work, and lighter shaders let it clock lower. Submitting every 200 draws,
  and the ring in device-local memory, changed nothing useful (the latter made surface uploads slower) and were
  taken out.
- Open: under the validation layer (10-15 fps), Forest 1 shows smeared textures after the warp, with CPU
  transforms too. Runs without the layer are correct. Not explained yet.

## Pass 46: Vulkan shader and pipeline cache on disk (2026-12-19)

**Why.** The Vulkan back end compiled every shader from HLSL with glslang, and the driver built every pipeline, on
each run; D3D11 keeps its bytecode in `shader_cache\`.

**Change** (`src/nv2a_vk_backend.c`): under the same `shader_cache/` and the same switch
(`RECOMP_GPUBE_SHADER_CACHE=0` keeps nothing on disk):
- Each shader's SPIR-V as `spv_<fnv64>.spv`, hashed over the HLSL with its preamble, the entry, the stage and
  glslang's version; a file that is not SPIR-V (magic, size) is compiled again.
- The driver's pipeline cache as `vk_pipelines.bin`, read at start when its header names this GPU and driver
  (vendor, device, pipeline-cache UUID), saved every 300 frames when pipelines were built since. Files are
  written beside and renamed over. `shader_cache/` stays out of git and out of packages, as before.
- The 300-frame report gives shaders compiled and loaded, and pipelines built, with their time.

**Verification (Windows, RTX 3080, Ryzen 9 5900X, title -> Pioneer 2 -> Forest 1).** Empty cache: 24 shaders
compiled in 62 ms in all, 60 pipelines built in 42 ms. Second run: nothing compiled, 32 shaders loaded, the same
pipelines built in 4 ms. Frames over 45 ms unchanged (59 and 65: loading, not shaders). Validation clean but for
the known location-8 warning. On this PC the saving is about 0.1 s a session; it is for slower CPUs and drivers
with slow pipeline builds (the Deck, Mali on Android).

## Pass 47: native Linux x86-64 build boots to the title on Vulkan (2026-12-19)

**What.** The first native Linux executable (no Wine), on the Vulkan renderer.
- `src/host_posix.c`: entry point and SIGSEGV/SIGBUS handler (trapped MMIO through `xbox_PosixMmioFault`), the
  SDK's SDL window, settings from the environment only. `src/host_net_posix.c`: a stub `host_net.h` whose
  sockets all fail with `WSAENETDOWN` (offline needs none).
- `CMakeLists.txt`: the Win32 host, `guest_frame.c`, Winsock host, D3D11 renderer, `frontend/` and Windows
  libraries only under `WIN32`; Linux links `m` and `dl`. `src/main.c`: `RECOMP_GPU` defaults to `vk` off Windows.

**Cause of the first hang.** The game stalled after D3D connected its vblank interrupt, before DirectSound started
the APU (the log warned `AC97: could not arm the bus-master write trap`). `ac97_arm_write_trap` in
`sdk/src/kernel/xbox_memory_layout.c` took its POSIX (`mprotect`) branch only on arm64; on x86-64 Linux it fell
through to the Windows `AddVectoredExceptionHandler` path, which fails there, so DirectSound's AC'97 channel reset
spun forever. The POSIX fault side (`xbox_Ac97PosixFault`, x86-64 decoder) was already built for x86-64 Linux.
**Fix:** that branch is now `!defined(_WIN32)` (the earlier check already returned for hosts without a decoder).
Exported to `patches/sdk-local.patch`.

**Verification (WSL Ubuntu 22.04, gcc 11.4, CMake 3.22, SDL 2.30.11 built locally, libssl-dev; headless and
muted, testsave copy, build in `~/pso-build` from `/mnt/d`).** Configures and builds (only `%lu` format warnings
in the SDK). Boots through the intro to "PRESS START BUTTON" at 30.0 fps on llvmpipe (WSL has no GPU Vulkan);
`RECOMP_FB_DUMP` frames match the Windows title screen.
- Not done: the POSIX `RECOMP_PGRAPH_TRAP` (Windows-only; plan says PSO hangs on a black screen after Start
  without it), input, sound out, a real GPU, the Deck.
- Noticed: OHCI reported "operational after 59800 ms" against about 5600 ms on Windows. Not looked into.

## Pass 48: software-method traps on POSIX; native Linux gets past Start (2026-12-19)

**Cause.** `RECOMP_PGRAPH_TRAP` was an empty stub off Windows, so D3D's wait for its trap handler (`sub_0039E640`,
`NO_OPERATION` 5, no timeout) never ended once the title locked a texture after Start (plan.md, 2026-12-12).

**Fix** (`sdk/src/kernel/xbox_memory_layout.c`, exported to `patches/sdk-local.patch`). The trap code already ran
on the SDK's Win32 compat layer (recursive critical sections, events, `VirtualProtect` as `mprotect`); only its
vectored handler, which single-steps the title's write to the read-only PGRAPH page, was Windows-only. On the
POSIX hosts with a store decoder (arm64, x86-64 Linux) the same block is now built, and `xbox_PgraphPosixFault`
(called from `xbox_PosixMmioFault`) emulates the faulting store with the decoder the AC'97 trap uses, under the
page's lock, then applies PGRAPH_INTR's write-1-to-clear and signals the waiting GPU thread as the Windows
single-step does. The protected size is the host page (16 KB on arm64 Darwin). As for AC'97, a plain store by
another thread while the page is open for an emulated one is not seen.

**Verification (WSL, llvmpipe, headless and muted, testsave copy, `RECOMP_PAD_LIVE`).** `software-method traps on`;
traps raised (`data 00000028`, `00000009`) and acknowledged, no "not serviced" give-ups. Start, then A three times:
GAME DATA, its Confirm menu, SELECT GAME MODE and SELECT CHARACTER (Nort, Claude, BuddyBoy) render correctly. The
MSVC build still compiles.
- Frame rate in WSL is not a measure here: the title ran 10-16 fps on llvmpipe in this session with traps on and
  with `RECOMP_PGRAPH_TRAP=0` alike (pass 47's 30 fps run was the same build path), its GPU busy time per frame
  climbing to 20-30 ms. `RECOMP_TRAP_SPIN=0` made no difference.
- Then, same setup (2026-12-19): SELECT GAME MODE -> Offline -> Nort -> Episode I loads Pioneer 2 (Nort's room,
  HUD and shadows as on Windows), no trap give-ups or faults. About 7 fps there on llvmpipe. The failed opens of
  `map_lobby_10*`/`map_vs0*` are probes that fail on Windows too.
- Not done: the field; a real GPU; the Deck.

## Pass 49: native Linux in the field and online; pso.ini on Linux (2026-12-19)

All in WSL (Ubuntu 22.04, llvmpipe), headless and muted, testsave copies, build in `~/pso-build`. New local scripts in
`private/parity/` (not committed): `linux_field.sh` (title -> Pioneer 2 -> `warp`, frames), `linux_online.sh` (title ->
ONLINE GAME -> lobby), `linux_stacks.py` (launches the game as its child so it may read `/proc/<pid>/mem`, stops it, and
names each thread's pc and the code addresses on its stack with `nm`: a backtrace without gdb or ptrace rights).

**USB "60 s" was WSL plus a wrong log (pass 47's note).** `[OHCI0] operational after N ms` multiplied the controller
thread's passes by 20, but a pass is `OHCI_TICK_MS` (4 ms), so it overstated the time five times. Wall clock from
launch: 1.8 s with the disc on WSL's own ext4, 9 s from `/mnt/d` (WSL's 9P share of the Windows drive, slow for the
boot's disc scan). Not a Linux problem. **Fix:** the log uses `OHCI_TICK_MS` (`sdk/src/usb/ohci.c`, exported to
`patches/sdk-local.patch`).

**Field.** Nort, Pioneer 2, `warp 1`: Forest 1 renders as on Windows (terrain, fog, HUD, effects); no `[ICALL] Failed`,
no faults. About 7.5 fps on llvmpipe, so movement over a few seconds is short; not a measure.

**Sound.** `RECOMP_AUDIO_WAV` over 60 s from boot: silent until the intro music at about 25 s, then RMS 900-1,200, so
the APU mixes and feeds SDL on Linux. Output to a real device not heard (WSL, muted).

**pso.ini on Linux.** The Linux host read settings from the environment only. `frontend/settings.c`, `controls.c` and
`ini.c` were already portable; `gamertags.c` now is too (`stat`, `getrandom`, the save folder as the SDK's POSIX default
`$XDG_DATA_HOME/xboxrecomp` or `~/.local/share/xboxrecomp`; moving saves to another folder, which only the Windows launch
screen offers, fails on Linux). CMake builds those four files on Linux, and `host_posix.c` calls `settings_load` /
`settings_export` and applies analog movement and the right-stick camera as `host_win32.c` does (both hook the guest's
own pad read, so they need nothing from the host). Linux-built code honours Fullscreen, WindowScale, VSync, Anisotropy,
Rumble, Keyboard and Server; InternalScale, AspectRatio, FrameRate, ShowFPS and MouseCamera have no effect there yet (SDL
window shows the 640x480 guest frame at 4:3). Checked: a run in a folder without `pso.ini` writes one with the defaults,
no `[SETTINGS]` errors. MSVC Release still builds.

**Sockets on Linux (`src/host_net_posix.c`).** Replaces the stub that failed every call. BSD sockets with the guest's
Winsock numbering translated: SOL_SOCKET options (int ones by table; SO_LINGER's u_short pair, SO_DONTLINGER, and the
SND/RCVTIMEO DWORD of ms as a `timeval`), TCP_NODELAY, errno to WSAE* codes (Linux errno numbers past 34 differ from
BSD's, so they are listed), `MSG_NOSIGNAL` on sends (EPIPE instead of SIGPIPE), `poll()` for `select()`, and a socket
on fd 0 moved off it (the shim reads handle 0 as none). Any other option is refused with WSAENOPROTOOPT and logged as
`[NET] socket option ... not translated`. **Verified** against `private/newserv` (reached from WSL at the Windows host's
WSL address, `PSO_SERVER=172.28.80.1:9500`): `socket(2, 1, 0)`, `connect` = 0, newserv logged `Login: Account:2FFCBE05
via XB user ID 0000000100090000`, Ship Select, then `Joined lobby 00000001`; the frame shows Nort in lobby
`phorever-dev:01-01`. No untranslated options logged. Run on `RECOMP_GPU=cpu` because of the next item.
- Noticed: `private/newserv/system/config.json` now has `"xb": [9500, ...]`, so newserv listens on 0.0.0.0:9500 (all
  interfaces), not loopback only as plan.md's newserv notes describe. Left as it is.

**Open: llvmpipe stalls after ONLINE GAME.** On Vulkan in WSL, choosing ONLINE GAME stops presenting (0.86 fps, then no
flips). `linux_stacks.py`: the push-buffer thread waits in `vk_present_sync` -> `write_back` -> `cmd_submit` for a
submit to finish; the game's D3D thread spins in `sub_0039E4A0` waiting on the GPU; one more thread loops in a few
bytes of JIT code (anonymous executable memory: llvmpipe running shader or vertex code). The same flow on Windows with
`RECOMP_GPU=vk` on the RTX 3080 reaches the Hunter's License screen at 30 fps, so it is llvmpipe (or a draw that only it
takes forever over). The combiner and lighting loops are all bounded (8 at most). Not looked into further; check on
Kubuntu's real GPU first.

## Open: Pioneer 2 at 18-20 fps on the Steam Deck (2026-12-19)

**Symptom (user, Deck, Proton).** The centre of Pioneer 2, and the area outside the teleporter from the Principal's office,
run at 18-20 fps every visit, also with the Pure preset (1x internal resolution), so not shader compiles or GPU fill.

**Measured on Windows (Ryzen 9 5900, headless, plaza centre, about 3,900 draws a frame): 30 fps with room to spare.**
- Game thread: about 13% game logic (about 4 ms a frame), 52% spinning in D3D's kickoff loop (`0x0039E4E4`, the PFB flush
  wait, mostly the intended flip-hold pacing), 34% blocked. Push-buffer thread (`nv2a_ack_thread`): about 30% busy
  (about 10 ms a frame, no function over 2.5%; our D3D11 calls plus the driver 5-8%), the rest asleep.
- Not the cause: `getenv` per draw (400 extra environment variables, no change); the ack thread's 250 us idle sleep
  (forced to 1 and 2 ms, still 30 fps); DXVK's per-draw cost (DXVK 3.2.1 on Windows: +0.4 ms draw, +0.5 ms present a
  frame, still 30 fps).
- A Wine-specific cost found, too small alone: about 2,500 trapped APU/OHCI register writes a second (about 85 a frame),
  each an access violation; under Wine each one is a signal plus Wine's exception dispatch.

**Profiling note.** `private/parity/samp.py` names native frames wrongly in a Release build: functions without public
symbols (the SDK's and the renderer's statics) take the nearest public name, often `sub_00368A80`, the last generated
function. Linking with `/MAP` (the `LINK` environment variable) and resolving addresses through the map fixes it.

**Next, on the Deck.** Launch options `RECOMP_GUEST_CPUS=3 %command%` (the guest threads are pinned to CPU 0, which the
Deck's interrupts and Steam/gamescope also use), and `RECOMP_GPUBE_PROFILE=1 %command% 2>/home/deck/pso-err.txt` in the
plaza for about 20 s. If neither settles it, `perf` on the Proton process: Wine (signals, synchronisation) or game code.

**Deck results (2026-12-19).** `RECOMP_GUEST_CPUS=3`: no change, so not contention on CPU 0. `RECOMP_GPUBE_PROFILE=1`
with `2>` gave nothing from the game: `Phorever.exe` is a GUI-subsystem program with no console, so under Proton its
stderr goes nowhere (also why pass 42's `[GPUBE]` errors never reached the Proton log). A `RECOMP_LOG_FILE` option
(stderr to a file) would fix that; not done yet. Next: Steam's performance overlay, level 4, in the plaza (GPU % and
clock, CPU % per core, TDP and GPU clock limits off).

**Overlay (user, Deck).** GPU under 20%. CPU 0 in the 80s in Pioneer 2, 90s in the slow area (where the guest threads
are pinned by default). Frame rate improves the longer the user runs around, so shader or pipeline compiles are back
in question: the Pure preset rules out GPU fill, not compiles. Under Proton a new shader costs D3DCompile (Wine's
vkd3d-shader, on the calling guest thread, so on CPU 0) on a `shader_cache\` miss, plus DXVK's own compile. Next: a
relaunch test (does a second visit after restarting start at 30 fps?) and whether `shader_cache\` fills and persists.

**Relaunch (user, Deck).** The same spots slow down for 30-60 s on every launch, so either `shader_cache\` isn't
persisting under Proton or the cost is something it doesn't cover (DXVK's compiles, texture uploads).
- Found, small: under Wine's compiler `s_no_clipdist` starts clear each launch, so the first `CLIPDIST` shader
  (`ffp`/`vsh`) missed its cached noclip build and was compiled twice (once failing) every launch. Now the fallback
  looks for the noclip `.cso` before compiling (`read_cso`, `src/nv2a_d3d11_backend.c`). One shader a launch: not
  the 30-60 s.
- New `RECOMP_LOG_FILE=<path>` (`src/host_win32.c`): stderr to a file, so the game's log can be read under Proton
  (Wine path, e.g. `Z:/home/deck/pso-err.txt`). The existing `[GPUBE] vertex program ...: compiled` /
  `from shader_cache` lines then show whether the cache hits on the second launch.
- Verified on Windows: Release builds clean; a 30 s headless, muted run with a testsave copy wrote 5,919 lines to the
  log file, vertex programs `from shader_cache`. The noclip branch only runs with a compiler that rejects
  `SV_ClipDistance`, so it is untested until the Deck.

## Pass 50: 30 fps on a real Linux GPU; the launch screens on Linux (2026-12-20)

Kubuntu, Ryzen 9 5900, RTX 3080 (Vulkan), GCC build in `~/pso-build`, `RECOMP_EXT_VMA=1`.

**18-22 fps on Linux: SuspendThread never suspended.** The title screen and Pioneer 2 ran at 18-22 fps (the frame-time
histogram, which is wall clock; the `[GPU] n fps` figure uses `clock()`, process CPU time, and reads high). `perf`:
87% of the samples in `sub_00342720`, a spinner of PSO's sound library that counts `MEM32(0x5AC2E8)++` until
`MEM32(0x5AC300)` is set. The library's lock runs it at HIGHEST: enter (`sub_00342640`) raises the caller's priority
and resumes the spinner (handle at `0x7617AC`), leave (`sub_00342680`) suspends it again (`NtSuspendThread`, ordinal
231). On the console that thread then stops. The POSIX `SuspendThread` in `win32_compat.c` only counted, so the
spinner ran for ever on the one core all guest threads share (`RECOMP_GUEST_CPUS=0`), and the main thread's wakeups
missed vblanks (frames of 45 ms and more). The bridge also ignored `CreateSuspended`, so the spinner started running at
once. **Fix** (`sdk/src/platform/win32_compat.c`, `kernel_bridge.c`, exported to `patches/sdk-local.patch`):
- `PsCreateSystemThreadEx`'s `CreateSuspended` reaches `CreateThread` as `CREATE_SUSPENDED`.
- Suspending another thread sends it a real-time signal (`SIGRTMIN+5`). If it is in recompiled code (its pc inside the
  `sub_*` symbols, read from `/proc/self/exe`'s symbol table at the first suspend, 25,022 functions in 25 ranges), it
  waits in `sigsuspend` until resumed; `ResumeThread` signals it again. Anywhere else (libc, a lock, the kernel bridge)
  it is not stopped there but at its next kernel call (`w32_SuspendCheckpoint`, in `kernel_thunk_dispatch_body`), so it
  never stops holding a host lock. With `RECOMP_GUEST_LOCK` on, only the checkpoint is used.
- Tried first, reverted: `SCHED_IDLE` for LOWEST/IDLE threads (an idle meter was not the spinner; LOWEST starved real
  workers, 16 fps).
- **Verified:** 110 s headless and 100 s windowed with sound: every report window ~300/300 frames in the 23-35 ms
  bucket, no thread above 12% of a core, no underruns, no crashes. Windows build not rebuilt with this change (the
  code is under `!_WIN32` / `__linux__`; the bridge's `CREATE_SUSPENDED` is shared).

**The launch screens on Linux.** `frontend/window_sdl.cpp`: the same RmlUi screens as Windows (launch, settings,
controls, gamertags) in an SDL2 window drawn with OpenGL 3.3 (RmlUi's SDL platform and GL3 renderer backends).
- Frames: the SDK's flip copies the guest frame as for its own SDL window; a title's own window now attaches to that
  hand-off instead of `xbox_HostWindowMain` (`xbox_FramebufferWindowAttach/Detach/Latest/Flips/Title`,
  `sdk/src/video/fb_present_sdl.c`), and draws it 4:3 with the Filter setting.
- Input: pads through the controls screen's layouts (`read_pad` in `src/host_posix.c`, from the new
  `xbox_InputGetPadState`, the SDL pad without the SDK's keyboard merge), keys through SDL into the SDK's key table,
  mouse camera with SDL's relative mouse mode, Esc / L3+R3 for the settings, F11 and Alt+Enter for fullscreen, closing
  waits for a save in progress. `--play` skips the launch screen; `RECOMP_FRONTEND=0` keeps the SDK's window.
- Grayed out on Linux ("not on Linux yet", value unchangeable, help line says so): Aspect ratio, FPS counter (the frame
  rate is in the title bar), Internal resolution and Frame rate, which are D3D11 renderer features; Save folder
  (moving saves is Windows-only in `gamertags.c`; `RECOMP_SAVE_DIR` instead).
- **Verified** on the RTX 3080: launch screen, title screen at 29.9-30.0 fps in the window, settings over the game and
  from the launch screen with the grayed rows. A quick run by the user: "the game runs great". Keyboard, pad and mouse on the
  screens not checked one by one.
  Not built on Windows yet (the Windows code paths are unchanged, behind `_WIN32`).
- Seen, older than this pass: with Frame rate on "Match monitor (Interpolated)" the value wraps to two lines, pushing
  the next row's arrows left and the last button below a 1280x960 window.
- Not yet on Linux: typing into chat from the keyboard; the mouse-and-keyboard pad (`RECOMP_MKB`, Win32 raw input).

## Pass 51: widescreen on Linux; the window fed by guest_frame.c (2026-12-20)

Kubuntu, RTX 3080, Vulkan.

**guest_frame.c on Linux.** The Linux window took the guest's 640x480 frame from the SDK's `fb_present_sdl.c`
(pass 50's hand-off, now removed again). It now gets its frames as the Windows window does, from `src/guest_frame.c`,
built on Linux over the SDK's Win32 compat layer (three shims: `InterlockedExchangePointer`, `PAGE_GUARD`,
`_snwprintf`). That file defines the `xbox_FramebufferWindow*` functions, so the SDK's `fb_present_sdl.c` is no longer
linked (headless runs call `pso_boot` directly; `RECOMP_FRONTEND=0` is gone). It brings the window what Windows has: the
frame provider a renderer can hand a larger frame through, the display aspect, the vblank latch and the FMV overlay.

**Widescreen.** `window_sdl.cpp` now works out the display aspect from Aspect ratio (fixed, or the window's for "Match
window"), sizes the window for it, draws the frame at it and tells the game (`guest_frame_set_aspect`), whose widescreen
code in `src/recomp_manual.c` widens the 3D view and keeps the 2D screens 4:3. Aspect ratio is no longer grayed out.
- **Verified:** windowed, `RECOMP_DISPLAY_ASPECT=16:9`, Nort into Pioneer 2 by `RECOMP_PAD_LIVE`: the room fills the
  16:9 window, the title screen is 4:3 between bars, 30 fps in the title bar.
- Seen: in Pioneer 2 about 1 frame in 10 is slow (35 ms and more) for the first minute, at 4:3 the same, so not the
  aspect; likely first-visit pipeline compiles (the Deck's slow spots also settle with time). Not looked into.

## Pass 52: high resolution in the Vulkan renderer (2026-12-20)

As D3D11's: framebuffer-sized linear surfaces (640x480, unswizzled) are drawn at the window's request
(`guest_frame_set_target_size`, from Internal resolution and the display aspect) or `RECOMP_GPUBE_SIZE`/`_SCALE`. Their
depth buffers, viewport, scissor (window clip scaled), clears and polygon-offset slope follow. Each has a title-size
image beside it: the write-back blits the drawing down into it (linear filter: exact for 2x, a center sample beyond)
and reads that to memory, and a read from memory goes into it and is blitted up. Render-to-texture targets and swizzled
surfaces stay at title size. The scale is read once a frame, after the flip; a surface whose scale changed is written
back and remade. `vk_present_frame` (registered with `guest_frame_set_provider`) reads the flip's large surface back
whole for the window, if it was drawn that frame; otherwise the window shows guest memory. Internal resolution is no
longer grayed out on Linux.
- **Verified:** windowed, 16:9, `RECOMP_GPUBE_SCALE=3` ("[VK] drawing at 2560x1440"), Nort into Pioneer 2 and a walk:
  geometry, HUD and shadow right and plainly sharper than 1x; frame times as at 1x (title 300/300 in 23-35 ms).
- Not done: D3D11's area-weighted downsample (memory's copy only matters where PSO reads its frame back) and the
  shared-texture path (Windows only). Not checked: 565 framebuffers at scale, a resize while playing.

## Pass 53: frame interpolation in the Vulkan renderer (2026-12-20)

Frame rate above 30 now works on Linux. A port of the Direct3D 11 renderer's "Frame recording & 3D interpolation":
- **Recording** (`nv2a_vk_backend.c`): `vk_draw_body` is split into working out a `DrawState` (pipeline, constants,
  views, samplers, scissor, bias, blend constants, stencil ref) and `issue`/`issue_draw`. Each draw and clear into a
  640x480 linear 32-bit surface is recorded with its vertices, indices and vertex-stage constants. It is committed at
  the window's present with its time (`rec_commit`, D3D11's timing), and recording starts afresh at the flip hook.
- **Matching and blending**: D3D11's code (helpers, `rec_match_frames` and the rest, `interp_ffp_consts`/`_vertices`,
  particles, `interp_pick`, the diagnostic line), copied as it is apart from the clock and two debug-dump fields.
- **Lifetimes**: recorded draws keep their views. While interpolation is on, a texture that is rewritten or evicted
  retires 6 frames late (`late_retire`). A surface read as a texture is copied as it was (`rec_stable_view`, per
  `Surf.gen`); if a frame runs out of copies it is marked broken and not replayed. Pipelines and samplers are never
  freed.
- **Replay** (`vk_render_interp`, the window's thread): it has its own command buffer, ring and descriptor pool, and
  a second queue where the device has one. `s_vk_lock`, taken at every entry point, is held only to pick and pin the
  two frames and to submit. The frame is read back into a host buffer, and the window waits on a fence of its own.
  The game's garbage freeing waits for an in-between frame still in flight on the other queue.
- **Window**: `guest_frame_render_interp_pixels` hands in-between frames over as pixels; `window_sdl.cpp` shows them,
  paces to 60, 120 or the monitor's rate, and puts "shown: n" in the title. Frame rate is no longer grayed out.
- **Core sharing**: once the game's thread exists, the window's thread keeps off the guest core and its SMT siblings
  (`keep_off_guest_core`; cpu 0 and 12 here). Sharing them made the game miss frames at high rates.

Found on the way:
- Replaying under the lock with GPU waits slowed the game (Pioneer 2: 200/300 frames in 23-35 ms against 280/300).
  That is why the replay got its own lane: the game's lock waits dropped from about 3 ms a frame to nothing.
- When the monitors are in power-save (DPMS off) on KDE Wayland, `SDL_ShowWindow` waits forever for the window to be
  mapped. Not this code's.

- **Verified:** windowed, 16:9, Nort into Pioneer 2 and a walk. `RECOMP_INTERP_DIAG=1`: about 99% of draws matched
  (around 700 exact and 600-1000 vertex-lerped per in-between frame, 0-15 unmatched), camera found on every frame, no
  cuts, speed 0.96-1.00. Shown frame rate from the title, with game frames in 23-35 ms out of 300:
  - 60 at 2560x1440: shown 60, 286/300 (as with interpolation off).
  - Match monitor (144 Hz) at 1706x960: shown about 120, about 220/300.
  - Match monitor at 2560x1440: shown about 92, about 240-270/300.
  - 30 (off) and a headless run: unchanged.
- Not reached: the full 144 Hz. Each in-between frame goes GPU to host, is copied, then uploaded to GL (about 15 MB
  at 1440p). Vulkan-to-GL memory sharing (`GL_EXT_memory_object_fd`) would remove that.
- Not checked: the Windows build (`nv2a_vk_backend.c` builds there too: SRWLOCK for the lock), a fight's particles,
  smoothness by eye.

## Pass 54: setup-linux.sh builds the native Linux game (2026-12-20)

**What.** The player's Linux setup made only `Phorever.exe` for Proton (pass 41), so a native build meant building
the checkout by hand. Now `bash setup-linux.sh <iso>` builds a native `Phorever` from the disc image, and
`--proton` keeps the old path.

**How.**
- `tools/setup_game.py --native`: configures with the system's compiler (no Zig toolchain file) into
  `build/player-linux`, then puts `pso_recomp` beside the repo as `Phorever` (a new file renamed over the old, so a
  running copy doesn't block it) and `ui/`.
- `setup-linux.sh`: native unless `--proton`; skips the Zig download when native. Before anything else it test-compiles
  a file that includes `stdio.h`, `<string>`, `SDL.h`, `openssl/evp.h` and `epoxy/gl.h` with `pkg-config` flags.
  A package check would pass on SteamOS, which keeps packages but strips their headers. If that fails it prints the
  install command for SteamOS (the `steamos-readonly`, `pacman-key` steps and a reinstall that puts the headers
  back), Arch, Debian/Ubuntu or Fedora, and points at `--proton`.
- `/Phorever` is in `.gitignore`, like `/Phorever.exe`.

**Verified** (WSL Ubuntu 22.04, a fresh copy of the tracked files plus the ISO):
- Without SDL2 on `pkg-config`'s path, it prints the apt command and stops (exit 1).
- With it, ISO to `Phorever` in 5m22s. A 90 s headless, muted run with a copy of the test save: Vulkan on llvmpipe,
  about 2350 flips, no `[ICALL] Failed`.

**Not checked:** the frames by eye, the SteamOS/Arch/Fedora package lines on those systems (the Deck is next), and
`--proton` after the change (its path is unchanged apart from the argument).

## Pass 55: a gamertag can be made before the save folder exists (2026-12-20)

**Symptom.** On the Steam Deck, the first gamertag on the launch screen failed: "Could not save gamertags.ini in the
save folder."

**Cause.** `gamertag_add` writes `<save folder>/gamertags.ini`, but the save folder (`~/.local/share/xboxrecomp`,
or `%LOCALAPPDATA%\xboxrecomp` on Windows) is made by the SDK only once the game starts (`kernel_path.c`). On a new
machine the launch screen comes first, so there was no folder to write to. Not seen before because every machine it
ran on had already run the game. A new Windows PC would have hit it too.

**Fix.** `make_save_folder()` in `frontend/gamertags.c` makes the folder and its parents before the write
(`mkdir` each part on POSIX, `SHCreateDirectoryExW` on Windows).

**Verified:** a small test program over `gamertags.c` and `ini.c` with `HOME` set to an empty folder (WSL): the
unfixed file gives exactly the Deck's error; the fixed one writes `gamertags.ini` and reads it back. The Linux game
rebuilt; the Windows frontend library compiles with MSVC. Not yet retried on the Deck.

## Pass 56: the launch screen starts black in fullscreen on the Steam Deck (2026-12-20, not yet confirmed)

**Symptom.** With `Fullscreen = 1` in `pso.ini`, the Linux launch screen is black on the Deck, in Desktop and Game
Mode. It still works blind (Down and Quit respond); windowed it shows.

**Likely cause.** `open_window` made the SDL window hidden and fullscreen at once (`SDL_WINDOW_HIDDEN |
SDL_WINDOW_FULLSCREEN_DESKTOP`), then showed it. Under X11 (KDE's session and gamescope's XWayland) SDL2 can map such
a window without ever presenting to it.

**Fix.** `frontend/window_sdl.cpp`: the window is always made windowed; `apply_settings` (which starts by taking it
as windowed) makes it fullscreen right after `SDL_ShowWindow`, the same path F11 uses.

**Verified:** builds. Not seen yet: WSLg can't show this; the Deck test is pending.

## Pass 57: Linux holds the whole guest window by default; the Deck crashed after Play (2026-12-20)

**Symptom.** On the Steam Deck, after Play and a moment of "Starting...", SIGSEGV in `sub_003A4880` (D3D's start-up)
at the store `MEM32(0x80000000) = edx` (0x003A4C2x, the push-buffer GET seed), on the game thread.

**Cause.** Without `RECOMP_EXT_VMA`, the POSIX layout reserves only the 64 MB base and its mirrors, and maps the
contiguous window at `base + 0x80000000` later, at a fixed address. Linux places mappings top-down, so that range can
already be taken. On the Deck the launch screen loads radeonsi (and the window's GL) before Play, and its mappings
held it: the window wasn't mapped, the first store there faulted, and `on_fault` declined it. Kubuntu worked because
it ran with `RECOMP_EXT_VMA=1` (pass 50); WSL's llvmpipe left the range free.

**Fix.** `src/main.c`: `RECOMP_EXT_VMA=1` is a default on non-Windows builds (`pso_set_defaults`), so the whole 4 GB
guest window is reserved first and each fixed window is carved out of it.

**Verified:** the user's Deck run with `RECOMP_EXT_VMA=1` got past Play into the game. WSL with the new default and
no variable set: "Contiguous window: 64 MB at Xbox VA 0x80000000", 60 s headless at 30 fps, no `[ICALL] Failed`.

## Deck profile, native Linux build: Pioneer 2 at 13-17 fps (2026-12-20, open)

Profiled over SSH (`perf`, `RECOMP_VK_PROFILE=1`, the user standing in the plaza centre, Pure preset, windowed,
v3 build). Native is as slow as Proton was, so Wine is not the cause.

- **Clocks.** `amd-pstate-epp`, EPP `balance_performance`: all cores held at 2.42 GHz, never the 3.5 GHz boost,
  because no core is fully loaded. With EPP `performance` (`sudo tee .../energy_performance_preference`, not
  persistent): frame 47 -> 36 ms, frames in 23-35 ms 19% -> 67%. Better, still not 30 fps.
- **Threads** (15-20 s samples): the game thread (pinned to cpu 0) runs about 63%, of which 86% is D3D's wait in
  `sub_0039E4A0` for the push-buffer thread; its own work is about 4-5 ms a frame. The push-buffer thread
  (`nv2a_ack_thread`) runs about 55-65%: about 26 ms of CPU a frame at 2.4 GHz (about 10 ms on the Ryzen 9 5900),
  spread over `write_back`, `surf_prepare`, `vk_draw_body`, `fetch_attr`, `nv2a_pb_exec_method`, `draw_ffp_batch`;
  about 19% of it in libc (mostly what looks like memcpy) and 14% in RADV. The two threads mostly take turns.
- **`[VK-PROF]` per frame at 2.4 GHz:** frame 47 ms; draw 12.9 (tex 1.6); surface reads 2.7; write-back copy 3.3 and
  GPU wait 3.2 around the flip; GPU busy 3.5. The GPU is mostly idle.
- Profiler overhead to discount: `timespec_get` in `RECOMP_VK_PROFILE` (`nv2a_vk_backend.c`) is about 7% of the
  push-buffer thread.
- Sound spinner `sub_00342720` (pass 50) still takes about 9% of cpu 0.

Candidate fixes, not chosen: present through a Vulkan swapchain instead of copying each frame back for the GL window
(removes the write-back copy and its GPU wait, a design decision); cut the push-buffer thread's per-draw CPU (needs a
frame-pointer build for call graphs); get the CPU to boost without root.

## Pass 58: Pioneer 2's render targets no longer round-trip through memory every frame (2026-12-20)

**Found** (frame-pointer build profiled on the Deck; new opt-in `RECOMP_VK_SURF_TRACE=1` logs each surface read in
or written back during one frame in 300). Every Pioneer 2 frame did seven round trips through guest memory:
- the 640x480 target (`809A0000`) read in, then its first use was a colour clear;
- the 1024x1024 target at `812C7000`, used both linear and swizzled over the same bytes: switching to the linear one
  forced the swizzled one's drawing out (GPU wait, 4 MB through the per-pixel swizzle loop) and read the linear one
  in (4 MB), whose first use was a colour clear; switching back forced the linear one (only that clear) out and read
  the swizzled one in through the swizzle loop (4 MB);
- the 640x480 written back mid-frame (forced) and again at the flip.

`surf_prepare` and the write-backs under it were 21% of the push-buffer thread's CPU, and the four mid-frame
`cmd_finish` waits kept it idle while the game thread waited on it (it ran only 55-65% of the time).

**Fix** (`src/nv2a_vk_backend.c`):
- A target that isn't snapshotted at bind (all but 32-bit swizzled ones) is read in lazily (`need_load`,
  `surf_need`): at its first draw, depth-only clear, or use as a texture. A colour clear over the whole surface
  (as all ours are, D3D11's semantics) needs nothing from memory: the read is skipped, and another surface's pending
  drawing inside those bytes is dropped, since the clear overwrites it (drawing beyond them is still written back).
- A surface remembers when all it holds is a colour clear (`clear_only`, `clear_argb`). When a surface over exactly
  the same bytes and depth is read in and that is the only drawing in the way, it is cleared to that colour on the GPU
  (`surf_fill`, `vkCmdClearColorImage`) instead of write-back plus read: every byte is the same in either layout.

**Verified** (WSL, Pioneer 2): the trace shows the five round trips gone (only the 640x480's mid-frame and flip
write-backs remain); Pioneer 2 frames from v3 and the new build side by side: same picture, the wall monitors
drawn; no `[ICALL] Failed`. On the Deck (user, 2026-12-20): a longer play session with no noticeable slowdown or
frame drops; not profiled.

Left: the 640x480's forced mid-frame write-back (a texture or CPU read of it), the per-draw descriptor sets
(`issue_draw`, 14% of the thread, mostly RADV), `fetch_attr`.

## Pass 59: the Windows build compiles again (2026-12-20)

**Cause.** Pass 53 named a type `DrawState` in `src/nv2a_vk_backend.c`, which is built on Windows too. `winuser.h`
defines `DrawState` as `DrawStateA`, so the Zig (player) Windows build failed with "redefinition of 'DrawStateA'".
No Windows build had run since pass 49.

**Fix.** Renamed to `VkDrawState`.

**Verified.** The player path from the v0.2.0 setup zip (unpacked to a fresh folder, `tools\setup_game.py` with the
zip's own Zig) builds `Phorever.exe`; 70 s headless and muted on a testsave copy: D3D11, 29.1 fps, no
`[ICALL] Failed`.

## Pass 60: the fullscreen launch screen was black because the UI renderer never got its size (2026-12-20)

**Symptom.** As pass 56, whose fix didn't help: with `Fullscreen = 1` the Linux launch screen is black on the Deck.

**Cause.** `frontend_draw` called the renderer's `SetViewport` only when the RmlUi context's size differed from the
window's. RmlUi's SDL event handler sets the context's size itself on `SDL_WINDOWEVENT_SIZE_CHANGED`, so going
fullscreen before the first draw made the sizes match and `SetViewport` never ran. The renderer then asked for 0x0
framebuffers every frame ("OpenGL framebuffer could not be generated. Error code 8cd6", confirmed with gdb) and drew
nothing. Pass 56's guess about hidden fullscreen X11 windows was wrong; native Wayland did the same.

**Fix.** `frontend/frontend.cpp`: `frontend_draw` sets both sizes every frame.

**Verified** on the Deck, Desktop Mode (X11 through XWayland): the old build is black with the error every frame; the
fixed one shows the launch screen fullscreen (1280x800) and windowed, without errors. Not tried: Game Mode, or a
Windows build.

## Pass 61: built with GCC 16, the Linux game crashed soon after Play (2026-12-20)

**Symptom.** Built on the Steam Deck itself (SteamOS 3.9.5, GCC 16.1.1): SIGSEGV in `sub_00401A53` (the USB interrupt
handler), called from `ohci_isr_call`. Reproduced headless with `--play`: 10 s in, `[MMIO] x86-64 undecodable opcode`
`23 34 01`, `[OHCI0] undecoded access at +0x00C`.

**Cause.** GCC 16's `-ffuse-ops-with-volatile-access` folds `MEM32`'s volatile accesses into ALU instructions, here
`and (mem),%esi`. The trapped-MMIO decoder on Linux (`sdk/src/platform/mmio_decode_x86_64.h`) knows only moves, so it
declined the fault.

**Fix.** `CMakeLists.txt`: `-fno-fuse-ops-with-volatile-access` for the game and the SDK, where the compiler has the
option.

**Verified:** on a small test file, the Deck's GCC emits only moves for these accesses with the flag. Rebuilt there
in full: headless with `--play`, still running after 60 s (the old build died at 10 s), no undecodable opcodes. Not
covered: play past the start-up scenes, and Clang on Linux, which wasn't checked.

## Pass 62: the game compiles and links for ARM64; memory ordering for ARM (2026-12-21)

First step towards Android. Compiled for `aarch64-linux-gnu` with Zig 0.16 (Clang 21), `XBOXRECOMP_BUILD_D3D8=OFF` (the
SDK's desktop-GL layer, which needs libepoxy). **Nothing has run on ARM yet**: no ARM64 device, emulator or NDK here.

**Found.**
- All of it compiles: the generated code, the SDK, the Vulkan renderer, glslang and the frontend. One build fix:
  `sdk/src/d3d` is now on the game's include path itself, for two headers that came with the D3D8 library.
- The only library missing at link time is SDL2 (72 functions). OpenSSL is not used: `kernel_crypto.c` has its own SHA-1
  and RC4. With a dummy-driver SDL2 2.30.11 the program links (25,020 `sub_*` functions).
- **Push buffer order.** D3D's kickoff (`sub_0039E4A0`) runs `sfence` between writing commands and moving PUT. The
  lifter dropped it, which x86 forgives. On ARM the push-buffer thread could see the new PUT before the commands.

**Fix** (no change to what x86 does):
- `lifter.py`: `sfence`, `lfence` and `mfence` lift to `RECOMP_FENCE()` (`recomp_types.h`): nothing on x86, a full fence
  elsewhere. Six sites. A regeneration changed only those lines and `recomp_types.h`.
- New `sdk/src/platform/host_barrier.h`. The push-buffer thread reads PUT with acquire and publishes GET with release;
  a fence precedes the semaphore and the `0x400B10` latch (a plain store, as the page may be trapped and the ARM64
  decoder doesn't know release stores).
- `transform_span` reads its `done` counter with acquire (the known risk in `plan.md`).

**Verified.** The ARM64 machine code has the `dmb`, `ldar` and `stlr` in those functions (`transform_span` is inlined, not
looked at). Windows (Zig): 65 s headless and muted, 30.0 fps, no `[ICALL] Failed`. Linux x86-64 (WSL, llvmpipe): 60 s, no
`[ICALL] Failed`, as slow as the 2026-12-19 build in alternating runs. 237 recompiler tests pass. The SDK patch applies to
a fresh clone. Not checked: MSVC, or other threads that share guest memory (sound, USB).

**Known to need work for Android** (read from the code, not compiled):
- Missing or newer in Android's C library: `pthread_cancel` (`TerminateThread`) and `pthread_setaffinity_np` /
  `pthread_getaffinity_np` (guest threads' one core); `sched_setaffinity` with the thread's id can stand in.
- `RECOMP_GUEST_CPUS=0` pins the game to cpu 0, on phones usually a slow core. Set it to a fast one for tests.
- `susp_load_ranges` reads `/proc/self/exe`: right for a command-line program, wrong for a game pack `.so`.
- SDL2's Android version expects a Java app, so a command-line test needs SDL2 with dummy drivers, or none.
- Zig's linker crashes on CMake's `--dependency-file`; the link here was run by hand without it.

## Pass 63: the game compiles and links for Android (2026-12-21)

Built with NDK r30 for `arm64-v8a`, API 30, as a command-line program. Pass 64 runs it.

**Fix** (`sdk/src/platform/win32_compat.c`, Android only):
- `pthread_setaffinity_np` / `pthread_getaffinity_np` come only with API 36: `sched_setaffinity` / `sched_getaffinity`
  with the thread's id instead.
- No `pthread_cancel`: `TerminateThread` returns FALSE. Nothing calls it.
- No `explicit_bzero`: `memset` and a compiler barrier.

Everything else compiled as it was.

**How it was built.**
- `android.toolchain.cmake`, `ANDROID_PLATFORM=android-30`, `ANDROID_STL=c++_static`, `XBOXRECOMP_BUILD_D3D8=OFF`, `-g0`.
- SDL2 2.30.11 with dummy drivers: the NDK's clang under a plain Linux toolchain file with `-U__ANDROID__`, which leaves
  out SDL's Java side. The game is built with `SDL_MAIN_HANDLED`.
- `window_sdl.cpp` and RmlUi's renderer are desktop GL. To link, `GLESv3` and an object with glad's table stand in.
  This build can't open a window.

**Verified.** 45.7 MB, all 25,020 `sub_*` functions, only system libraries needed, segments aligned for 16 KB pages. The
fences of pass 62 are in the machine code (`transform_span` is inlined, not looked at). The changed file still compiles for
ARM64 Linux; the SDK patch applies to a fresh clone.

**To run:** `private/parity/android_run.ps1` copies the program, disc files and test save to the device and plays to
Pioneer 2 with `RECOMP_VK_PROFILE=1`, the guest threads on its fastest core.

**To watch for:** a GPU without `shaderClipDistance`, as Mali may be. The Vulkan renderer then transforms every vertex on
the CPU: right, but slower. The D3D11 renderer has a fallback that clips in the pixel shaders (pass 42); Vulkan doesn't.

## Pass 64: the game runs on an Android handheld (2026-12-21)

Anbernic RG476H (Unisoc T820, Mali-G57, Vulkan 1.3, Android 13), run through `adb`, headless and muted. The first run
gave 1-4 fps. Three causes:

- **The sound spinner was never paused** (`win32_compat.c`). Pass 50 pauses it only when its pc is in recompiled code,
  with addresses taken from the first object `dl_iterate_phdr` lists. On Android that is `linker64`, not the program, so
  no pc ever matched and the spinner held the guest threads' core. Now it takes the object the function itself is in.
- **The main thread missed vblanks** (`win32_compat.c`). It and the sound tick thread wait on the same notification event
  (`0x003AD0E4`, `BlockUntilVerticalBlank`), and each clears it before waiting. Our `SetEvent` woke both, but each
  checked the flag again, so if the tick thread ran and cleared it first, the main thread went back to sleep. Setting a
  manual-reset event now releases every thread waiting at that moment, as on Windows (`set_count`). All POSIX builds had
  this. New check in `sdk/tests/win32_thread_posix`: fails with the old code, passes now.
- **Reading frames back was slow** (`nv2a_vk_backend.c`). Mali's CPU-cached memory is not coherent, so the search for
  cached and coherent memory fell back to uncached. Cached memory is now taken without coherence too, invalidated before
  the CPU reads it, with a transfer-to-host barrier after the copies. Copy: 11.4 -> 0.7 ms a frame.

**Result** (frame time from `[VK-PROF]`; the `[GPU] n fps` figure is process CPU time):
- Title and menus: 33.3 ms, 30 fps.
- Pioneer 2, standing at the spawn point: 46-48 ms, about 21 fps. GPU busy 11 ms. The push-buffer thread and the game
  thread each run about 74% of the time; most of the game thread's is the wait for the other (`sub_0039E4A0`).
- Forest 1, no enemies: 33.7-41 ms, 24-30 fps by view.
- No `shaderClipDistance`, so all vertex work is on the CPU. The pictures look right; not compared with another build.

**Verified.** WSL: `win32_thread_posix`, `win32_handles_posix` and `kernel_events` pass. MSVC build (first since pass
62): builds, 60 s headless on Vulkan, no failed ICALLs. SDK patch applies to a fresh clone. Not rebuilt: the full Linux
game, the Deck.

## Pass 65: Pioneer 2 at 30 fps on the RG476H: vertex work on the GPU without clip distances (2026-12-21)

**Cause.** Mali has no `shaderClipDistance`, so the Vulkan renderer transformed every vertex on the CPU.

**Fix** (`src/nv2a_vk_backend.c`, `src/nv2a_hlsl.c`): D3D11's fallback of pass 42. The vertex shaders put the clip
distances in `TEXCOORD8` and the specialized pixel shaders discard by them (`PSH_CLIP`). SPIR-V links inputs by order,
not by name, so those pixel shaders always declare `wv` as well, which comes before the distances; D3D11's fallback gets
that unused input too. As there, the uber-shader has no clipping variant. `RECOMP_GPUBE_NO_CLIPDIST=1` forces it on
any GPU. GPUs with clip distances are unchanged.

**Result** on the RG476H, frame time before -> after:
- Pioneer 2, standing at the spawn point: 46-48 -> 33.5-34.6 ms. 3-10% of frames take 35 ms or more.
- Forest 1, no enemies: 33.7-41 -> 33.4-34.6 ms.
- GPU busy about 10 ms, as before. The push-buffer thread is still the limit, with little to spare.

**Verified.** Handheld: title to Forest 1, no failed ICALLs, pictures look as in pass 64. Windows (RTX 3080, MSVC, Vulkan),
normal against forced: in Pioneer 2 only animated things differ (idle pose, screens, lights). The Forest 1 pictures
can't be compared: the warp landed in different places. Not tested: combat, crowded areas, D3D11's forced fallback with
the extra input, the Vulkan validation layer (not installed here).

**Combat on the RG476H** (same build, invincible, offline, one player; no failed ICALLs). Average frame time over 300-frame windows:
- 33-35 ms: Dragon, Cave 1 and Ruins 1 with several enemies. Also Forest 2, where no enemies were in the picture.
- 39.5-41.6 ms (about 25 fps): De Rol Le. 39.8 ms: Mine 1 with several Gillchics (one window).
- Drawing takes 15-17 ms of the push-buffer thread there, against 5-9 ms in the areas that hold 30 fps. In De Rol Le the
  GPU is busy only 13-14 ms and the main thread mostly waits, so the limit is that thread's CPU work, not the GPU. Its samples are
  spread out: `__memcpy` 6.4 of about 42 points, the clock 3.4, `vk_draw_entry` 2.7, `fetch_attr` 2.0, the rest under 2 each.

## Pass 66: De Rol Le at 30 fps on the RG476H: less work per draw (2026-12-21)

**Correction to passes 63-65.** Their handheld runs used the PC's `pso.ini` (`FrameRate = monitor`), so every draw was also
recorded for in-between frames that a headless run never shows. The default, 30, records nothing. `RECOMP_VK_PROFILE=1`
cost about 2 ms more. `private/parity/android_field.sh` now sets 30.

**Fix.**
- `src/nv2a_vk_backend.c`: the constants are dynamic uniform buffers, so draws with the same textures and samplers share a
  descriptor set (`draw_set`, 64 kept per pool) instead of building one each. Viewport, scissor, blend constants, stencil
  reference, depth bias and index buffer are sent only when they change (`DrawBind`). Samplers are remembered by their
  registers, and `tex_get_body` works out the texture's size once, not once per surface.
- `sdk/src/kernel/nv2a_pb_exec.c`: a fixed-function batch sent inline has no repeated vertices, so the search for them is skipped.

**Result** in De Rol Le on the RG476H, average frame time over about 40 s:

| Build | Setting | Frame | Frames of 35 ms or more |
|---|---|---|---|
| pass 65 | monitor, profiler on | 39.5-41.6 ms | |
| pass 65 | monitor | 38.7 ms | |
| pass 65 | 30 | 34.4 ms | 13% |
| pass 66 | 30 | 33.4 ms (the game's own limit) | 5% |

The push-buffer thread still works about 28 ms of each 33 ms there (estimated from CPU samples). The fight isn't the same from run
to run. Mine 1 held 33.4 ms with and without the fix, but without the crowd of Gillchics that was slow in pass 65.

**Verified.** Handheld: De Rol Le and Mine 1, no failed ICALLs, pictures look right. Windows (MSVC, RTX 3080): in Pioneer 2 only
animated things differ from the pass 65 build; D3D11 draws it correctly. Vulkan's in-between frames, drawn headless by a temporary test
edit: over 99% of draws matched, pictures right standing and walking. Not tested: Linux and Deck, the Vulkan validation
layer (not installed here), frame rates above 30 on the handheld, long sessions.

## Pass 67: the game as a library in an Android app: threads can be suspended again (2026-12-21)

A test app (`private/android-probe`, no window or sound) builds the game on the RG476H and loads it as `libgame.so`. In
De Rol Le it ran at about 20 fps, against 30 for the same code as a program.

**Cause.** Pass 50's spinner again: `sub_00342720` took about half of the guest core. `SuspendThread` stops a thread at once only
inside `sub_*` functions, which it looked up in `/proc/self/exe`. In an app that is Android's own launcher, so the list was empty
and the spinner, which makes no kernel calls, never stopped.

**Fix** (`sdk/src/platform/win32_compat.c`): read the symbol table of the file the code is linked into, found with
`dl_iterate_phdr`. An executable without a path there (glibc) still uses `/proc/self/exe`. The library must keep its symbol table.

**Result** in the app: average about 30 fps. Frames of 35 ms or more: De Rol Le 8-9%, Mine 1 6-8% (as a program: 4% in both).
The rest may be the thread-local guest registers, which a library reaches through a call; not confirmed.

**Verified** on the RG476H, from a clean install: the app unpacked, translated, compiled and linked the game from the disc image in one
run of 15 min 56 s, and its generated code is identical to the earlier one. Pioneer 2, De Rol Le and Mine 1 look right; no failed ICALLs.
The changed file compiles on Linux (GCC). Not tested: a full Linux or Deck build, sound, the handheld's controls, long sessions.
Some test captures are black 1024x1024 images: they show an off-screen surface, not the game's picture.

## Pass 68: a playable Android app (2026-12-21)

`android/` is the app and its build script (`build.py`, no Gradle; it lists the tools it needs). `Setup.java` runs
`build_game.py`, which translates and compiles the game on the device from `pso.iso` in the app's folder; `Game.java` is SDL's activity
with the resulting `libgame.so`. The APK (110 MB) has no game code. After an app update only linking is repeated (about 1 s).

**Changes to the window** (`frontend/window_sdl.cpp`, `frontend.cpp`): on Android an OpenGL ES 3.2 context, shaders to match, and the
picture uploaded as RGBA with red and blue swapped in the shader, as ES has no `GL_BGRA`. It is always full screen. The screens
load from the working folder, as `/proc/self/exe` is Android's launcher there.

**Verified** on the RG476H, muted, with a copy of the test save: launch screen, title, Pioneer 2, De Rol Le and Mine 1 on
screen, colours right, no failed ICALLs. Average about 30 fps; frames of 35 ms or more: Pioneer 2 under 1%, De Rol Le 9%, Mine 1 6%.
Touch and Android's keyboard work on the screens. Home and back, and sleep and wake, return to the running game. The whole setup from `pso.iso` took
15 min 46 s in the app, which then opened the launch screen. Windows builds; the
window's files pass GCC's syntax check for Linux.

**Not tested:** the handheld's own buttons (`adb` may not press them), sound, long sessions, Linux and Deck at run time.
**Known:** the game goes on running while the app is in the background.

## Pass 69: 60 fps interpolation keeps up on the handheld (2026-12-21)

With Frame rate 60 at 1280x960 the RG476H slowed down in Pioneer 2 and at times in Forest 1. At 30 it did not.

**Cause.** The game's thread waited for the GPU three times a frame, and the in-between frames made each wait longer. One wait was
the game's own copy of the back buffer (pass 13's image blit), done in guest memory in the middle of every frame.

**Fix** (`src/nv2a_vk_backend.c`, Vulkan only, so Linux and Android):
- The blit is done on the GPU, through a new optional `copy` callback in the SDK's `nv2a_backend.h`. The copy goes to guest memory only if
  something reads it there, or if the game stops making it. It now keeps the higher resolution. `RECOMP_GPUBE_LAZY_WB=0` brings the old way back.
- The two read-backs at the end of a frame share one submit.
- Shown times go in whole steps, so at 60 every other shown frame is the game's own finished picture, not a second drawing of it.
- Draws are recorded in place instead of being copied twice.

**Result** on the RG476H at 1280x960, frame rate 60, frames of 35 ms or more in windows of about 300 flips:

| | Before | After |
|---|---|---|
| Pioneer 2, average frame | 38.6 ms | 33.4-33.6 ms |
| Pioneer 2, slow frames | 60-70% | 6-13% |
| Forest 1, average frame | 34.6 ms | 33.5 ms |
| Forest 1, slow frames | not noted | 5-11% |

There is one GPU wait a frame instead of three. At 640x480 slow frames are 2-7% in Pioneer 2 and under 1% in Forest 1; at 30 fps, 0-5% and
1%. Forest 2 varied more: 0-37%.

**L1 opening the menu is the game's own doing.** Its pad code (`sub_00308D70`) sets the same flag, `0x800`, for Black (L1) and White (R1).

**Verified.** Handheld: Pioneer 2, Forest 1 and 2, Cave 2; no failed ICALLs. Windows (RTX 3080): Vulkan and D3D11 play to Forest 2. In
Cave 2 on Vulkan the old and new copy were switched from frame to frame: the footstep ripples, which use it, look the same. `window_sdl.cpp`
passes GCC's syntax check for Linux. Not tested: Linux and Deck builds and play, 90 or 120 fps, long sessions, motion smoothness by eye.

## Pass 70: the Android app plays properly (2026-12-21)

Step 2 of `android-app.md`.

- **The game stands still in the background.** SDL stopped the window and the sound, but the game ran on. A new optional hook in the SDK
  (`g_xbox_hold_hook`, `host_time.h`) holds the timer thread (vblank, timers, DPCs) and the APU's frame thread, and the game stops at its next wait
  for the vblank. From about 240% of a core to 0-1%. Only the app sets the hook (`host_posix.c`, `hold`).
- **A save in progress finishes first.** The hold waits for `game_saving()`, and so does `Game.java`'s `onStop`, up to 8 s, as Android may end the app
  once that returns.
- **Threads get their cores back.** Android moves a background app to cores 0-3 and forgets which ones its threads had chosen, so after one Home the guest threads
  were no longer on one core: slow frames in Pioneer 2 went from 7% to 38%. `onPause` keeps the choices and the return sets them again
  (`host_android.c`). Sleep takes the cores before `onPause`, so then the last known ones are used.
- **A lost OpenGL context** is made again, with the screens. **VSync** off survives a return.
- **Back** is Esc: it opens the settings in the game, goes back in the screens, and leaves the app from the launch screen.
- **Reopening.** After Quit or Back on the launch screen the app did not open again, as its process lived on. The process now ends with the activity.
- **Settings** hides Fullscreen, Window size, FPS counter and Save folder on Android, where they said "not on Linux yet".
- **L2 and R2 did nothing** on the handheld, in the game and in the Controls screen (found by the user, who first took it for L1). Its pad sends
  Android's L2 and R2 keys besides trigger axes; SDL makes the keys joystick buttons 15 and 16, which its controller layout leaves out. On
  Android a press of either now counts as a full trigger (`sdk/src/input/xinput_device.c`). The user confirmed it works.

**Verified** on the RG476H, muted, on copies of the test save, at 1280x960 and 60 fps:
- Home and sleep during the character load and in Pioneer 2, with the context kept and with it destroyed on purpose (test code, removed).
- Home as Quit Game wrote its first file: the other two were written, the app was then killed, and the character loaded again.
- 30 minutes of Pioneer 2 and Forest 1 in turn, with 7 Homes and 7 sleeps: one process, memory level at 820-890 MB, battery 31 to 35 C.
  Frames of 35 ms or more: Forest 1 1-6% from start to end. Pioneer 2 4-7% at the starting spot, but 57-68% looking across the shops, from the
  first time on, so it is the view and not heat. Pass 69's Pioneer 2 figures were only of the starting spot.
- Back, Quit and Exit game, each followed by opening the app again.

Windows builds and plays to Forest 2, no failed ICALLs. The SDK's `apu_*` and `kernel_events` tests pass on Linux, and `host_posix.c`,
`window_sdl.cpp` and `frontend.cpp` pass GCC's syntax check. **Not tested:** sound by ear after a return, a button held while leaving, Linux and Deck
at run time, Android newer than 13.

## Pass 71: the app's setup without a PC (2026-12-21)

The first half of step 3 of `android-app.md`, the part a player meets.

- **The disc image through the file picker.** Without one, the first screen asks for it with a button (`Setup.java`). The build tools can't read a
  picked file where it is, so it is copied to the app's folder (about 30 s for 1.9 GB) and deleted once unpacked. The player's own file stays.
- **The setup goes on with the screen off or the app away.** It is now a foreground service with a partial wake lock (`SetupService.java`) and a
  notification that shows the stage, then "Phorever is ready" with a tap to play. The setup screen keeps the screen on while it is shown.
- **An interrupted setup goes on where it stopped.** `build_game.py` writes each finished stage to `files/stages` and skips those on the next run;
  each compiled file is written under another name and renamed when whole, so a killed compile keeps the finished ones. A new translation
  deletes the old compiled files.

**Verified** on the RG476H with the built game, the unpacked disc and the generated code deleted, `pso.iso` in Downloads only: picked through the
picker; the screen off for 90 s while translating (the build went on, wake lock held); the app force-stopped during compiling with 8 files done,
then opened again: it went on from the compile with those 8 kept, linked, and showed the notification; tapping into the app started the game,
which reached the title on an empty save folder. A reinstall only links again (1 s). Finding functions was skipped by its own cache
(`sdk/tools/disasm/output`, in the app's tools folder, valid for the same disc), so this run says nothing new about the time. Notifications were
allowed when Android asked. **Not tested:** notifications refused, a disc image on an SD card, too little space, the wrong disc through the picker.

## Pass 72: the sound spinner at idle priority; what slows Pioneer 2 on the handheld (2026-12-21)

**The spinner took the guest core again.** Pass 50's spinner (`sub_00342720`, PSO's sound library) counts while the library's lock is
held. On the console the lock raises its holder above the spinner, so the spinner only gets the core when the holder waits: an idle
meter. Host threads ignore guest priorities, so on the one shared guest core it ran beside the holder. On the RG476H it took about 40%
of that core (99% of its thread's samples), and on the title screen's attract movie 40-50% of frames took 35 ms or more.

**Fix.** A new optional SDK hook, `g_xbox_worker_hook` (`kernel.h`), is called on each new guest worker with its first start context.
`host_posix.c` (Linux and Android) uses it to put the spinner's thread (start context `0x00342720`) at `SCHED_IDLE`: it runs only when
no other thread on that core wants to. Windows is unchanged.

**Result** on the RG476H, attract movie: frames of 35 ms or more from 40-50% to 0%, at every one of eight headings.

**Pioneer 2 is slow for another reason.** With the fix, at 1280x960 and frame rate 60 (the user's settings), frames of 35 ms or more
are 13% at the starting spot and 34-80% facing the other ways. Per game frame there: the GPU is busy 21-26 ms, the push-buffer thread
spends 12-13 ms drawing (and much of the rest polling: `sched_yield`, `clock_gettime`), the window thread about 45% of a core on the
in-between frames (`vk_render_interp`, `rec_analyze`, `memcpy`), and the game's D3D thread waits for the GPU in `sub_0039E4A0` for about
half of the guest core. At 640x480 and 60 the slow frames are 10-26%; at 1280x960 and 30, 4-9%.

**Earlier measurements were wrong.** On this handheld the `adb` shell and the app don't reliably see each other's files under
`Android/data`: a file one writes may be missing or stale for the other. So the test's `env.txt`, save copy and live pad file did not
reach the game. One run used the user's save folder (nothing in it was written), and the "Pioneer 2" runs of this pass until then were
the attract movie. The figures above are from runs with the files made by the app's own user (`run-as`) and the save copy, pad and cheat
files in its internal storage (`/data/user/0/org.phorever.app/files`). Pass 70's figures came from files the shell wrote too, so whether
those runs used the test save and reached Pioneer 2 is not certain.

**Verified:** the eight headings in Pioneer 2 and the attract movie with and without the fix; no failed ICALLs; Windows builds.
**Not tested:** sound by ear (the spinner is part of the sound library), Linux and Deck, combat.

## Pass 73: draws with nothing between them joined; Pioneer 2 steady on the handheld (2026-12-21)

**Cause.** Not mainly the GPU. PSO sends its meshes one strip at a time: about 3,300 draws a frame in Pioneer 2, and 71% of them have
no push-buffer method at all since the one before. Each cost the push-buffer thread, the recording for interpolation, the in-between
frame's replay and the Mali driver a full draw. On the RG476H (1280x960, frame rate 60) a frame took 33.6-42.3 ms of the 33.3 it has;
without in-between frames, or with a 1x1 scissor (no pixels to fill), it was back at or close to 33.3. That is why a lower resolution
didn't cure it.

**Fix.** `RECOMP_GPU_MERGE=1` (`nv2a_pb_exec.c`, off by default in the SDK, on for PSO in `main.c`): the executor holds a
fixed-function draw back, and appends the next one's triangles in order if no method came between them. Any other method, constant word
or way of drawing, and the end of the walk, hands the held draw over first (`ffp_flush`). Blended draws that don't write depth are never
joined: interpolation pairs an effect's pieces one by one. Off with `RECOMP_PB_WALK=dma`, whose GET would pass a held draw. All
renderers get it.

**Result**, RG476H, 1280x960, frame rate 60, eight headings in Pioneer 2:

| | before | after |
|---|---|---|
| draws a frame | 2,500-3,300 | 860-1,000 |
| frame (mean) | 33.6-42.3 ms | 33.3-33.5 ms |
| shown motion uneven (`RECOMP_INTERP_DIAG`) | 9-34% | 0-1% |
| an in-between frame's replay | 9.3-13.5 ms | 5.5-7.3 ms |
| frames of 35 ms or more | 62-85% | 8-27%, all but one under 45 |
| GPU busy per game frame | 23.5-26 ms | 19-23 ms |

On Windows, D3D11 draws Pioneer 2 in 2.3 ms a frame instead of 4.8.

**Measured and not worth keeping** (all within the run-to-run difference once the draws are joined): anisotropy 4x or off, no
clip-distance `discard`, clear/don't-care load and store for the in-between pass, narrower barriers. Back-face culling can't help: PSO
never turns it on. What is left is tight: at the heaviest heading the GPU needs about 22 ms for the game's frame and 8 for the
in-between one, of 33.3.

**Verified:** new SDK test `nv2a_ffp_merge` (same triangles in the same order, on and off; what must keep draws apart) and the eleven
other executor and walk tests (`nv2a_pb_segment` and `nv2a_pb_walk` needed an include path for `host_barrier.h`). Pictures with and
without: Pioneer 2 on D3D11, Pioneer 2, Forest 1 and Caves 1 on Vulkan in Windows; Forest 1 on D3D11 was seen from two different spots,
so looked at but not compared. Interpolation still matches everything with the camera moving. The handheld with the app installed as a
player gets it: Pioneer 2 and Forest 1 (33.4 ms), no failed ICALLs.
**Not tested:** Linux and Deck, combat, other players on screen, Episode II.

## Current main on the Steam Deck: Pioneer 2 on time (2026-12-21)

`main` at pass 73 (808631c), from a clean export with `patches/sdk-local.patch`, built on the Deck itself with `setup-linux.sh` (GCC 16.1.1;
733 s) in `~/phorever-test`. Run headless and muted on a copy of the test save. "Before" is the build installed on the Deck (2026-12-20).

Pioneer 2 at 1280x800, `RECOMP_FRAME_RATE=60`, the camera turning for 45 s from the starting spot (about 1,500 frames each, one run each):

| | Before | Pass 73 |
|---|---|---|
| frames of 35 ms or more | 4% | 0 |
| drawing per frame | 6.1-6.9 ms | 3.0-3.5 ms |
| GPU busy per frame | 2.5-2.8 ms | 1.1-1.2 ms |
| second-busiest thread, of a core | 48% | 33% |

At 640x480 and 30 fps, Pioneer 2 held 300 of 300 frames on time; Forest 1 the same but for a few on arrival. Title, Pioneer 2 and Forest 1
pictures look right, no failed ICALLs.

**Not comparable with the 13-17 fps profile above:** that was in the plaza centre with EPP `balance_performance`; these runs had EPP
`performance` and the charger connected. **Not tested:** the plaza centre, in-between frames (headless showed none: no `[INTERP]` lines), the
window, Game Mode, sound, combat. Scripts: `private/parity/deck_field.sh`, `deck_city.sh`.

**Played on the Deck** (user, 2026-12-21, the same build installed in `~/phorever`): Game Mode works well, after being asked to look at the
fullscreen launch screen (pass 60's fix), the buttons, sound, combat and the plaza centre. Not profiled there.

**Desktop Mode, open: A and B arrived as keyboard keys.** Started from Steam, the game's window was native Wayland (SDL2 is sdl2-compat over SDL3
on SteamOS), and Steam kept its desktop layout active, as it apparently can't see such a window's focus. The Steam launch option
`SDL_VIDEODRIVER=x11 %command%` fixed it (user). Built into the game in pass 74, below.

**No sound that evening was not the game's:** the Deck's speaker amplifier (`cs35l41`) failed to start after waking from sleep, which left only a
"Dummy Output"; the user was advised to restart.

## Pass 74: the Linux game picks X11 when Steam starts it (2026-12-21)

**Symptom.** On the Deck in Desktop Mode, started from Steam: B arrives as Esc and A as another key (the open item above).

**Cause.** The game's window was native Wayland, and Steam kept its desktop layout on, as it apparently can't see such a window's focus.

**Fix** (`frontend/window_sdl.cpp`): if Steam started the game (`SteamGameId` is set) and the player hasn't set `SDL_VIDEODRIVER`, SDL is asked for
`x11,wayland`. Started any other way, SDL chooses as before.

**Verified:** the same choice by `SDL_VIDEODRIVER=x11` in Steam's launch options fixed the buttons (user). A small program with the same lines in WSL
(SDL 2.30): X11 with `SteamGameId`, Wayland if there is no X server, and `SDL_VIDEODRIVER=wayland` is respected. **Tested on
the Deck** (user, confirmed 2026-12-22): it works.

The README now covers the native Linux version, Vulkan and the Android app.

## Pass 75: multiplayer rehearsal on one PC; four fixes (2026-12-22)

Two headless, muted clients on copies of the test save and a separate local newserv: `Nort` connected directly, `Claude` through the room-code
bridge. Driver: `private/parity/mp.py`, `mp_help.py`.

### Fixes

1. **Black screen for good after leaving online play** (`src/xonline_shim.c`). After a lost connection, START on "(No.100) Your Xbox console
   cannot connect to Xbox Live" never got back to the menu. Cause: PSO's Live shutdown (`0x29F280` > `0x29F6A0`) loops until the friends startup
   task returns `0x1500F2`, then, after `XOnlineFriendsEnumerateFinish`, until the enumeration returns `0x1500F0`. Our `XOnlineTaskContinue`
   returned neither. Now it does; our constant for "success" was really "results available" (`0x1500F1`) and is renamed.
   Verified: link cut in the lobby and in Forest 1: START returns to SELECT GAME MODE, and `Claude` logs back in without a restart and rejoins
   the same team. Quit Game from the team also returns to SELECT GAME MODE (not tried before the fix).
2. **The host's bridge crashed when a friend dropped** (`tools/p2p-bridge/p2p_bridge.cpp`), about 28 s later, cutting off everyone. Cause: heap
   corruption (`0xC0000374`): clearing a channel's last callback destroyed the `Pipe`, which cleared the same callback again. The pipe's reader
   thread now always holds the last reference. Verified with a friend's bridge killed with a session open, in two variants: the old build died in
   both, the new one survived and accepted the friend again.
3. **The friend's bridge didn't notice a lost host** until the game next connected. It now exits once the link has failed (29.8 s after the host
   was killed), so `join.bat` relinks by itself. The default tracker is now `wss://tracker.webtorrent.dev`, the only one that has linked.
4. **"Say:" stuck, with the controller off, after changing area while typing** (`src/host_win32.c`). Cause: `typing()` was only polled in some
   paths. Verified headless; the same fix for the keyboard as controller, in a window, wasn't run.

### What worked

Lobby, chat, a passworded team, the party's HUD; Forest 1 and the Dragon; an Episode II team, the Lab, Temple Alpha and Gol Dragon. Enemy HP and
kills matched on both clients where compared; an item one player picked up vanished for the other; Pioneer 2 and back. A ten-minute session through
the bridge had no drop. No crash of the game and no failed ICALL seen.

- In the Gol Dragon fight some frames were late (up to about 60 of 300 at 35-45 ms), with two clients and memory scans on one PC.
- Attacks didn't hit the Boomas in Forest 1's first room, probably because the test jumped past a locked door. Not explained; both characters
  damaged and killed enemies elsewhere.
- A mag can have a different colour on each client. By the GC decomp that is PSO's own behaviour.

**Not tested:** two real networks (how often a direct link fails), sound, feel, the window, more than two players, trading, quests, Linux/Android.

### Checklist for the real test

1. Host: use the rebuilt `private/p2p-deps/build/Release/p2p_bridge.exe` and the rebuilt game.
2. Friend: send the current `private/p2p-test/phorever-join-test.zip` (it and the kit folders have the new bridge). The friend builds
   the game from their own disc.
3. Both bridges on `wss://tracker.webtorrent.dev`; Tailscale off; a different gamertag for each player.
4. In the bridge logs, note the route: `host`, `srflx` (direct over the internet) or `relay`. If there is no link, keep both logs.
5. Team up; fight in Forest 1; pass an item; the Dragon; Pioneer 2 and back; chat, also right after a warp; about 30 minutes in one session.
6. Cut the friend's connection mid-game. Expected: error 100, START, SELECT GAME MODE. The old character can stay on the host's screen for about
   30 s; log in again after that.
7. Quit Game on both, then check that both saves load offline.

## Pass 76: the in-game menu can pause the game, offline (2026-12-23)

New setting "Pause in this menu" (`[Enhancements] PauseInMenu` in `pso.ini`, `RECOMP_MENU_PAUSE`), off by default and in neither preset. While
the settings or controls screen is up over the game, the game stands still and "GAME PAUSED" shows in the top-right corner.

- **How.** Pass 70's `g_xbox_hold_hook`, now also set on Windows (`host_win32.c`). The window asks each frame through `WindowGame.pause`, which
  returns whether the game really stands still; the label follows that. A save in progress finishes first.
- **Never online.** `pso_online()` (`xnet_shim.c`): any socket open. PSO opened none in the offline runs.
- **Android.** The player's pause and the background's are separate flags, so coming back to the app leaves a paused game paused.
- **Layout.** The extra row pushed Exit game off the screen; the help line was already cut off there. The buttons at the bottom of the settings are now side by side,
  and the rows 2dp lower each.

**Verified** on Windows, muted, with the real window kept hidden (test code, removed), `Nort` on a copy of the test save, 60+ fps interpolation: pausing in the
SEGA logo, title, attract movie, character load, Pioneer 2, the warp to Forest 1 and Forest 1. Each time the game's rate went 30 > 0 > 30, the picture stood still
and the position in Forest 1 was the same after. Closing the window while paused took 0.2 s. With the setting off, and online (a dummy server that
never answers), the game went on at 30 and no label showed. No failed ICALL or crash.
**Not tested:** sound by ear, a controller, pausing right after leaving online play, Linux and Android at run time.

## Two real networks: first multiplayer test (2026-12-23)

The host was the desktop (newserv, bridge, and `Claude` headless and muted on a copy of the test save, connected directly). The friend was the
user on a laptop on another network, built from `multiplayer` (`Valentine`, through the bridge), Tailscale disconnected there. No code changed.

- **Link.** Direct, `srflx` on both ends, no relay, 0.6 s after the offer reached the host. No drop until the test ended (about 14 minutes). One
  pair of networks only: it doesn't say how often a direct link fails.
- **Worked.** Login with separate accounts, both in one lobby, a passworded team, a Monomate passed on Pioneer 2 (4 > 3 and 4 > 5, gone from the
  floor), Forest 1 together, `Claude` dying, returning to Pioneer 2 and rejoining. The user: "Everything seems to be working well."
- **Idle.** `Claude`, untouched in the lobby, left by itself after 15 min 1 s: the client sent command `05`. Looks like PSO's own idle logoff;
  not traced in the code.
- **Open: a lost letter in chat.** "Monomate for you!", typed through `RECOMP_TYPE_LIVE`, showed as "Monomate for ou!" on the sender's own screen.
  The scripted typing or the game's keyboard input; not investigated.

No failed ICALL or crash on the desktop client; the laptop's log wasn't checked.
**Not tested:** the Dragon, the 30-minute session, cutting the link mid-game, checking the saves offline, enemy HP compared between the two clients.

## Pass 77: minimap and transporter rings under interpolation (2026-12-23)

Both in the matching code that `src/nv2a_d3d11_backend.c` and `src/nv2a_vk_backend.c` share.

**Minimap jumping while the camera moves.** The minimap is a 3D view of its own (its own scissor and projection, 2000 units from its camera), but
its draws were carried by the world camera's move. A 1.8 degree turn puts it some 60 units off. When a turn started, that was out of the
matching's reach, so the map lost its pair and swung with the camera for a frame; paired, it still shimmered.
*Fix:* `rec_mark_views` marks 3D draws whose scissor isn't the largest one (`own_view`). They are matched and blended without the camera's move, and
the scissor is part of the matching key.

**Transporter rings jumping back and forth.** The rings rise for 7 frames, each to where the next one started, then all start over. Rings were
matched with themselves by exact geometry, so at each restart they slid back down between two frames.
*Fix:* `rec_match_loops`: a blended draw thrown back against its own motion is matched with the look-alike that was heading for its place. If there is
none and another draw took its old self, it is new.

**Verified** headless, muted, on testsave copies at 60 fps, old and new builds:

| | Before | After |
|---|---|---|
| Rings that slid back down (Pioneer 2 pad, still camera; Forest 1, walking) | 32; 16 | 0; 0 |
| Minimap draws that lost their pair, 4 Forest 1 captures | 30 of 1,080 | 0 |
| Minimap's largest step between shown frames, player standing, camera turning (640 wide) | 1.6 px | 0 |

Also 0 and 0 in two more Forest 1 runs, at 16:9, and with Vulkan (on Windows; matching only, its pictures weren't looked at). Forest 1's layout is random, so
the before and after runs there weren't always the same one. The dump (`RECOMP_INTERP_DUMP`) now prints each draw's view, and headless
interpolation runs on Windows ask the Vulkan renderer for in-between frames too. Dumped pictures aren't always in time order by name.
**Not tested:** by eye in a window, Linux and Android at run time, split screen (the second player's view now counts as a view of its own).

## Pass 78: the sync folder (2026-12-23)

Settings > Sync folder replaces Save folder, on Windows and Linux. The game plays from its own save folder; whole snapshots go in the
sync folder (`frontend/savesync.cpp`; design in `plan.md`, "save export, import and sync"). Linux gets a small folder browser of
its own, which a pad can use in the Deck's Game Mode.

- **Launch** loads a newer snapshot, puts a changed save there, or asks which save to go on with. `--play` asks too, then starts.
- **Exit** writes a snapshot if the save changed. After a crash the next start does it.
- **SIGTERM** on Linux now closes as the window's button does: a save in progress is finished and synced. A second one ends the process at once.
- **Found while testing: a save beginning just after the close check.** PSO began a save about 0.1 s after the window decided to
  close, and the process then ended mid-save. With sync on, `sync_end` waits for that save. With it off, the short gap is still there.
- **RmlUi's keys and pad don't move into a part that scrolls**, so all the folder browser's buttons are inside it.

**Verified**
- 36 checks each on Windows and Linux (a test program, two and three simulated devices): new device, 15 sessions behind, both changed, two
  others diverged, truncated and damaged zips, a path outside the save, missing folder, an interrupted replace. A bad zip left the save untouched.
- The real game on Windows (muted, on a separate desktop, copies of the test save): first snapshot, `Nort` loaded, closed during a save;
  the snapshot's files matched the save's. An empty save folder loaded that save and wrote its own snapshot.
- A snapshot from Windows loaded on Linux with the same files, and one from Linux loaded on Windows.
- The screens on both, with keys. On Linux the real window with a stand-in for the game: SIGTERM mid-save waited, then wrote the snapshot.

**Not tested:** Syncthing or Dropbox themselves, the Steam Deck (nor whether Steam sends SIGTERM there), a controller on the new screens, Windows'
folder picker, the full game on Linux. The Android build wasn't compiled; sync is hidden and off there.

## Pass 79: exporting and importing the save (2026-12-23)

The launch screen has a new Saves screen: Export, Import, and the sync folder of pass 78 (which is no longer in the settings). A file is
the same snapshot as in the sync folder, so a save can go by hand to a device without sync and back, and the synced devices follow.

- **Import** checks the file, shows its device and time next to this device's, and warns if it is older or this device has play it lacks. It
  replaces the whole save; the old one goes to `backups`. With a sync folder, the imported save then goes there and the other devices take it.
- **Pickers:** Windows' own; on Linux the folder browser of pass 78; on Android the system's (`Game.java`, `host_android.c`), which copies
  through `export.zip` and `import.zip` in the app's folder.
- **Found while testing:** a save taken over from another device unchanged gave a false "has play that this one doesn't" when that device's next
  save was imported. A snapshot now names the one it was taken from (`Same`).

**Verified:** 25 new checks each on Windows and Linux (truncated, foreign and missing files, older and diverged saves, two synced devices plus one by
hand), and pass 78's 36 again. The Saves screen drawn on both; on Linux a copy of the test save exported and imported through the screens, same files. The
Windows game and the Android APK build.
On the RG476H (2026-12-23, separate save folder): one test save went Windows > Linux > Android > Windows by export and import with its 13 game files
unchanged, no false warnings, and its characters load in the game there. Refused: a truncated zip, a 1.9 GB file. Cancelling, and the older-save warning, work.
The device was called "localhost" (every Android's host name): now its model name.
**Not tested:** Windows' pickers, a real controller on these screens.

## Pass 80: a clean HUD font (2026-12-24)

*Cause:* the HUD, names and damage numbers use page 0 of `Texture<language>.xvm` (256x256, 16x16 cells, the same in all five
languages). Its 12 pixel letters have ragged edges and stray pixels, which a television blurred. Not a renderer fault.
*Fix:* `[Graphics] HudFont` = `original` (default) or `clean` (`RECOMP_HUD_FONT`; the Enhanced preset turns it on). `src/hud_font.c`
knows the page by its hash and both renderers upload a new sheet in its place, drawn at the internal resolution (1-8x) from
Roboto Mono Bold's outlines. The game draws each letter as a quad with [0,1] coordinates, so its code and the layout are unchanged.

Not changed: the menu and dialog font (`S18all04.fon`, already clean), and words drawn as pictures on other pages (the main menu's, "Meseta").

**Verified** headless, muted, on testsave copies, on Windows:
- A test program at 1, 3, 5 and 8x: the page is recognised; not when off, nor when altered.
- D3D11 at 4x: HUD, name, palette count, and a damage number in Forest 1. Vulkan: the HUD (640x480 pictures only).
- Both renderers: switched off and on while playing, HUD and in the menu, then 100 times quickly; the original page comes back as it was.
  This set `hud_font.c`'s switch directly, as headless runs don't call `read_pad`, which passes the setting on.

**Not tested:** the row in the settings screen, changing it or the resolution there while playing, a visible window, widescreen, split screen,
damage numbers with Vulkan, other languages in the game, Linux and Android (neither compiled).

## Pass 81: chat keeps every letter and symbol; a 30-minute session (2026-12-25)

### Fixes

1. **Letters lost in chat**, doubled ones most ("balon" for "balloon"). *Cause:* ours, not PSO's or the network's. The emulated USB keyboard
   (`sdk/src/usb/usb_keyboard.c`) held each key 45 ms, with 40 ms between two equal ones, while PSO reads the keyboard once a frame (33 ms or
   more): a key or gap that fell between two reads was never seen. *Fix:* the chat window's wrapper (`src/text_input.c`) reports the keys PSO
   has just read (`usb_keyboard_seen`), and a key now stays until PSO has read it. After 3 frames with no change it goes on anyway.
   *Correction (pass 82): under load this still lost about 6 keys in 900; fixed there.*
2. **Most symbols came out as others** (`"` as `*`, `&` as `'`, `:` as `+`). *Cause:* PSO has key tables for Japanese, US, French, German and
   Spanish keyboards, chosen by the byte at `0x634441` (0 to 4 in that order), and it stays 0, Japanese. *Fix:* outside Japanese it is set to 1,
   US, whose keys our keyboard sends whatever the player's own is. `\`, `|` and `~` still can't be typed: PSO's US keys have no code for them (pass 82 does).

**Verified** headless, muted, against a local newserv, comparing the lines it received with those typed, at about 60 ms a letter:
- The same 28 lines (741 letters): 6 exact before, all 28 after. 12 of 12 with the game slowed to about 22 fps.
- 7 lines of capitals, symbols and repeats: all exact with both fixes. 6 more inside a team: all exact.
- The on-screen keyboards: a team name (14 letters, the rest is dropped), a password and a Guild Card comment came out as typed; the comment
  was still there offline after quitting.

### A 30-minute session through the room-code bridge

`Nort` directly and `Claude` through the bridge, on one PC, in one team for 32 minutes (build of pass 80): Forest, Caves, Mines and Ruins 1 to 3,
the Dragon, and the De Rol Le and Vol Opt arenas, by warp cheat with raised levels.
- No dropped link, crash or failed ICALL.
- Enemy HP was compared after each area and agreed on both clients. The Dragon's differed only while a hit was crossing (within a sample or
  two), and it died on both at the same place.
- Once, back in Pioneer 2, the dead Dragon's leftover object read 3 HP on one client and 0 on the other. Harmless as far as seen; not looked into.
- Both quit with Quit Game; both saves then loaded offline at the right level (`Nort`'s EXP and Meseta compared too, `Claude`'s not).

**Not tested:** two real networks again, typing by hand in a window, languages other than English, De Rol Le and Vol Opt fought to the end,
Linux and Android (not compiled).

## Pass 82: the other languages (2026-12-25)

The US disc holds Japanese, English, German, French and Spanish. PSO takes the language from the console's settings (`XC_LANGUAGE`), where the
SDK always answered English. It now answers `RECOMP_LANGUAGE` (1 English, 2 Japanese, 3 German, 4 French, 5 Spanish; `kernel_xbox.c`), which the
new setting `[Game] Language` sets (Settings > Game > Language, English by default). PSO reads it as it starts, so a change in the game waits for
the next start. The settings screen's rows are a little closer together: with one more, its buttons ran off the bottom.

### Fixes

1. **Keys still lost in chat under load** (about 6 in 900 with four clients; pass 81 said none). *Cause:* `keys_seen` watched the keyboard
   driver's list (`0x58A6C0`), not the copy the chat window works from; the two probably differ in some frames (not traced). It also let a key
   go after 3 frames. *Fix:* it reads the chat window's own key bits (`0x6344D0`, Shift apart), and `usb_keyboard.c` goes on once those show
   what the report holds, or after 10 frames for a key PSO doesn't know.
2. **Accented letters were dropped** in chat and on the on-screen keyboards. *Cause:* only ASCII was let through, and our US keys have none.
   *Fix:* the letters and signs of Windows-1252 from 0xA1 up, and `\ | ~`, go straight into the chat text in their turn among the keys
   (`usb_keyboard_queue_char`, `sub_00267AC0`).
3. **`^`, `~` and other accents typed alone vanished** in German, French and Spanish. *Cause:* PSO's dead keys wait for a letter (chat window
   `+0x70`), but the host's keyboard has already combined them. *Fix:* set to 3, off, outside Japanese.
4. **Japanese: most symbols came out as others.** *Cause:* the game keeps its Japanese layout, which kana input needs, while we sent US
   positions. *Fix:* a table of the Japanese positions; `\ | _` go straight into the text.

**Verified** headless, muted, on testsave copies (`Nort`), against a local newserv, comparing the lines it received with those typed:
- 182 stress lines of 14 symbols on 4 and then 5 clients at once, no key lost. (The first 112 ran before a correction to which codes count as
  modifiers, which had doubled spaces; the last 70 after it.)
- 60 lines (1,474 characters) in the five languages at once: 59 exact. The other was `]` in Japanese, a wrong position in the table; corrected,
  then 3 of 3 lines with brackets exact.
- Kana from romaji with `\ | _` among them; team names with accents on the German, French and Spanish on-screen keyboards.
- By picture in all five: start menus, main menu, item pack, a conversation on Pioneer 2, Forest 1. The lobby's in the four new ones. No crash
  or failed ICALL.
- `text_input.c`, `hud_font.c`, `settings.c`, `usb_keyboard.c` and `kernel_xbox.c` pass gcc's syntax check on Linux.

- The setting: PSO started with each value in `pso.ini`, a wrong one ("german") and none, and its own language (`0x6344F8`) was right each time,
  English for the last two. On the settings screen, drawn unseen by a test program, the row steps with the keys and saves to `pso.ini`; the
  buttons and the help line fit at 1280 x 960.

**Known limits:** `œ` and others outside 0xA1-0xFF are dropped.

**Not tested:** the Language row over a running game, typing in a visible window, quests, shops, damage numbers and the clean HUD font in play in other languages (the font's page is
the same in all five), Japanese typing into the on-screen keyboard beyond ASCII, Linux and Android builds.

## Pass 83: rare freezes and crashes, a slow menu in split-screen; quests and floors played by script (2026-12-26)

### Fixes

1. **The game froze for good when the PC was too busy.** Seen in Ultimate Cave 3, in quests 5 (at the reward), 7 and 9, and in two runs that
   changed floors in a loop. *Cause:* the SDK gave up on a graphics software-method trap after 100 ms (`[GPU] trap not serviced in 100 ms;
   cleared`). If that trap was D3D's own wait for the GPU (trap value 5, sent by `sub_0039E640`), D3D waited for it without end (`0x39E760`).
   *Fix:* the SDK now waits up to 5 s, sleeping after the first 100 ms, and stops at once when the game ends (`xbox_Nv2aPgraphWaitAck`).
2. **Crash in DirectSound's deferred routine** (`sub_003B1D7C`, open since pass 20). Caught twice, both on the build without this fix, in
   quests 4 and 13, with the same addresses. *Cause:* DirectSound's voice lists have three users: game threads (which raise the IRQL), its
   deferred routine (`0x3B236E`) and its interrupt (`0x3B1E7F`). The console's one CPU never runs two at once; here they are on three host
   threads. The interrupt could append a voice (`0x3B3155`) while the routine took one off, and leave a wild pointer in the list.
   *Fix:* one real lock around all three (`sub_003B1AA0`, `sub_003B1AD3`, `sub_003B236E` and `sub_003B1E7F` in `recomp_manual.c`). The
   interrupt waits for it 2 ms at most, since its holder may be waiting for the interrupt's own thread.
   `TryAcquireSRWLockExclusive` is new in the SDK's Linux layer. **Needs a recompile** (`tools.recomp`): the four are now wrappers.
   `RECOMP_DISPATCH_GATE=1`, once thought the likely fix, isn't one: with it on, the routine still overlapped raised threads.
3. **Split-screen: opening the main menu on Pioneer 2 dropped the game to 10 fps** (two players; 5 with four). *Cause:* the D3D11 renderer kept
   512 textures. Two views and the menu need a few more, and throwing out the oldest then loses each one just before it is needed: about 250
   were decoded again every frame (60 ms). *Fix:* 2,048 (`MAX_TEX`). The Vulkan renderer already kept 1,024. `RECOMP_GPUBE_TEXSTATS=1` shows it.
4. **The MSVC build never finished** after Visual Studio's update of 2026-12-25 (toolset 14.52.37025). *Cause:* its optimiser hangs on
   `sub_003202CE`. *Fix:* `CMakeLists.txt` gives that one file `/d2SSAOptimizer-`. The Zig build players use isn't affected.

### Verified (headless, muted, on copies of the test saves)
- Trap: losing trap 5 on purpose froze the game at once, 2 of 2; the same build losing none, or only other traps, kept running. Under a
  deliberate overload, 5 of 6 old builds gave up on traps, none of 6 fixed ones did. No old build froze in that round.
- Sound: with the interrupt's append held open for 5 ms, the list changed under it in 2 of 2 runs without the lock, and DirectSound stopped
  retiring voices after about 75; in 2 of 2 with it the list never changed, and they went on past 150. That shows the race, not the
  crash itself: neither of those runs crashed.
- Three loops of changing floors for 40 minutes on the build with both fixes: 1,289 changes, no crash. Quest 13 finished on it, past the
  place of the old build's crash.
- Menu, frame rate shut / open / shut: two players 30.0 / 9.7 / 30.0 before, 30.0 / 30.0 / 30.0 after; four players 17.5 / 5.1 / 19.3 before,
  18.2 / 19.8 / 19.5 after (with other games running); one player 30 throughout.
- Windows, Linux and Android builds pass. The Linux one of passes 80-82 was run in WSL; the new Linux and Android ones weren't run.

### Played by script
- **Floors**, up to 5.5 minutes each, visiting doors, switches, boxes and wave triggers, and killing each enemy met: Episode I 3-10 and Episode II 1-11 on Normal, Episode I 1-10 and Episode II 1-11
  on Ultimate. No crash, no failed ICALL. Ultimate was unlocked by writing the flags, not by clearing Very Hard. By the code
  (`0x2BAAB0`), it opens on Very Hard's flag `0x37` or `0x57`.
- **Quests**, finished with the Guild's reward or done flag: 1, 2, 3, 5, 6, 10, 12, 13, 14, 18 and 22 (11 and 25 were done on 2026-12-16: 13 of 25).
  Partly played, script stuck before the end, no crash or failed ICALL on the fixed build: 4, 7, 8, 9, 15, 16, 17, 19, 20, 21, 23 and 24. Whether each can be finished is open;
  the script doesn't follow every request.
- **Two failures put down to the script, not the game.** Quest 19 crashed once in `0x2ED990`: a pointer in a scene list read `0x01720001`, its
  low half overwritten with 1, which is what the script writes as an enemy's HP. It wrote without checking that the enemy still existed; now it
  checks, and the rerun was clean. Quest 24 once logged thousands of `[ICALL] target 0x61775F6A is not code` on going from floor 8 to 9 and
  stopped drawing: probably the same (not proven), not seen in two reruns.
- **GAME DATA:** 145 changes in 40 minutes, no freeze.
- **Split-screen:** 2 and 4 players, Battle rule 1 (timer, score, respawns, ranking), Challenge Stage 1 to its end (its last door opened by
  hand). Quit Game with two
  players saves both characters (a new game loaded both with their changed Meseta). Two players hold 30 fps on Pioneer 2.
- **Open:** four players on Pioneer 2 run at about 19 fps here, measured with four other games running. What the Xbox does there isn't known.
- **Linux** (WSL): the Vulkan renderer on a software driver stalls in the offline menus, also in the build of 2026-12-20; `RECOMP_GPU=cpu`
  gets to Forest 1. Not looked into further.
- **Known fault:** the stand-alone ARM64 program no longer links (`android_cores_back`, `android_pick` and `android_picked` exist only in the
  app's `host_android.c`). The app isn't affected.

## Pass 84: rooms, co-op with friends from the menu (2026-12-26)

The room-code bridge is now part of the game (`rooms/`; how it works: "Notes: rooms" in `notes/plan.md`). `tools/p2p-bridge/`, the prototype, is gone.
New: Play with friends on the launch screen, Friends in the settings over the game (`frontend/ui/friends.*`), `[Online] Relay` in `pso.ini`.
Submodules libdatachannel 0.25.0 and Mbed TLS 3.6.8.

### Against the prototype
- Codes are made by the game, offers are encrypted (they crossed the tracker in the open), and two trackers are used at once.
- A friend who loses the host looks for the room again by itself; after two tries without a direct link the game says so.
- PSO no longer has to be told a server, and the host needn't have port 9500 free.

### Found while testing
1. **Linux: `rooms.cpp` didn't compile.** *Cause:* `close` in a class with a method of that name. *Fix:* `::close` (`rooms/net.h`).
2. **newserv logged everything players said.** *Fix:* its `CommandData` log level is WARNING. The first try missed the key, which is one
   level deeper, and stopped hosting altogether; a stale test program hid it, as `build/rooms` had become the game's own folder.

### Verified (public trackers, headless and muted, copies of the test save)
- Two games on one PC, `PSO_SERVER` pointing nowhere: `Nort` hosted, `Claude` joined by the code. Lobby, chat both ways, a team on Pioneer 2;
  each game had both players at the same places.
- `rooms_test`: first download, unpack and start; two friends and a wrong code; a friend leaving; the host leaving.
- A friend on Linux (WSL) with a Windows host. The same with its direct packets dropped: "can't be joined directly", after about 85 s.
- Every state of the screens by picture; the code typed by pad.
- Windows (MSVC), Linux and Android builds pass.
- The setup's own way: sources packed as `tools/package_setup.ps1` does (now with the submodules' submodules), compiled with Zig. That build
  downloaded newserv, hosted, and met the MSVC build in the lobby.
- Without a room `PSO_SERVER` works as before. When the host's game ended, newserv ended too; the friend's game kept running and noticed after 17 s.

### Not tested
Two real networks; a TURN relay; stopping halfway through the download; three or four whole games in one room; Linux and Android games
(only `rooms_test` ran on Linux, nothing on a device). Scripts: `private/parity/roomgame.py`, `roomserve.py`, `private/p2p-test/*.py`.

## Pass 85: the project is called PhoreverX (2026-12-26)

**Why.** Other recompilations of PSO exist (GameCube, Blue Burst); the X says this is the Xbox one. The project moved to a new repository,
`viridian-softworks/phoreverx`, as GitHub still served old commits that no branch had any more. Older passes in this file keep the old name.

**What.** The launch screen's title, all messages, the README, the programs (`PhoreverX.exe`, `PhoreverX Setup.exe`), the downloads
(`PhoreverX-Setup.zip`, `PhoreverX-Android.apk`) and the Android app's ID (`org.phoreverx.app`: a new app to Android, with none of the old one's
files).

**Kept, as something else depends on them:**
- `phorever.ini`, the manifest in a save's zip: older saves still open here, and new ones in older versions.
- The salt of the room codes (`rooms/rooms.cpp`): older and newer builds still meet.
- `/data/local/tmp/phorever/rc/` in `android/build.py`: where `termux.tar` was made.

New snapshots in the sync folder are named `PhoreverX-...zip`; `Phorever-...zip` is still read. A version from before the rename doesn't see
the new ones, so every device that syncs should be updated.

**Verified.**
- The sync code before and after the rename against each other, on a copy of the test save (`private/p2p-test/synccheck`): the new one takes the
  old one's snapshot from the sync folder; exports open both ways; the saves are the same byte for byte.
- The launch screen by picture. Two whole games in a room (Windows). The app's ID, label, signature and start function.
- Not tested: the renamed app on a device.

## Test: a room across two real networks (2026-12-27)

`Nort` hosted on the Windows PC at home (MSVC build, headless). The user joined by the code with v0.3.0's Android app on the Anbernic RG476H,
on another network. The link was direct (`route: srflx to srflx`, no relay), and both characters stood in the lobby, seen on the host's screen.
- The first request to join held no routes and never linked. The app's own second one did.
- A character left idle in the lobby was gone after 15 minutes (newserv only saw the client leave, so likely PSO's own limit). The room stayed
  open, and ONLINE GAME led back in. The room itself was open for over five hours before the friend came.
- Not tested: a team, a longer session, two friends from different networks, a mobile network known to be strict.

## Pass 86: the HUD at the screen's edges at widescreen (2026-12-28)

New setting "HUD at screen edges" (`[Display] HudEdges` in `pso.ini`, `RECOMP_HUD_EDGES`), off by default, in neither preset, a local
switch (only this screen's picture). When the aspect is wider than 4:3, the gameplay HUD keeps its 4:3 margin to the screen's edge
instead of sitting in the middle 4:3: the HP/TP box, the name and information line under it, the target window (bottom left) and the
party's status windows go left; the radar and the action palette go right. Menus, dialogue, shops, fades and FMVs stay in the middle.

- **Telling the HUD apart.** By object, not by position or texture. `TWindowCtrl` (`0x724914`) holds `players[12]` at `+0x48`; each
  `TWindowCtrlPlayer` has `main_menu +0x28`, `message_information +0x2C`, `simple_status +0x30` (a `TWindowStatus` on the Xbox),
  `action_palette +0x34` and `lock_on_window +0x38`; the party's status windows are at `+0x78`. Their virtual `render` (`0x278530`,
  `0x271420`, `0x274110`, `0x253370`, `0x26AC50`) and the radar's (`TRaderMapCore`, `0x2DFD90`) are hooked in `recomp_lookup_manual`, so
  no regeneration. While one of them draws, `s_ws_hud_side` is -1 or 1. The windows have no children in the object tree
  (`render_nodes`, `0x2ECC30`, needs no hook). Other windows of the same classes, in shops say, are not the player's and stay put.
- **Drawing.** Pass 30's wrappers squeeze 2D around the viewport's middle; with a side set, around that edge instead
  (`ws_squeeze_x`, used by `DrawVerticesUP` and the inline polygons). The radar's 3D view (`ws_set_3d_viewport_rect`) maps its rect the
  same way and moves the screen-space offset by `(edge - 320)(1 - 1/r)`, so the map stays in its box.
- **The field menu** is drawn around the status window and moves the information line beside it, so while a local player's menu is open
  (`TWindowMainMenu +0x4C` bit 0) the left side goes back to the middle with the menu (the palette and radar close there anyway).
- **Split screen** stays as it was (`0x53C5F8 > 1`). 4:3 is untouched: nothing is remapped at a ratio of 1.
- **Plumbing.** `guest_frame_set_hud_edges` / `guest_frame_get_hud_edges` beside the aspect; `host_win32.c` and `host_posix.c` set it
  at start and with each pad read, as the HUD font.

**Verified** on Windows (D3D11), headless, muted, on testsave copies, screenshots looked at:
- 16:9 and 21:9, on and off: Pioneer 2, the field menu in Pioneer 2 and Forest 1 (in the middle, whole, with the HP box in it), the Hunter's
  Guild clerk's dialogue and quest menus (the same on and off), Forest 1 with the radar, palette and HP/TP box, and a Booma targeted (its
  window goes left).
- The radar's map, markers and arrow, on and off at the same three Forest 1 spots: the same places in the box, the box moved.
- 4:3 on and off: the HUD in the same places. Two-player split screen at 16:9 (top and bottom halves), Pioneer 2, its menu and floor 1:
  the same on and off.
- The settings screen (`frontend_test --shot` with a temporary line to open it, removed): the row under Aspect ratio, everything fits.
- The Vulkan renderer on Windows (`RECOMP_GPU=vk`), 16:9 on, Forest 1 with a target: the same picture as D3D11.
- Linux (WSL, `~/pso-build`) builds without warnings in the changed files; run there at 16:9 on, llvmpipe managed about 1 fps and got only
  as far as character select (in the middle, as it should be). The changed files also compile for Android arm64 (NDK 27 clang, syntax
  only). No failed ICALL or crash in any run.

**Not tested:** online (party windows, chat log, which stays in the middle as it isn't one of these windows), Episode II by itself, the
Android app (no handheld connected), a visible window, switching the setting while playing, 16:10.

## Pass 87: object draw distance (2026-12-28)

New setting "Object draw distance" (`[Graphics] DrawDistance` in `pso.ini`, `RECOMP_DRAW_DISTANCE`): Original (default, as on the Xbox),
1.5x, 2x or 3x. In neither preset. A local switch: only this screen's picture changes. One setting covers enemies, boxes and the other field
objects.

- **How the game decides.** Not a global distance or a per-area table: each object's render calls a view test with a far depth of its own.
  The base tests are `sub_002D2D50` (the decomp's `TObjBase::update_object_view_visibility(far, radius)`) and `sub_00156A50`
  (`classify_actor_view_detail(near, far, radius)`, the detail-level version, used online and by the player model). They sit side by side
  in hundreds of vtables. The test drops an object behind the camera, deeper than `far` in camera space, or past the screen's left or right
  edge (pass 34). Far depths measured in Forest 1: mostly 400, some 300, 500 and 800, by class. Five classes have their own copies
  (`sub_001568F0`, `sub_001CAF60`, `sub_001D5290`, `sub_001DD530` with (far, radius); `sub_001CB360` with (near, far, radius)). Boxes and
  laser fences also fade out past a distance from the camera: `CameraDistanceFade::update_visibility` (`sub_001A3DD0`, the distance at
  fade +0x1C, 300 for boxes: box +0x360; the box's render is `sub_001D2400`). The projection has no far plane; the areas' fog stays.
- **Drawing only.** In the decomp the results gate drawing, some decorative particles, and a box's lock-on candidacy (`in_view`), which
  is range-checked again (lock range, the camera's 70 units), so a farther candidate changes nothing. AI and spawning don't read them.
  Enemy waves that appear on entering a room are spawned by the game, which this does not change.
- **Fix.** `src/recomp_manual.c` wraps the seven tests (`sub_X_gen`, regenerated) and multiplies the far depth the caller pushed; the
  near depth of the detail test (which model detail shows) stays. `sub_001A3DD0` scales the fade distance around the call. Wrappers, not
  `recomp_lookup_manual` hooks, because five overrides tail-call the base test directly. Not covered: four helper copies called directly
  (`sub_000A86C0`, `sub_000B7A10`, `sub_001737A0`, `sub_001D9780`; the first reads its depth from a shared constant).
- **Plumbing.** `guest_frame_set_draw_distance` / `guest_frame_get_draw_distance`; `host_win32.c` and `host_posix.c` set it at start and
  with each pad read, as the HUD edges. `RECOMP_DRAW_DISTANCE_LIVE=<file>` (tests): its first number overrides the setting, read every
  0.2 s, so pictures can be compared from one spot in one frame. The settings panel was full: it now starts at 2% instead of 4% and the
  section gaps are 6dp instead of 8dp, so the two-line help lines still fit.

**Verified** on Windows (D3D11), headless, muted, on testsave copies, pictures looked at:
- Same spot, same moment, Original then 3x (`private/parity/dd_sweep.py`: pairs of set objects 300-700 apart, ranked by picture difference):
  Cave 1, boxes about 500 away appear; Mine 1, boxes about 410 away go from faded to solid and boxes about 670 away appear; Forest 1, one
  more box at the far end of a long path. Forest 1's paths are short and winding, so the gain there is small. At 3x enemies are drawn to
  1200 in depth instead of 400, and boxes to 900 from the camera instead of 300.
- Frame times, a Mine 1 spot, alternating 1x and 3x for 25 s each, twice (`dd_perf.py`, `RECOMP_GPUBE_PROFILE=1`): 1430 to 1460 draws a
  frame (+2%), draw time 3.1 ms a frame either way, within noise.
- Whole floors played at 3x (`floor_run.py`): Forest 1 and Mine 1, every wave, door, switch and box visited, all enemies killed, none left
  (Mine 1: 43 Dubchiks and 14 Canadines). Forest 1 at Original met and killed the same enemies (2 Boomas, a Savage Wolf, 2 Rag Rappies)
  at the same 61 spots.
- The settings screen (`frontend_test --shot` with a temporary line to open it, removed): the row under Graphics, the help lines fit.
- The changed files compile for Android arm64 (NDK 27 clang, syntax only). No failed ICALL or crash in any run.

**Not tested:** the Android handheld (not connected, so its extra GPU cost is unmeasured: in Pioneer 2 its GPU is already the limit,
pass 72; Ragol fields draw fewer objects, and 1.5x is there for it), online (the detail test's far depth is scaled too), Episode II,
Linux, a visible window, the Vulkan renderer.

## Pass 88: more trackers for rooms, and `[Online] Trackers` (2026-12-29)

**Why.** Rooms find each other through two public WebTorrent trackers, hard-coded in `rooms/rooms.cpp`. Both are run by volunteers:
if they went down, or started limiting connections once the project is public, nobody could find a room.

**Change.**
- Two more built-in trackers, `wss://webtorrent.opentrackr.com/announce` and `wss://open.ftorrent.com`, from the live-probed list at
  torrenttrackerslist.com. Both sides still announce to all of them, so one in common is enough. Others on public lists
  (`tracker.files.fm:7073`, `tracker.btorrent.xyz` and three more) refused a WebSocket connection and were left out.
- `[Online] Trackers` in `pso.ini` (`frontend/settings.c`, `PSO_ROOM_TRACKERS`): `wss://` addresses separated by spaces, replacing the
  built-in list, for a group running its own tracker. Empty uses the built-in list. Not on the settings screen: friends must share a
  tracker, so a field there would let one player quietly break their rooms. Written to `pso.ini` with a comment, like `Relay`; the
  README says how to use it. The ini reader's 255-character line limit leaves room for about five addresses.

**Verified** (`rooms_test`, host and joiner on this PC, the host with newserv from `private/p2p-test`):
- Each new tracker alone, through `PSO_ROOM_TRACKERS`: opentrackr linked host and joiner in 23 s, ftorrent in 13 s; webtorrent.dev, for
  comparison, 13 s.
- No setting: all four built-in trackers connected, and the room linked in 13 s.
- The Windows Release build (`pso_recomp.exe`) builds with no warnings in the changed files.

**Not tested:** two real networks, Linux and Android builds (the change is portable C and C++).

## Pass 89: a frontend closer to PSO's menus (2026-12-29)

**Why.** The frontend's screens were bare lists on a gradient. The user asked for a look nearer PSO's own menus (no game assets or exact
values), keeping the orange accent.

**Change** (all in `frontend/ui`, no C++):
- Every screen's content sits in a window (`.win`): translucent navy, a thin pale-blue border, and a header strip holding the screen's
  title with an orange line under it. The help line is a separate small window at the bottom (`#helpbox`), hidden when empty.
- The lit button: a blue bar fading to the right and a blinking orange arrow at its left, in place of the orange border and slide.
  The arrow is `cursor.tga`, a white triangle drawn by `art/make_cursor.py` and tinted with `image-color`, since RmlUi has no
  `::before` and LatoLatin has no triangle glyphs. In a decorator list the first is drawn on top. The Settings value arrows use
  the same image (flipped for the left one). The boxes of Controls and the Friends keypad stay boxes, filled when lit.
- Background: a perspective grid under a horizon (`#grid`, `#plane`, `#horizon`), scrolling toward the viewer. It's a
  `repeating-linear-gradient` plane under `rotateX` and `perspective`; the animation only changes its transform, so its geometry is
  made once, and the frontend redraws every frame anyway. Hidden over the game (`body.ingame`).
- The launch and setup screens: the title centred as the PhoreverX wordmark with a green X (`#a6ef6a`, the logo's green from
  `art/make_art.py`), over a centred menu window. Setup's title was "PHANTASY STAR ONLINE"; that is now the subtitle, as on launch.

**Verified** with `private/p2p-test/uishot` (and a scratch setup-mode harness), DX11, 1280x960: launch, Settings (from the launch
screen and over the game), Controls, Friends (main, join, room), Saves, Gamertags (list, create) and Setup lay out inside the window
with nothing overlapping. The arrow's colour was checked with the blink slowed.

**Not tested:** the GL3 renderer (Linux, Android), which has the same transform and gradient support in RmlUi 6.3; other window sizes
and aspect ratios; the Saves browser and the setup's working, failed and done states.

## Pass 90: the Android app's icon, and its version (2026-12-29)

**Why.** The user saw no icon for the v0.4.0 app. The app never had one: `art/icon.svg` (from the art commit) was not used by
the manifest or `android/build.py`. The manifest also still said 0.3.0 (versionCode 2).

**Change.**
- `art/make_android_icon.py` draws `art/icon.svg` at 48, 72, 96, 144 and 192 px with headless Edge (no new Python package) into
  `android/res/mipmap-*/ic_launcher.png`, committed like `cursor.tga`. A legacy icon, not adaptive: launchers that force a shape may
  draw it smaller on a plain backing.
- `android/build.py` compiles `android/res` with `aapt2 compile` and links it; the manifest's `<application>` has
  `android:icon="@mipmap/ic_launcher"`. versionName 0.4.0, versionCode 3.

**Verified.** The APK builds (113 MB); `aapt2 dump badging` lists the five icons and version 0.4.0 (3). The PNGs are RGBA with
transparent corners, and look right.

**Not tested:** on a device (none connected).

## Pass 91: the SDK from our fork's branch, no patch step (2026-12-30)

**Why.** Before going public, the user chose to keep our SDK changes as commits in our fork rather than as
`patches/sdk-local.patch`, which every clone and the setup zip had to apply.

**Change.**
- `sdk/`: branch `phoreverx` in `viridian-softworks/xboxrecomp`, one commit (`1f2cf04`) on v0.19.0 (`e71693b`) holding exactly what the
  patch held (its diff matches the patch byte for byte), committed as the project's noreply identity. In the checkout, `origin` is the
  fork and `upstream` sp00nznet's.
- `.gitmodules` points `sdk` at the fork, branch `phoreverx`. `patches/sdk-local.patch` is gone, and so is the step applying it in
  `tools/package_setup.ps1`; mentions in `setup_game.py`, `setup-linux.sh`, the README, `AGENTS.md`, the recompile skill,
  `THIRD_PARTY_NOTICES.md` and the plan updated. `android/build.py` reads `sdk/` as it is, so needs nothing.

**Verified.** `git diff e71693b 1f2cf04` in `sdk/` is identical to the old patch, so the zip and APK get the same SDK as before.

**Not tested:** a fresh clone with `--recurse-submodules` (needs the branch pushed to the fork first), and a new setup zip.

## Test: v0.4.0 on Android and the Steam Deck (2026-12-30)

The user installed the v0.4.0 draft's files. Android (RG476H): working, by the user's report. Steam Deck: `setup-linux.sh` built the
game fresh from the disc image, and it works, by the user's report, the new menus included.

## Pass 92: the Windows icon on both programs (2026-12-30)

**Why.** The user asked for the app's icon on `pso_recomp.exe` and `PhoreverX Setup.exe`, which showed Windows' default.

**Change.**
- `art/make_windows_icon.py` draws `art/icon.svg` at 16 to 256 px with headless Edge and packs the PNGs into `art/icon.ico`
  (committed). `art/icon.png` is the same art at 1024 px, also asked for.
- `pso_icon(target)` in `frontend/CMakeLists.txt` writes a one-line `.rc` naming the `.ico` (absolute path) into the build folder and
  adds it to the target, on Windows only. Used for `pso_recomp` and `phoreverx_setup`.
- `cmake/zig-windows.cmake` wraps `zig rc` as CMake's resource compiler, so the Zig builds (the setup download, and the game it builds
  for players) get it too. MSVC uses its own `rc`.

**Verified.** The icon extracted from each built program, and looked at: `pso_recomp.exe` (MSVC, `build\`, which also brought it up to
pass 91) and `phoreverx_setup.exe` (Zig 0.16.0 from the setup's toolchain).

**Not tested:** the game built by Zig (only the setup was); Linux builds are unaffected (`WIN32` only).

## Pass 93: Exit game warning popup during an active session (2027-01-01)

**Why.** Exiting via the frontend's `Exit game` button could drop unsaved progress when pressed mid-session by muscle memory (pressing the same button twice confirmed exit). At the title screen and main menus, exiting should take a single press.

**Change.**
- `src/host.h`, `src/recomp_manual.c`: added `pso_in_session()`, updated each frame from `sub_002D9800` (`update_controllers`, no recompile needed). Set to 1 whenever any of the 12 `PLAYER_SLOTS` (`0x006322BC`) is non-zero; stays 1 while `AREA_LOADING` (`0x0072457C`) is non-zero or for 15 frames (~0.5 s at 30 fps) after the slots clear so area transitions and brief cutscenes do not flicker it off.
- `frontend/window.h`, `src/host_win32.c`, `src/host_posix.c`, `frontend/frontend.h`, `frontend/window_win32.cpp`, `frontend/window_sdl.cpp`: added optional `WindowGame.in_session` callback and forwarded it to `frontend_in_session()` in both window loops (Android inherits it via `host_posix.c`). Window close (`X` / `Alt+F4`) stays unguarded and still waits for `game_saving()`.
- `frontend/savesync.h`, `frontend/savesync.cpp`: added `save_last_saved()` and `save_last_saved_text()`, statting `UDATA` modification times without reading file contents. Prefers `PSO_CHARACTER_*` (case-insensitive) and falls back to the newest regular file under `UDATA` when no character file exists. Formats `No save on disk yet.`, `just now`, seconds, singular/plural minutes, hours (+ minutes), or `%Y-%m-%d %H:%M` after 24 h.
- `frontend/frontend.cpp`, `frontend/ui/settings.rml`, `frontend/ui/settings.rcss`: outside an active session, `Exit game` quits on the first press. Inside a session, it hides `#panel`/`#helpbox` and opens a centered `#exit_dialog` warning popup displaying the time since last save (refreshed every second), with `Back to the game` focused by default and `Exit without saving` below it. `Esc`/`B` dismisses the popup back to Settings (`#exit`), `Left`/`Right` are ignored while the popup is open, and `s_ui->focus` is cleared before applying deferred `settings_focus` after `context->Update()`.

**Verified** (Linux VM without the ISO, `private/`, or a full build):
- Standalone C++17 unit test compiling `frontend/savesync.cpp`, `frontend/gamertags.c`, and `frontend/ini.c` against isolated temp `RECOMP_SAVE_DIR`: all 11 assertions passed (missing/empty `UDATA`, fallback to non-character file, case-insensitive `PSO_CHARACTER_*` overriding newer `SaveMeta.xbx`, `just now`, seconds, 1/N minutes, 1 h, 1 h 15 m, 2 h 1 m, and 2-day date format); zero warnings in `savesync.cpp`.
- `gcc -std=c11 -fsyntax-only -Wall -Wextra` on `src/recomp_manual.c` (exit 0, zero warnings in new code; pre-existing implicit declarations for `TryAcquireSRWLockExclusive`/`YieldProcessor` in `sub_003B1E7F` come from the workspace `xboxrecomp` checkout being on upstream `main` `e71693b` rather than `phoreverx` `1f2cf04`).
- `g++ -std=c++17 -fsyntax-only -Wall -Wextra` on `frontend/frontend.cpp` and `frontend/window_sdl.cpp` against RmlUi (`ba95ffe8`) and SDL2 (`2.30.10`) headers fetched to scratch (exit 0, zero warnings in changed code).
- `src/host_posix.c` checked with `-fsyntax-only`: zero warnings/errors on `game.in_session = pso_in_session;` (only pre-existing `g_xbox_hold_hook` undeclared from the `xboxrecomp` branch mismatch).

**Not tested:** local Windows (`host_win32.c`, `window_win32.cpp`) and Linux/Android full builds, visual rendering of `#exit_dialog` across aspect ratios, and live gameplay transitions (Title/main menus single-click exit, Pioneer 2 / field / warp / online lobby & team popup behavior, and Quit Game resetting `pso_in_session()`).
