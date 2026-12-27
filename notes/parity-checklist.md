# Offline parity checklist

Goal 1 of the plan: everything the Xbox version does offline works the same here. Drafted 2026-12-13 from this
disc: names come from its text file, quest files and executable. Nothing here was played for this draft.

- `[ ]` not tested
- `[~]` works in our build, but not compared with xemu
- `[x]` works and matches xemu
- `Ran <date>` after an item: a scripted run got through it with a clean log. That isn't parity: nobody compared it
- `Xbox: same` or `Xbox: <difference>` after an item: compared with a real Xbox, which overrides xemu

An item works if it runs without a crash or freeze and adds no `[ICALL] Failed` line to the log. Compare with xemu
at the same spot for picture, sound and speed. Put bugs in `recomp-report.md` and the date beside the item.

**Status (2026-12-18):** the user considers offline parity met for now and moved on to multiplayer: nothing has
stood out in their own play. Caveat: most items were checked only by Claude's scripted runs, not played or compared
by a person. The open items below stay open; reopen parity if play turns up a regression.

## MVP (2026-12-14)
A first stop before full parity: one player, Normal to Very Hard, a new character through Episodes I and II to both endings,
saves that hold, no crashes, picture and sound as in xemu (the real Xbox where xemu can't settle it).

Known bugs (details in `recomp-report.md`):
- [ ] Freeze, then quit to the dashboard, on changing GAME DATA (CRI's file worker stuck on a read). Seen once; not reproduced in 12 consecutive GAME DATA switches (2026-12-15, pass 25) or in 145 more (2026-12-26)
- [~] Crash in DirectSound's deferred routine (`sub_003B1D7C`): seen three times, fixed 2026-12-26 with a real lock (pass 83)
- [~] Freeze for good when the PC is too busy (a dropped graphics trap): fixed 2026-12-26 (pass 83)
- [ ] Brief music hitches in the Forest. Again in a play-through on 2026-12-14: sporadic, maybe more often between rooms, no
      clear pattern. Likely fixed 2026-12-15 (pass 24); to confirm by ear

From the sections below:
- 1: opening movies; new, second and deleted GAME DATA
- 2: all 12 classes; Quit Game saves everything; closing without Quit Game
- 3: all of it, The Lab included
- 4 and 5: every floor played through, not only the arrival room; every boss beaten, every form; both endings
- 6: Normal to Very Hard unlock as on the Xbox
- 7: three quests (1 Magnitude of Metal, one from the middle, 25 From the Depths). Quests run in the game's own interpreter,
  so if these work the rest probably do
- 8: all of it
- 10: all of it

Not in the MVP: split-screen (section 9), Ultimate, the other 22 quests, languages other than English, Options other than
Sound, and the "To settle" items.

## Who covers what (2026-12-14)
The game logic is Sega's own code, so the likely faults are functions the recompiler missed and our graphics, sound and input.
Those need each piece of code to run, not every combination to be played.

- **AI, scripted runs** (area warp, invincibility): crashes, freezes, `[ICALL] Failed` lines, obvious picture faults. All 12
  classes, languages and options, shops, bank and saving, techniques, every area and boss, the simpler quests
- **Project owner, normal play:** one character through Episode I, then II. Feel, sound and timing; the real Xbox when
  something looks off
- **Alpha testers, later:** Ultimate, the long quests, Challenge, 3-4 player split-screen, other graphics cards. Ask for their logs

Order: sections 1-3 with Forest (the plan's Forest run), then the rest of Episode I, Episode II, and the other modes.

## Real Xbox: compare these first
xemu can't settle these, or nothing has been compared yet. For pictures, use the same class, spot and camera angle
on both, and note the Xbox's video mode (480i or 480p, widescreen or not).

| Check                         | What to look for                                        | PhoreverX so far       | Real Xbox |
|-------------------------------|---------------------------------------------------------|-----------------------|-----------|
| Combat in Forest 1            | enemy behavior, hit timing, damage numbers, drops       | feels right; damage the same | damage: below |
| Lens flare in Forest 1        | circles and rays when the camera faces the sun          | present; as bright as xemu | present |
| Monest's legs in front of its sac | do the edges of the holes show the sac or the ground? | the ground | the ground (2026-12-14), so it's the game's own bug |
| Sound                         | missing or cut-off effects, music loops, volume balance | sounds right, but a couple of brief hitches in the Forest | |
| Speed in the Pioneer 2 city   | film the same walk: does the Xbox drop below 30 fps?    | steady 30 fps         | steady 30 fps (2026-12-14) |
| Character shadow on Pioneer 2 | shape, darkness, edges                                  | not compared up close |           |
| Water in Forest 1             | ripples, reflection, see-through                        | matches xemu          | matches   |
| Thin lines                    | width and brightness                                    | matches xemu          | matches   |
| Forest 1 map on arrival       | a grey floor shape, or only red doors and the arrow?    | depends on the layout | grey shape on arrival and in room 3 (one layout) |

Lens flare brightness depends strongly on the angle: opacity is 0.7 x ((c - 0.6) x 3)^4, where c is the cosine of the angle
between the camera and the sun (`0x000D8930`). 34 degrees off gives 0.16, 27 degrees 0.41. Measured in Forest 1, PhoreverX and
xemu both fit it (2026-12-14). Compare only with the sun at the same height on the screen.

City speed on the Xbox: a 23 s run across Pioneer 2, filmed at 59.8 fps. The picture changed on every second video frame,
with no dropped frame found. About 8% couldn't be judged, mostly the start, where nothing moves.

### Damage on the Xbox (2026-12-14)
To compare, make a new HUmar with section ID SKYLY and keep the starting equipment (Saber, Frame and Mag equipped).

- Level 1, HP 40, TP 29, 300 Meseta, 4 Monomate, 4 Monofluid
- With equipment (and without): ATP 100 (45), DFP 27 (22), MST 29 (29), ATA 98 (68), EVP 50 (45), LCK 10 (10)
- Resistances: EFR 5, EIC 0, ETH 0, EDK 5, ELT 0
- Level 2, reached in the third room of Forest 1: HP 48, TP 35, ATP 107 (52), DFP 28 (23), MST 34 (34), ATA 98 (68),
  EVP 55 (50), LCK 10 (10)
- Carried by then: 3 Sabers (one equipped), Frame, Mag, 7 Monomate, 5 Monofluid, 1 Antiparalysis, 364 Meseta. Drops are
  random, so only the kinds and rough amounts compare.

PhoreverX: the same at level 1 (all three Status pages' numbers and the Item List) and at level 2 (HP, TP and the six main stats).
The damage below is the same too.

| Forest 1, against a Booma | Damage |
|---------------------------|--------|
| Normal attack             | 14-16, once 25 (probably a critical) |
| Hard attack               | 30-32  |
| Booma's hit on the player | 10-11  |

## 1. Startup and menus
- [x] Logos and title screen `Xbox: same`
- [~] Opening movies: Episode I (`pso_x_op_e`) and Episode II (`pso_x_op_ep2`) `Ran 2026-12-15` (both played from title idle, decoded cleanly, skipped back to title on Start)
- [~] GAME DATA and GAMERTAG select
- [~] New, second and deleted GAME DATA `Ran 2026-12-16` (from empty `RECOMP_SAVE_DIR`, created GAME DATA 1 and GAME DATA 2, deleted GAME DATA 2, and verified GAME DATA 1 survived intact and reloaded cleanly, confirming `9934bd4`)
- [ ] Options: Language, Sound (Monaural, Stereo, Dolby Surround), BGM TEST, Sound Balance, Snapshot (`Ran 2026-12-16`: Xbox Mode `OPTIONS` lists `BGM TEST`, `Sound Balance`, `Ship communication mode`, `Purchase Hunter's License`, and `End`; `BGM TEST` played multiple tracks and `Sound Balance` sliders rendered cleanly; Language and Sound output mode come from the Xbox Dashboard EEPROM rather than an in-game menu, and Snapshot is absent on Xbox; audio balance still to compare by ear with xemu)
- [ ] All five languages: English, Japanese, German, French, Spanish (`Ran 2026-12-25`: menus, lobby, chat, a conversation and Forest 1 in each, pass 82; quests and shops left)

## 2. Characters and saving
- [x] Create a character, save it and load it `Xbox: same`
- [~] All 12 classes: HUmar, HUnewearl, HUcast, HUcaseal, RAmar, RAmarl, RAcast, RAcaseal, FOmar, FOmarl, FOnewm,
      FOnewearl. For each: create, enter Pioneer 2, attack `Ran 2026-12-15` (all 12 entered Pioneer 2, warped to Forest 1 and attacked with clean logs)
- [~] Dressing Room, Recreate, Change name, delete `Ran 2026-12-16` (Dressing Room 10,000 Meseta costume & hair RGB edit saved cleanly; Recreate deleted slot 1 and entered Character Creation; Voice Masking `VOICE EFFECT` screen rendered cleanly; Xbox `SELECT CHARACTER` popup has `Confirm / Dressing Room / Cancel / Recreate / Voice Masking / Move character` with no separate standalone Rename or Delete outside Recreate)
- [~] Quit Game saves items, Meseta, EXP, quest progress and the bank `Ran 2026-12-16` (verified full `Quit Game -> YES` save of `PSO_CHARACTER_03 (disp 5)` and process reboot reload with `1 Magnitude of Metal` cleared/`flag 0x65=1`, Check Room Bank `Deposit 11,002` Meseta + `1/200 Saber`, and carried `989,497` Meseta intact)
- [ ] After closing without Quit Game, the game's own warning and item loss are the same as on the Xbox (`Ran 2026-12-16`: killing `pso_recomp.exe` abruptly from Offline Single Mode Pioneer 2 without Quit Game reloaded with no warning dialog and all 18/30 items + 999,999 Meseta intact—`PSO_CHARACTER_03` had saved on Pioneer 2 arrival; still to compare with real Xbox and Multi Mode)

## 3. Pioneer 2
- [x] Principal Tyrell's scene `Xbox: same`
- [x] Arrival area `Xbox: same`
- [~] Shops: weapons, armor and items, buying and selling `Ran 2026-12-15` (Arms, Guards and Tools shops bought/sold with exact Meseta changes)
- [~] Tekker (item identification) `Ran 2026-12-15` (identified untekked `? SPECIAL WEAPON` for 100 Meseta)
- [~] Bank: items and Meseta, in and out `Ran 2026-12-15` (deposited and withdrew both Meseta and items in Check Room)
- [x] Medical Center `Xbox: same`
- [~] Hunter's Guild: list, accept, cancel, report, reward `Ran 2026-12-16` (list, accept, briefing, cancel, report, and Meseta rewards verified end-to-end across quests *1*, *11*, and *25*)
- [x] Transporter to Ragol `Xbox: same`
- [~] Transporter to areas already reached; Ryuker's gate both ways `Ran 2026-12-16` (verified Pioneer 2 Ragol Transporter list `FOREST 1 / CAVE 1 / MINE 1 / RUINS 1` + Ruins 1 warp via `0x631B40 = 0xA5`, Forest 1 <-> Pioneer 2 Ryuker both ways, and Cave 2 / Ruins 3 return pipes)
- [~] The Lab (Episode II's hub), with the same services `Ran 2026-12-16` (Natasha briefing and Lab hub, guard gating locked West Gal Da Val transporter, East VR Transporter -> VR Temple Alpha, two-way blue City Teleporter <-> Episode II Pioneer 2 Shopping Deck, and Episode II Arms Shop `Buy/Sell` + weapon stat list all ran cleanly)

## 4. Episode I areas
For each area: every room, door, switch, trap and container; both normal and battle music; the map; the way on.
Enemy names are the game's; which area each belongs to is from general knowledge, so correct it as you play.

Ran 2026-12-14: every area loads (arrival room only), and every boss fights for two minutes; none was beaten. Pass 23.

- [~] FOREST 1 and 2, played through 2026-12-14 (butterflies and water `[x]`, fog `[~]`): Booma, Gobooma, Gigobooma, Savage Wolf,
      Barbarous Wolf, Rag Rappy, Al Rappy, Mothmant, Monest, Hildebear, Hildeblue
- [~] Under the Dome: Dragon, beaten 2026-12-14
- [~] CAVE 1, 2 and 3: Evil Shark, Pal Shark, Guil Shark, Poison Lily, Nar Lily, Grass Assassin, Nano Dragon,
      Pofuilly Slime, Pouilly Slime, Pan Arms (Migium, Hidoom) `Ran 2026-12-26` (Normal and Ultimate by script: spots visited, enemies met killed)
- [~] Underground Channel: De Rol Le (*) `Ran 2026-12-15` (beaten on Normal; docked cleanly)
- [~] MINE 1 and 2: Gillchic, Dubchic, Dubwitch, Canadine, Canane, Sinow Beat, Sinow Gold, Garanz `Ran 2026-12-26` (Normal and Ultimate by script: spots visited, enemies met killed)
- [~] Monitor Room: Vol Opt (*) `Ran 2026-12-15` (beaten on Normal, both forms, loot and exit warp spawned)
- [~] RUINS 1, 2 and 3: Dimenian, La Dimenian, So Dimenian, Claw, Bulk, Bulclaw, Delsaber, Chaos Sorcerer,
      Dark Gunner, Death Gunner, Chaos Bringer, Dark Belra `Ran 2026-12-26` (Normal and Ultimate by script: spots visited, enemies met killed)
- [~] Dark Falz, every form (*) `Ran 2026-12-16` (verified Normal Darvants + Form 1 + Form 2, and Hard Darvants + Form 1 + Form 2 + Form 2->3 cutscene + Form 3 `4000 HP -> 0` kill with zero errors)
- [~] Ending movie (`ending_normal`), credits, and what opens afterwards `Ran 2026-12-16` (verified Episode I `AdEnding.rel` Red Ring / mirror / scrolling credits / Pioneer 2 + `PSO_CHARACTER_03` auto-save on Normal Form 2 and Hard Form 3 clear, Normal -> Hard -> Very Hard difficulty progression, and Episode II `ending_normal.sfd` movie dispatch via `0x725408 == 1` in `sub_001E88C0`)

(*) Uses functions that were missing until pass 12. Ran 2026-12-14 with a clean log, but not the later forms or the endings
of the fights, so keep watching it.

## 5. Episode II areas
Same checks as section 4.

Ran 2026-12-14: every area loads (arrival room only), and every boss fights for two minutes; none was beaten. Pass 23.

- [~] VR Temple Alpha and Beta (returning Episode I enemies) `Ran 2026-12-26` (Normal and Ultimate by script: spots visited, enemies met killed)
- [~] VR Temple Final: Barba Ray (Pig Ray, Ul Ray) `Ran 2026-12-15` (beaten on Normal; death cutscene and dock)
- [~] VR Spaceship Alpha and Beta (returning Episode I enemies) `Ran 2026-12-26` (Normal and Ultimate by script: spots visited, enemies met killed)
- [~] VR Spaceship Final: Gol Dragon `Ran 2026-12-15` (beaten on Normal; death animation and clear arena)
- [~] Central Control Area, Jungle Area North, Jungle Area East, Mountain Area, Seaside Area: Merillia, Meriltas,
      Gee, Gi Gue, Mericarol, Merikle, Mericus, Ul Gibbon, Zol Gibbon, Gibbles, Sinow Berill, Sinow Spigell `Ran 2026-12-26` (Normal and Ultimate by script: spots visited, enemies met killed)
- [~] Cliffs of Gal Da Val: Gal Gryphon `Ran 2026-12-15` (beaten on Normal; drops spawned)
- [~] Seabed Upper and Lower levels: Dolmolm, Dolmdarl, Morfos, Recobox, Recon, Sinow Zoa, Sinow Zele, Deldepth,
      Delbiter `Ran 2026-12-26` (Normal and Ultimate by script: spots visited, enemies met killed)
- [~] Test Subject Disposal Area: Olga Flow, every form `Ran 2026-12-15` (Form 1 and Form 2 beaten on Normal; exit teleporter spawned)
- [~] Episode II ending `Ran 2026-12-16` (Olga Flow Form 1 and Form 2 beaten on Normal -> red exit teleporter -> Flowen's sword spotlight, water ripples, photon particles and full credits cleanly, zero errors)

## 6. Difficulties
- [~] Normal, Hard, Very Hard and Ultimate unlock as on the Xbox `Ran 2026-12-16` (verified authentic Normal -> Hard -> Very Hard progression chain with `diff=2` loaded on Pioneer 2; Very Hard -> Ultimate unlock still to check: by the code it needs Very Hard's flag `0x37` or `0x57`)
- [ ] Ultimate, Episode I (`Ran 2026-12-26`: floors 1-10 by script, clean; bosses, endings and looks left): it has its own maps (`map_a*`) and enemy names (Bartle, Hildelt, Sil Dragon, Dal Ra Lie,
      Vol Opt ver.2 and so on), so play all of section 4 again
- [ ] Ultimate, Episode II: same maps as the lower difficulties (`Ran 2026-12-26`: floors 1-11 by script, clean; bosses and ending left)
- [ ] Movies `ult01` to `ult04` (find out when they play)

## 7. Hunter's Guild quests
The disc has 25, and all of them are in the game's offline list. For each: start, finish, reward, and back to Pioneer 2. Meseta of 2026-12-26 includes pickups.

- [~] 1 Magnitude of Metal `Ran 2026-12-16` (Elenor + Missing MAG in Forest 1, Garon + Guild `+500 Meseta`, `flag 0x65=1`, persisted cleared across Quit Game reboot)
- [~] 2 Claiming a Stake `Ran 2026-12-26` (finished by script, done flag set, Meseta +700)
- [~] 3 The Value of Money `Ran 2026-12-26` (finished by script, done flag set, Meseta +300)
- [ ] 4 Battle Training (`Ran 2026-12-26`: partly by script, clean; not finished)
- [~] 5 Journalistic Pursuit `Ran 2026-12-26` (finished by script, done flag set, Meseta +1200)
- [~] 6 The Fake in Yellow `Ran 2026-12-26` (finished by script, done flag set, Meseta +800)
- [ ] 7 Native Research (`Ran 2026-12-26`: partly by script, clean; not finished)
- [ ] 8 Forest of Sorrow (`Ran 2026-12-26`: partly by script, clean; not finished)
- [ ] 9 Gran Squall (`Ran 2026-12-26`: partly by script, clean; not finished)
- [~] 10 Addicting Food `Ran 2026-12-26` (finished by script, done flag set, Meseta +1549)
- [~] 11 The Lost Bride `Ran 2026-12-16` (Cicil at `86/98 HP` through Cave 1 -> Cave 2 Waterfall cutscene, Ryuker return, Cicil debrief + Guild `+2,500 Meseta`, `flag 0x79=1`)
- [~] 12 Waterfall Tears `Ran 2026-12-26` (finished by script, done flag set, Meseta +1800)
- [~] 13 Black Paper `Ran 2026-12-26` (finished by script, done flag set, Meseta +2099)
- [~] 14 Secret Delivery `Ran 2026-12-26` (finished by script, done flag set, Meseta +4500)
- [ ] 15 Soul of a Blacksmith (`Ran 2026-12-26`: partly by script, clean; not finished)
- [ ] 16 Letter from Lionel (`Ran 2026-12-26`: partly by script, clean; not finished)
- [ ] 17 The Grave's Butler (`Ran 2026-12-26`: partly by script, clean; not finished)
- [~] 18 Knowing One's Heart `Ran 2026-12-26` (finished by script, done flag set, Meseta +3500)
- [ ] 19 The Retired Hunter (`Ran 2026-12-26`: partly by script, clean; not finished)
- [ ] 20 Dr. Osto's Research (`Ran 2026-12-26`: partly by script, clean; not finished)
- [ ] 21 Unsealed Door (`Ran 2026-12-26`: partly by script, clean; not finished)
- [~] 22 Soul of Steel `Ran 2026-12-26` (finished by script, done flag set, no Meseta)
- [ ] 23 Doc's Secret Plan (`Ran 2026-12-26`: partly by script, clean; not finished)
- [ ] 24 Seek my Master (`Ran 2026-12-26`: partly by script, clean; not finished)
- [~] 25 From the Depths `Ran 2026-12-16` (Ruins 2 -> Ruins 3 with Ash, Monument Machine `Got Monument Data!` / `Machine stopped...`, Ryuker return, Irene debrief + Guild `+8,000 Meseta`, `flag 0x95=1`)

## 8. Combat, items and menus
- [ ] Normal, hard and special attacks for every weapon type; three-hit timing feels the same
- [~] Techniques: Foie, Gifoie, Rafoie, Barta, Gibarta, Rabarta, Zonde, Gizonde, Razonde, Grants, Megid, Deband,
      Jellen, Zalure, Shifta, Resta, Anti, Reverser, Ryuker `Ran 2026-12-15` (all 19 cast on Lv200 FOnewearl in Forest 1 with TP consumed and VFX rendered)
- [~] Photon Blasts: Farlla, Estlla, Golla (*), Pilla, Leilla, Mylla & Youlla `Ran 2026-12-16` (all 6 fired on Lv200 FOnewearl in Forest 1 with PB gauge `100.0 -> 0.0`, distinct HUD emblems, rainbow PB dimension, chain `(1)`, and Shifta/Deband buffs from Mylla & Youlla; zero `[ICALL] Failed`)
- [ ] Android traps; Poison, Paralysis, Slow, Confusion, Freeze and Shock (`Ran 2026-12-16`: HUcast Damage Trap and Confuse Trap bound via Action List and placed in Forest 1 with counts `5 -> 4` and trap orbs rendered; Freeze, Slow, and Poison observed in boss fights; Freeze Trap, Paralysis, Confusion, and Shock still to check)
- [ ] Mags: feeding, evolving, following the player
- [ ] Leveling up; dying and returning to Pioneer 2
- [ ] Drops: boxes, enemies, rare items, Meseta
- [~] Every Main Menu page: items, equipment, Action Menu, shortcuts, Symbol Chat, Area Map, Quest Board, status,
      Options (Button Config, Cursor Position, Message Speed, Vibration, Map Direction) `Ran 2026-12-16` (visually verified `Items`, `Equip`, `MAG`, `Area Map` in Forest 1, active `Quest Board` during *1 Magnitude of Metal* and greyed out when inactive, `Customize -> Action Menu / Technique`, `Chat -> Shortcut / Symbol Chat + editor / Guild Card / Info Board`, `Status -> Player Parameter 1-3 / Offline Score`, and all 6 `Options` screens including `Auto Disconnect`)

## 9. Split-screen, 2 to 4 players
- [~] Choosing this mode, with a controller and a character for each player `Ran 2026-12-26` (2 and 4 players)
- [ ] Each player's input, menus, camera and vibration
- [ ] Episodes I and II with 2, 3 and 4 players, at 30 fps wherever the Xbox holds it (`Ran 2026-12-26`: Pioneer 2 at 30 fps with 2, menu open too; about 19 with 4 on a busy PC)
- [~] Saving every player's character `Ran 2026-12-26` (Quit Game with 2 players; both loaded in a new game with their changed Meseta)
- [ ] Battle (`Ran 2026-12-26`: rule 1 with 2 players on SPACESHIP: timer, score, respawns, ranking): rules 1 to 6, on SPACESHIP and PALACE. The disc also has 7 and 8, but the executable doesn't name them,
      so they may be unused
- [ ] Challenge: Stages 1 to 9, with retry, results, records and prizes (`Ran 2026-12-26`: Stage 1 to its end and back to Pioneer 2, its last door opened by hand; Stage 2 then listed)
- [ ] Unplugging a controller shows the reconnect message, and plugging it in continues. Also with one player

## 10. Across the whole game
- [~] 30 fps, as the game asks for
- [ ] Music, sound effects and voices match xemu, including area-to-battle music changes
- [ ] Lighting, shadows, transparency, particles and fog match in every area
- [ ] Two hours of play without a crash, freeze or growing memory use
- [ ] The whole list on at least one other PC, with a different graphics card

## To settle
- Control Tower (`map_jungle07`: Ill Gill, Del Lily, Epsilon) and Seaside's second map (`map_jungle06`): can they be
  reached offline in normal play? Both load by area warp (2026-12-14). No quest on the disc seems to be set in Episode II.
- Holiday decorations on Pioneer 2 and the holiday Rappies: do they ever appear offline?

## Not part of this list
Memory Units: we won't emulate them. Importing saves from a Memory Unit image replaces them (in the plan's roadmap).

Ships, lobbies, trading, Guild Cards, Simple Mail, voice chat, downloaded quests and the Hunter's License need Xbox
Live. They belong with online play in the plan.
