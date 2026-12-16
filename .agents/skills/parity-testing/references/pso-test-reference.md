# PSO Xbox (US 4OED) Scripted Test Reference

Verified runtime addresses, struct offsets, hub coordinates, menu quirks, and `testsave` layout for headless scripted tests using `private/parity/sweep_lib.py`.

## Global Addresses (Xbox US `4OED`)

| Address | Type | Meaning |
| --- | --- | --- |
| `0x6322BC` | `u32` ptr | Active `TObjPlayer` pointer (`0` outside gameplay) |
| `0x638344` | `u32` | Current floor ID (`0` = Pioneer 2 / Lab; Ep I `1..14` Forest–Dark Falz; Ep II `1..17` VR Temple–Control Tower) |
| `0x72457C` | `u32` | Area loading flag (non-zero while loading/warping) |
| `0x724628` | `u32` | Current difficulty (`0` = Normal, `1` = Hard, `2` = Very Hard, `3` = Ultimate) |

## `TObjPlayer` Offsets (Xbox US `4OED`)

Do not assume GameCube offsets match—these are Xbox-verified:

| Offset | Type | Meaning |
| --- | --- | --- |
| `+0x30` | `u32` | Flags (bit `0x02000000` set while talking to NPCs) |
| `+0x38` | `float[3]` | World position `(x, y, z)` |
| `+0x2B4` | `u32` ptr | Stats struct (`+0x20` = carried Meseta `u32`) |
| `+0x2BC` | `u16` | Max HP |
| `+0x2BE` | `u16` | Max TP |
| `+0x330` | `u16` | Current HP |
| `+0x332` | `u16` | Current TP |
| `+0x4F8` | `float` | Photon Blast gauge (`0.0f`–`100.0f`) |
| `+0x4FC` | `u32` | PB ready flags (`\| 2` when ready) |
| `+0x548` | struct | R-palette slots at `+0x548 + {4, 8, 12}` (action type `5` = Photon Blast) |

## Hub Coordinates

### Episode I Pioneer 2 (`floor 0`)
- Standard spawn / central plaza: around `(0, 0, 0)`.
- Area Transporter (Forest/Caves/Mines/Ruins): south of plaza; Hunter's Guild, Bank (Check Room), Medical Center, Tekker, and Shops (Arms/Guards/Tools) sit around the shopping ring.

### Episode II — The Lab (`floor 0`)
- Upper deck (post-Natasha briefing): `(-9998, 30, -197.5)` (Natasha Milarose at center podium; first-time briefing takes ~53 `A` presses).
- East VR Simulator Transporter (unlocked): `(-9760, -7, 0)` → VR Temple Alpha (`floor 1`).
- West Gal Da Val Transporter: `(-10240, -7, 0)` (locked behind Lab guard until VR Temple + VR Spaceship are cleared).
- South blue City Teleporter (Lab → Ep II Pioneer 2): `(-10000, 0, 120)` + `ldown` + `a` → arrives at Ep II Pioneer 2 `(125, 0, 40)`.

### Episode II — Pioneer 2 Shopping Deck (`floor 0`)
- Arrival from Lab: `(125, 0, 40)`.
- Return teleporter (Ep II Pioneer 2 → Lab): `(165, 0, 40)` + `ldown` + `a` → arrives at Lab `(-10002, 0, 67)`.
- West Shopping Deck: `x ≈ -110..-260, z ≈ -100..-240`; Arms Shop counter at `(-154, 0, -117)`.
- Avoid teleporting to `z <= -290` north of the Medical doorway (out of bounds; snaps back to `(125, 0, 40)`).

## Xbox Menu Quirks & `testsave` Layout

- **GAME DATA creation:** `Is this GAMERTAG okay?` defaults to `NO` (`up` + `a` for `YES`), then goes straight to `SELECT GAME MODE`. Delete is `down*2 + a -> up + a`.
- **`SELECT CHARACTER` menu (6 items):** `Confirm`, `Dressing Room`, `Cancel`, `Recreate`, `Voice Masking`, `Move character` (no separate Rename/Delete outside `Recreate`).
- **Mode `OPTIONS`:** `BGM TEST`, `Sound Balance`, `Ship communication mode`, `Purchase Hunter's License`, `End` (Language and Sound Output come from the Xbox Dashboard EEPROM; Snapshot is absent on Xbox).
- **`private/parity/testsave`:** Leave GAME DATA 1 untouched as a baseline; GAME DATA 2–4 hold disposable multi-class test characters (including Lv200 `FOnewearl` in GAME DATA 4 slot 3). Always operate on a copied save directory.

## Stage 1 & Stage 2 Verified Globals, Coords & Quest Notes (`4OED`)

- **Key runtime globals:**
  - `0x631B40` — Area-unlock bitmask (`0xA5` enables `FOREST 1 / CAVE 1 / MINE 1 / RUINS 1` on the Ragol Transporter).
  - `0x725408` — Episode flag (`0 = Ep I`, `1 = Ep II`; controls `AdEnding.rel` 3D credits vs `ending_normal.sfd` in `sub_001E88C0`).
  - `0x724628` — Difficulty (`0 = Normal`, `1 = Hard`, `2 = Very Hard`, `3 = Ultimate`).
- **Pioneer 2 coords & menu defaults:**
  - Ragol Transporter (`TObjCityMainWarp`): `(360, 1, 26)`.
  - Hunter's Guild clerk: `(197.4, 0, 340.5)` (`talk_at` works directly; quest turn-in unloads to normal Pioneer 2 ~1s *after* dialogue closes, so sleep `>= 6.0s` then wait for `loading() == 0 and floor() == 0 and player() != 0`).
  - Check Room Bank (`-236.0, 0.0, -25.4`): `Deposit -> Item` YES/NO confirmation defaults to `YES`.
  - Main Menu `Quit Game` YES/NO confirmation defaults to `NO`.
- **Quest scripting pitfalls:**
  - Word-bubble cutscenes keep `s.talking() == False` while locking player movement; detect reliably by probing two opposite stick inputs (`ldown@120:0.16` and `lup@120:0.16`) and checking both displacement `< 0.35` (avoids false positives on one-sided walls).
  - In Ruins enemy-clear loops, skip invincible `TObjEneRe4Bit` and dormant `TObjEneBalClawClaw` (`flags == 0x20800000`).
  - Avoid hardcoded exact end-Meseta assertions across combat runs where crate/enemy Meseta drops accumulate (`m0 + reward` instead of fixed initial balance).

## Known Benign Log Noise

- `cli` at `0x00401B19` and `sti` at `0x00401B2A` in `stderr` are expected and benign.
- Anything matching `[ICALL] Failed`, `[CRASH]`, `not code`, `UNIMPL`, `NWFSX_ShutdownThrd`, or `HalReturnToFirmware` is a real failure.
