---
name: parity-testing
description: >-
  Use this skill when running PhoreverX headless/muted test runs, isolating save
  directories, using test cheats (RECOMP_INVINCIBLE, RECOMP_CHEAT_LIVE),
  checking runtime diagnostics, or running side-by-side xemu parity scripts in
  private/parity/.
---

# PhoreverX Testing & Parity Harness

## Mandatory Agent Guardrails

1. **Headless & muted by default:** Set `RECOMP_HEADLESS=1` and `RECOMP_MUTE=1` per command (never persistently) unless the user asks for a visible window or sound.
   - Do **not** use `RECOMP_FB_WINDOW=0` on Windows: the SDK only checks whether the variable exists.
   - `RECOMP_MUTE=1` silences only the audio output device; audio timing and `RECOMP_AUDIO_WAV` still work. Mute `xemu` too when running it.
2. **Isolate saves:** Never run automated tests against the user's live `%LOCALAPPDATA%\xboxrecomp` saves directly. Copy `UDATA` and `TDATA` to a temp folder (or use a copy of `private\parity\testsave`) and point `RECOMP_SAVE_DIR` at that **absolute path**.
3. **Test characters:** `Nort` (disposable) and `Claude` (the project's AI test character) may be used freely. Treat any other character as potentially the user's real save.
4. **Run from repo root:** `pso_recomp.exe` resolves `D:\dvd\...` relative to the working directory (`private\disc`).

## Headless & Muted Run (PowerShell)

```powershell
$tmpSave = Join-Path $env:TEMP "phorever-test-save"
# Copy UDATA/TDATA into $tmpSave first, or point at a disposable save copy
$env:RECOMP_HEADLESS = "1"
$env:RECOMP_MUTE = "1"
$env:RECOMP_SAVE_DIR = $tmpSave
.\build\Release\pso_recomp.exe
```

Useful runtime switches (all set per-command, not persistently):
- `--play`: Skip the RmlUi launch screen (relevant when running with a window).
- `RECOMP_GPU=cpu`: Fall back to the SDK's software rasterizer instead of D3D11.
- `RECOMP_GPUBE_SHADOW=1` (with `RECOMP_TEX_BILINEAR=1` and `RECOMP_GPUBE_MIPMAPS=0`): Render frames on both GPU and CPU and write diff images to `logs\compare\`.
- `RECOMP_GPUBE_PROFILE=1`: Log `[GPUBE-PROF]` every 100 flips (ms/flip in draw, texture, relayout, CPU sync, flip, present; specialized pixel-shader hits and compile count).
- `RECOMP_GUEST_CPUS=<n>`: Core the guest threads are pinned to (default 0). Give each copy its own when several run at once, or while the user is playing; on one core they slow each other down.
- `RECOMP_FRAME_RATE=60` (or `120`, `monitor`): Also drives interpolation in headless runs.
- `RECOMP_INTERP_DIAG=1`: Log `[INTERP]` every 120 subframes: draws matched, particles paired, speed of the shown motion (1.0 is right), replay time and how long the game waited for the lock.
- `RECOMP_INTERP_LIVE=<file>`: The file's first character switches interpolation while running: `0` off, `1` on, `2` record only.
- `RECOMP_DRAW_DISTANCE_LIVE=<file>`: The file's first number overrides the object draw distance while running (`1` Original, `3` three times), read every 0.2 s; `private\parity\dd_sweep.py` and `dd_perf.py` compare pictures and frame times from one spot with it.
- `RECOMP_INTERP_DUMP=<file>`: While the file exists, append each frame's draws and their matches to `<file>.txt`; if it isn't empty, also write each subframe as a BMP (slow).
- `RECOMP_GPUBE_SPEC_PS=0`: Use the generic combiner uber-shaders instead of per-setup specialized pixel shaders (A/B rendering checks).
- `RECOMP_GPUBE_HLSL_DUMP=1`: Write each shader's HLSL beside its `shader_cache\` entry (`<name>.hlsl`, `<name>.txt` with entry/target/flags; fixed shaders as `src_<entry>`), e.g. to compile them with vkd3d (Wine's compiler, pass 42).
- `RECOMP_GPUBE_NO_CLIPDIST=1`: Use the fallback for compilers without `SV_ClipDistance` (clip distances as `TEXCOORD8`, clipped in the pixel shaders), as under Proton.
- `RECOMP_SHARED_PRESENT=0`: Disable the zero-copy shared-texture present and use the CPU readback/upload path (windowed runs only).
- Settings > Display > FPS counter (`[Display] ShowFPS=1` in `pso.ini`): Onscreen FPS HUD in windowed runs.
- `RECOMP_STUB_LOG=1`: Log first hits on unresolved stub targets.
- `RECOMP_CRI_TRACE=1`: Log CRI audio lock waits/holds >5 ms and ADXT tick gaps >50 ms.
- `RECOMP_FB_DUMP_FLIPS`: Dump flipped frames (avoid `RECOMP_FB_DUMP` during performance measurements—it adds a 10 s hitch).

## Test Cheats (Off by Default)

- `RECOMP_INVINCIBLE=1`: Player takes knockback/hits without losing HP (covers all local controllers).
- `RECOMP_CHEAT_LIVE=<path-to-cheat.txt>`: Appending a line to the file executes it immediately in-area (not in menus):
  - `warp <floor>`: Warp to floor (`0` = Pioneer 2 / Lab; Ep I `1..14` Forest–Dark Falz, `16..17` Battle; Ep II `1..17` VR Temple–Control Tower; full table in `notes\plan.md`).
  - `exp <amount>`: Add EXP (ignored on Pioneer 2).
  - `item <hex>`: Add item bytes (e.g., `item 00 06 00` Handgun, `item 03 02 09 00` Foie Lv.10 disk).
  - `meseta <amount>`: Set carried Meseta.
  - `techs`: Learn all techniques the class can use at max level.

Example:

```powershell
$env:RECOMP_CHEAT_LIVE = "$PWD\cheat.txt"
# While in an area:
Add-Content cheat.txt "warp 11"
```

- `RECOMP_PAD_LIVE` lines also take `l<degrees>@<percent>` / `r<degrees>@<percent>`: a stick at any angle (clockwise from up) and throw, e.g. `l15@40:900` (with `Session.press`, since `keys()` reads `@` as the hold time).
- `RECOMP_LANGUAGE=N`: PSO's language, 1 English (default), 2 Japanese, 3 German, 4 French, 5 Spanish.
- `RECOMP_TYPE_LIVE=<path-to-type.txt>` (headless): Text appended to the file is typed as if on the window's keyboard (chat and on-screen keyboards, pass 36). `{enter} {esc} {bs} {left} {right}` name keys; line breaks are ignored. In chat, `{enter}` first opens the chat bar.

## Headless Scripted Verification (`private/parity/sweep_lib.py`)

For fast PhoreverX-only scripted checks (no `xemu` needed), use `private\parity\sweep_lib.py` via `private\parity\venv\Scripts\python.exe`:

- `Session(name, save_dir=..., extra_env=..., work_dir=...)` launches `pso_recomp.exe` from repo root with `RECOMP_HEADLESS=1`, `RECOMP_MUTE=1`, an isolated copy of `private\parity\testsave`, `RECOMP_PAD_LIVE`, `RECOMP_CHEAT_LIVE`, and on-demand frame dumps (`RECOMP_FB_DUMP_FLIPS`).
- Helpers: `wait_boot_to_title()`, `keys("a:1.0 down*2:0.5 a:2.0")`, `cheat("warp 14")`, `shot("tag.png")`, `pos()` / `set_pos(x, y, z)`, `floor()`, `loading()`, `difficulty()`, `rd()` / `wr()`, and `check_errors()`.
- **Visual verification is required:** Always inspect captured PNGs directly to confirm menus, geometry, HUD, and transitions rendered properly—never claim a pass from clean logs alone.
- See [references/pso-test-reference.md](references/pso-test-reference.md) for verified Xbox US (`4OED`) addresses, `TObjPlayer` offsets, Ep I / Lab / Ep II Pioneer 2 coordinates, Xbox menu quirks, and benign log filters.

## Native Linux in WSL (`private/parity/linux_*`)

`sweep_lib.py` is Windows-only. For the Linux build (`~/pso-build/pso_recomp`, run inside WSL via `wsl -d Ubuntu-22.04`, scripts through `tr -d '\r'` first): `linux_field.sh <out> [floor]` (title -> Pioneer 2 -> warp, BMP frames), `linux_online.sh <out> <server>` (to the newserv lobby; from WSL, Windows' newserv is at the host's WSL address from `ip route`), `linux_stacks.py <out> "<keys>"` (thread pcs and stack scan without gdb; `SAMPLES=n`). Run from `~/phorever-test` (disc on ext4; `/mnt/d` is several times slower to boot). WSL has only llvmpipe: frame rates there are not measures; `RECOMP_GPU=cpu` is the fallback where llvmpipe stalls (after ONLINE GAME, pass 49).

## Side-by-Side Parity Harness (`private/parity/`)

See `private\parity\README.md` for full usage. Key helpers:
- Start both emulators/builds: `python -c "import xemu,phor; xemu.start(); phor.start()"` (remember to mute xemu; keep display awake with `python keep.py <xemu pid>`).
- `both.py [x|p] button[*times][@hold ms]:wait[-] ...`: Sends matching inputs to both (or one) and writes side-by-side `s.png` (`xemu` left, PhoreverX right).
- `cmpmem.py`: Compares player object and character record memory at the same spot.
- `sync.py`: Checkpoints (`end_talk(g)`, `pos(g)`, `sync.jump(g,x,y,z)` with `xemu.start("-s")`).
- `tour.py <tag> <floor>...` / `boss.py <tag> <secs> <floor>...`: Warps PhoreverX across floors/bosses with screenshot and log checks (`RECOMP_CHEAT_LIVE`, `RECOMP_INVINCIBLE=1`, isolated `RECOMP_SAVE_DIR`).
- `mkchar.py <slot> <class>` / `topup.py <slot>`: Create or level up test characters in `private\parity\testsave` (leave the first GAME DATA slot untouched).
- `stacks.py`: Prints every thread's symbolized stack trace for diagnosing freezes.

## Validation

- Confirm scripted runs actually reached the target scene (early button presses before the title screen are dropped; `map_city` appears ~20 times during boot's file scan alone, so check for post-scan loads or frame counts).
- Check `xbox_kernel.log` for zero `[ICALL] Failed` lines, crashes, or hangs (e.g., VBlank thread stuck in `sub_00344500`).
- Record verified results in `notes\parity-checklist.md` and fixes/findings in `notes\recomp-report.md`.
