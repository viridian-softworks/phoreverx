# Offline parity checklist

Goal 1 of the plan: everything the Xbox version does offline works the same here. Drafted 2026-12-13 from this
disc: names come from its text file, quest files and executable. Nothing here was played for this draft.

- `[ ]` not tested
- `[~]` works in our build, but not compared with xemu
- `[x]` works and matches xemu
- `Xbox: same` or `Xbox: <difference>` after an item: compared with a real Xbox, which overrides xemu

An item works if it runs without a crash or freeze and adds no `[ICALL] Failed` line to the log. Compare with xemu
at the same spot for picture, sound and speed. Put bugs in `recomp-report.md` and the date beside the item.

Order: sections 1-3 with Forest (the plan's Forest run), then the rest of Episode I, Episode II, and the other modes.

## Real Xbox: compare these first
xemu can't settle these, or nothing has been compared yet. For pictures, use the same class, spot and camera angle
on both, and note the Xbox's video mode (480i or 480p, widescreen or not).

| Check                         | What to look for                                        | Phorever so far       | Real Xbox |
|-------------------------------|---------------------------------------------------------|-----------------------|-----------|
| Combat in Forest 1            | enemy behavior, hit timing, damage numbers, drops       | not compared          |           |
| Sound                         | missing or cut-off effects, music loops, volume balance | not compared          |           |
| Speed in the Pioneer 2 city   | film the same walk: does the Xbox drop below 30 fps?    | steady 30 fps         |           |
| Character shadow on Pioneer 2 | shape, darkness, edges                                  | not compared up close |           |
| Water in Forest 1             | ripples, reflection, see-through                        | matches xemu          | matches   |
| Thin lines                    | width and brightness                                    | matches xemu          | matches   |
| Forest 1 map on arrival       | a grey floor shape, or only red doors and the arrow?    | depends on the layout |           |

## 1. Startup and menus
- [x] Logos and title screen `Xbox: same`
- [ ] Opening movies: Episode I (`pso_x_op_e`) and Episode II (`pso_x_op_ep2`)
- [~] GAME DATA and GAMERTAG select
- [ ] New, second and deleted GAME DATA
- [ ] Options: Language, Sound (Monaural, Stereo, Dolby Surround), BGM TEST, Sound Balance, Snapshot
- [ ] All five languages: English, Japanese, German, French, Spanish

## 2. Characters and saving
- [x] Create a character, save it and load it `Xbox: same`
- [ ] All 12 classes: HUmar, HUnewearl, HUcast, HUcaseal, RAmar, RAmarl, RAcast, RAcaseal, FOmar, FOmarl, FOnewm,
      FOnewearl. For each: create, enter Pioneer 2, attack
- [ ] Dressing Room, Recreate, Change name, delete
- [ ] Quit Game saves items, Meseta, EXP, quest progress and the bank
- [ ] After closing without Quit Game, the game's own warning and item loss are the same as on the Xbox

## 3. Pioneer 2
- [x] Principal Tyrell's scene `Xbox: same`
- [x] Arrival area `Xbox: same`
- [ ] Shops: weapons, armor and items, buying and selling
- [ ] Tekker (item identification)
- [ ] Bank: items and Meseta, in and out
- [x] Medical Center `Xbox: same`
- [ ] Hunter's Guild: list, accept, cancel, report, reward
- [x] Transporter to Ragol `Xbox: same`
- [ ] Transporter to areas already reached; Ryuker's gate both ways
- [ ] The Lab (Episode II's hub), with the same services

## 4. Episode I areas
For each area: every room, door, switch, trap and container; both normal and battle music; the map; the way on.
Enemy names are the game's; which area each belongs to is from general knowledge, so correct it as you play.

- [ ] FOREST 1 and 2 (reached; butterflies and water `[x]`, fog `[~]`): Booma, Gobooma, Gigobooma, Savage Wolf,
      Barbarous Wolf, Rag Rappy, Al Rappy, Mothmant, Monest, Hildebear, Hildeblue
- [ ] Under the Dome: Dragon
- [ ] CAVE 1, 2 and 3: Evil Shark, Pal Shark, Guil Shark, Poison Lily, Nar Lily, Grass Assassin, Nano Dragon,
      Pofuilly Slime, Pouilly Slime, Pan Arms (Migium, Hidoom)
- [ ] Underground Channel: De Rol Le (*)
- [ ] MINE 1 and 2: Gillchic, Dubchic, Dubwitch, Canadine, Canane, Sinow Beat, Sinow Gold, Garanz
- [ ] Monitor Room: Vol Opt (*)
- [ ] RUINS 1, 2 and 3: Dimenian, La Dimenian, So Dimenian, Claw, Bulk, Bulclaw, Delsaber, Chaos Sorcerer,
      Dark Gunner, Death Gunner, Chaos Bringer, Dark Belra
- [ ] Dark Falz, every form (*)
- [ ] Ending movie (`ending_normal`), credits, and what opens afterwards

(*) Uses functions that were missing until pass 12 and haven't been seen running since, so watch the log.

## 5. Episode II areas
Same checks as section 4.

- [ ] VR Temple Alpha and Beta (returning Episode I enemies)
- [ ] VR Temple Final: Barba Ray (Pig Ray, Ul Ray)
- [ ] VR Spaceship Alpha and Beta (returning Episode I enemies)
- [ ] VR Spaceship Final: Gol Dragon
- [ ] Central Control Area, Jungle Area North, Jungle Area East, Mountain Area, Seaside Area: Merillia, Meriltas,
      Gee, Gi Gue, Mericarol, Merikle, Mericus, Ul Gibbon, Zol Gibbon, Gibbles, Sinow Berill, Sinow Spigell
- [ ] Cliffs of Gal Da Val: Gal Gryphon
- [ ] Seabed Upper and Lower levels: Dolmolm, Dolmdarl, Morfos, Recobox, Recon, Sinow Zoa, Sinow Zele, Deldepth,
      Delbiter
- [ ] Test Subject Disposal Area: Olga Flow, every form
- [ ] Episode II ending

## 6. Difficulties
- [ ] Normal, Hard, Very Hard and Ultimate unlock as on the Xbox
- [ ] Ultimate, Episode I: it has its own maps (`map_a*`) and enemy names (Bartle, Hildelt, Sil Dragon, Dal Ra Lie,
      Vol Opt ver.2 and so on), so play all of section 4 again
- [ ] Ultimate, Episode II: same maps as the lower difficulties
- [ ] Movies `ult01` to `ult04` (find out when they play)

## 7. Hunter's Guild quests
The disc has 25, and all of them are in the game's offline list. For each: start, finish, reward, and back to Pioneer 2.

- [ ] 1 Magnitude of Metal
- [ ] 2 Claiming a Stake
- [ ] 3 The Value of Money
- [ ] 4 Battle Training
- [ ] 5 Journalistic Pursuit
- [ ] 6 The Fake in Yellow
- [ ] 7 Native Research
- [ ] 8 Forest of Sorrow
- [ ] 9 Gran Squall
- [ ] 10 Addicting Food
- [ ] 11 The Lost Bride
- [ ] 12 Waterfall Tears
- [ ] 13 Black Paper
- [ ] 14 Secret Delivery
- [ ] 15 Soul of a Blacksmith
- [ ] 16 Letter from Lionel
- [ ] 17 The Grave's Butler
- [ ] 18 Knowing One's Heart
- [ ] 19 The Retired Hunter
- [ ] 20 Dr. Osto's Research
- [ ] 21 Unsealed Door
- [ ] 22 Soul of Steel
- [ ] 23 Doc's Secret Plan
- [ ] 24 Seek my Master
- [ ] 25 From the Depths

## 8. Combat, items and menus
- [ ] Normal, hard and special attacks for every weapon type; three-hit timing feels the same
- [ ] Techniques: Foie, Gifoie, Rafoie, Barta, Gibarta, Rabarta, Zonde, Gizonde, Razonde, Grants, Megid, Deband,
      Jellen, Zalure, Shifta, Resta, Anti, Reverser, Ryuker
- [ ] Photon Blasts: Farlla, Estlla, Golla (*), Pilla, Leilla, Mylla & Youlla
- [ ] Android traps; Poison, Paralysis, Slow, Confusion, Freeze and Shock
- [ ] Mags: feeding, evolving, following the player
- [ ] Leveling up; dying and returning to Pioneer 2
- [ ] Drops: boxes, enemies, rare items, Meseta
- [ ] Every Main Menu page: items, equipment, Action Menu, shortcuts, Symbol Chat, Area Map, Quest Board, status,
      Options (Button Config, Cursor Position, Message Speed, Vibration, Map Direction)

## 9. Split-screen, 2 to 4 players
- [ ] Choosing this mode, with a controller and a character for each player
- [ ] Each player's input, menus, camera and vibration
- [ ] Episodes I and II with 2, 3 and 4 players, at 30 fps wherever the Xbox holds it
- [ ] Saving every player's character
- [ ] Battle: rules 1 to 6, on SPACESHIP and PALACE. The disc also has 7 and 8, but the executable doesn't name them,
      so they may be unused
- [ ] Challenge: Stages 1 to 9, with retry, results, records and prizes
- [ ] Unplugging a controller shows the reconnect message, and plugging it in continues. Also with one player

## 10. Across the whole game
- [~] 30 fps, as the game asks for
- [ ] Music, sound effects and voices match xemu, including area-to-battle music changes
- [ ] Lighting, shadows, transparency, particles and fog match in every area
- [ ] Two hours of play without a crash, freeze or growing memory use
- [ ] The whole list on at least one other PC, with a different graphics card

## To settle
- Control Tower (`map_jungle07`: Ill Gill, Del Lily, Epsilon) and Seaside's second map (`map_jungle06`): can they be
  reached offline? No quest on the disc seems to be set in Episode II.
- Holiday decorations on Pioneer 2 and the holiday Rappies: do they ever appear offline?

## Not part of this list
Memory Units: we won't emulate them. Importing saves from a Memory Unit image replaces them (in the plan's roadmap).

Ships, lobbies, trading, Guild Cards, Simple Mail, voice chat, downloaded quests and the Hunter's License need Xbox
Live. They belong with online play in the plan.
