---
name: recomp-pipeline
description: >-
  Use this skill when running the xboxrecomp static recompilation pipeline,
  updating seed or manual function lists, applying GameCube decomp names,
  committing changes to the sdk/ fork, or building PhoreverX with
  MSVC or Zig.
---

# PhoreverX Recompile & Build Pipeline

## Prerequisites

- Repo root: `D:\DevStuff\phorever` (disc unpacked in `private\disc\` with `default.xbe` beside `dvd\`).
- Python 3.10+ with `capstone` in `.venv`.
- Visual Studio 2026 ("Desktop development with C++") or Zig 0.16.0 + Ninja (`cmake\zig-windows.cmake`).

## SDK Changes

`sdk/` is our fork (`origin`, `viridian-softworks/xboxrecomp`) on its `phoreverx` branch; `upstream` is sp00nznet's.
After changing anything inside `sdk/`, commit it there and push, then commit the new pointer here:

```powershell
git -C sdk switch phoreverx
git -C sdk -c user.name="Viridian Softworks" -c user.email="368622013+viridian-softworks@users.noreply.github.com" commit -am "..."
git -C sdk push origin phoreverx
git add sdk
```

## Full Recompile Pipeline

Run from `sdk\` in this exact order (Windows PowerShell):

```powershell
Push-Location sdk
$py = '..\.venv\Scripts\python.exe'
& $py -m tools.xbe_parser ..\private\disc\default.xbe --json ..\private\disc\default_analysis.json
& $py -m tools.disasm ..\private\disc\default.xbe --text-only --extra-sections D3D,D3DX,DSOUND,XONLINE,XNET,PSGSFD00,PSGSFD_I,PSGSFD_B,PSGSFD_P,XPP --seed-functions ..\config\seed_functions.json
& $py -m tools.func_id
& $py -m tools.abi_analysis
& $py -m tools.recomp ..\private\disc\default.xbe --all --split 250 --gen-dir ..\src\recomp\gen --exclude-manual ..\src\recomp_manual.c --manual-functions ..\config\manual_functions.json
Pop-Location
```

Important flags and constraints:
- `--json ..\private\disc\default_analysis.json` **must** match `<xbe stem>_analysis.json`, or `tools.disasm` will not find it.
- Always pass `--extra-sections ...`; without it, XDK functions become no-op stubs. `DOLBY` and `XON_RD` are intentionally excluded (not x86 code).
- Keep `--split 250`; `--split 1000` can run out of memory.
- `--exclude-manual` only accepts one file (`src\recomp_manual.c`), so overrides in other files (e.g., `src\xonline_shim.c`) must be listed in `config\manual_functions.json`.
- Newly discovered `[ICALL] Failed` targets go in `config\seed_functions.json` before re-running `tools.disasm`.
- Note: Full `tools.recomp` takes ~2–3 minutes (the full pipeline ~5–6 minutes). If output gets dropped in a constrained runner, run it in a normal terminal.

### Optional: Apply GameCube Decomp Names

Reference only (never copy source from `zeroz41/pso-decomp`). Run after `tools.abi_analysis` and before `tools.recomp`:

```powershell
.venv\Scripts\python.exe tools\name_map.py <path-to-pso-decomp>
Push-Location sdk
..\.venv\Scripts\python.exe tools\ghidra_naming\merge_names.py --names-json ..\gen\names.json --apply
Pop-Location
```

Re-running `tools.disasm` drops applied names. Named functions lose `sub_XXXXXXXX`, so search generated code by `0xXXXXXXXX`.

## Building

### Visual Studio (MSVC)

Always pass `-G` so CMake does not pick up a MinGW toolchain on `PATH`:

```powershell
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Release
```

Output: `build\Release\pso_recomp.exe`.

### Zig + Ninja (matches player setup)

Build only `pso_recomp` (three upstream SDK tests still fail on Zig's `d3dcompiler_47` naming):

```powershell
cmake -S . -B build-zig -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE=cmake\zig-windows.cmake
cmake --build build-zig --target pso_recomp
```

### Packaging Player Setup

Packs committed files at `HEAD` (with `AGENTS.md` and `.agents/` excluded via `.gitattributes`) plus verified build tools into `out\PhoreverX-Setup.zip`:

```powershell
.\tools\package_setup.ps1
```

## Validation

1. Confirm `src\recomp\gen\` contains `recomp_0000.c`..`recomp_NNNN.c`, `recomp_dispatch.c`, `recomp_funcs.h`, `recomp_types.h`, and `recomp_stubs_unresolved.c` (and `git status` shows none of them tracked).
2. Confirm `cmake --build` finishes with 0 errors.
3. Run a short headless, muted smoke test from the repo root (see the `parity-testing` skill) and check `xbox_kernel.log` for `[ICALL] Failed` or unexpected faults.
