# PhoreverX — Project Rules

PhoreverX is a static recompilation of **Phantasy Star Online Episode I & II (Xbox, US disc `4OED`, XDK build 4831, Title ID `0x4D53004A`, entry `0x00311FAE`)** to native 64-bit Windows using [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) (`sdk/` submodule: our fork `viridian-softworks/xboxrecomp`, branch `phoreverx`) and a Direct3D 11 renderer (`src/nv2a_d3d11_backend.c`).

Before investigating or fixing bugs, check `notes/plan.md` (roadmap, setup, cheats, architecture notes), `notes/recomp-report.md` (pass-by-pass fix history), and `notes/parity-checklist.md` (offline parity status). Log every fix in `notes/recomp-report.md` with its cause and verification.

## Workflow (overrides global edit rule)

- **Edit directly:** The global "I write my own code" directive does not apply to PhoreverX, which has been AI-driven from the beginning. Apply code, config, and documentation edits directly rather than only proposing them, and end with a detailed summary of what changed.
- **Stop at design decisions:** Pause and ask before architectural choices (e.g., XOnline/XNet shim design, user-facing frontend/save-format changes) or scope expansions.

## Legal & distribution rules

- **Never ship game code or content:** Never commit, package, or propose designs that distribute recompiled/generated code (`src/recomp/gen/`), prebuilt game binaries, disc assets, icons, or captured shaders (`shader_cache/`). Players always build from their own US ISO.
- **Keep game code separable from the runtime:** Future Android support relies on a PC builder producing a game pack from the user's ISO rather than shipping precompiled game code.
- **GameCube decomp is reference only:** `zeroz41/pso-decomp` (MIT, GC Ep I&II Plus USA v1.02) may be consulted for understanding logic and generating function names via `tools/name_map.py`, but never copy source code into this repo.
  - Vtable layouts generally match GC headers (find Xbox classes via name string → constructor → vtable), though MSVC places overloads in reverse order.
  - Do not assume struct offsets match GC (e.g., `TObjAction` HP/max HP sit 4 bytes later on Xbox: `0x330`/`0x2BC` vs `0x32C`/`0x2B8`)—verify every field.
  - The GC decomp does not cover D3D8, XNet/XOnline, or Xbox-only classes (`*Xb`).

## Test runs & save safety

- **Headless and muted by default:** On agent-initiated test runs, set `RECOMP_HEADLESS=1` and `RECOMP_MUTE=1` per command (never persistently) unless the user asks otherwise. `RECOMP_FB_WINDOW=0` does not work on Windows (the SDK checks variable existence only). Mute `xemu` when running it as well.
- **Isolate saves:** Builds read/write `%LOCALAPPDATA%\xboxrecomp` by default. For test runs, copy `UDATA` and `TDATA` to a temp folder (or use `private/parity/testsave`) and set `RECOMP_SAVE_DIR` to that absolute path.
- **Test characters:** `Nort` (disposable) and `Claude` (the project's AI test character) may be used freely. Treat any other character as potentially the user's real save and operate only on a copy.
- **Working directory:** Run `pso_recomp.exe` from the repo root so `private\disc` resolves as `D:`.

## Roadmap & engineering constraints

- **Offline 1:1 parity at 30 fps first:** Do not start or propose >30 fps / frame interpolation work until offline parity is solid or the user raises it. Never unlock flip pacing (`RECOMP_FLIP_PACING=1` is required; changing the flip interval changes game speed).
- **Online direction (`newserv`):** Keep `src/xonline_shim.c` able to grow into a spoofed signed-in state. Future online play will hook XNet's Winsock-style functions directly to Winsock rather than emulating the NIC (XNet's encrypted secure sockets only work with Insignia, not `newserv`).
- **Linux & Android portability:**
  - Keep `src/main.c` and game fixes restricted to Win32 APIs also provided by `sdk/src/platform/win32_compat.h`, and declare thread-local globals with `RECOMP_TLS`.
  - Keep OS-specific host code isolated (`src/host_win32.c`) and rendering behind the SDK's `Nv2aBackend` interface.
  - Keep PSO's guest threads pinned to one core (`RECOMP_GUEST_CPUS=0`) and use real locks in our fixes (ARM reorders memory accesses that x86 does not).
- **SDK changes:** Commit edits inside `sdk/` on its `phoreverx` branch (remote `origin` is our fork, `upstream` is sp00nznet's), push it, then commit the new `sdk` pointer here. Commit in `sdk/` as the project's noreply identity, not a personal address.
- **Seeds & manual overrides:** Newly observed `[ICALL] Failed` targets go in `config/seed_functions.json`. Functions replaced outside `src/recomp_manual.c` (such as in `src/xonline_shim.c`) must be listed in `config/manual_functions.json` so `tools.recomp` excludes them.
- **Named builds:** If GC decomp names were applied, generated functions lose `sub_XXXXXXXX`—search the code by hex address `0xXXXXXXXX` instead.

## Project skills

On-demand runbooks live under `.agents/skills/`:
- `recomp-pipeline`: Recompile pipeline, SDK patching, optional GC naming, and MSVC / Zig builds.
- `parity-testing`: Headless/muted testing, isolated saves, test cheats, and the `private/parity/` xemu harness.
