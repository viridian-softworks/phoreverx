# Room codes inside the game: options

**Decided 2026-12-26 and built (pass 84): B, 1, and no relay but the `pso.ini` line; newserv is downloaded, not bundled.** The rest is as
written before.

Before pass 84, co-op with a friend took three programs on the host (newserv, `p2p_bridge host`,
PhoreverX) and two on the friend's PC (`p2p_bridge join`, PhoreverX), each started by hand.

**What we already have.** The game connects wherever `PSO_SERVER` says, 127.0.0.1:9500 by default (`src/xnet_shim.c`), and the bridge listens there.
So the game's network code needs no change in options A and B. The bridge is about 480 lines plus libdatachannel and Mbed TLS (2.5 MB built).

## Decision 1: where the bridge runs

| | A. Separate program, started by the game | B. A library inside the game | C. Inside, without local TCP |
|---|---|---|---|
| How | PhoreverX starts `p2p_bridge` and reads its state from its output | Same code on its own threads, still listening on 127.0.0.1 | `connect`/`send`/`recv` in `xnet_shim.c` go straight to the data channel |
| Work | Small | Medium | Large |
| If it crashes | The game keeps running, the link drops | It takes the game down | Same as B |
| Windows firewall | May ask about a second program | Asks once, for the game | Asks once |
| Linux | Port the sockets | Port the sockets | No local sockets to port |
| Android | Awkward: apps can't freely start programs | Works | Works |
| Player's build (`setup_game.py`, Zig) | Ship the bridge ready-made: it holds no game code | Ship the library ready-made for each system, or have players compile about 230 more files | Same as B |

**Recommendation: B.** It is the only one of the two cheap options that also serves Android, and the friend's side becomes one program. C gains
little: local TCP costs well under a millisecond.

## Decision 2: who runs the server

The friend needs only the bridge. The host also needs newserv, a separate 34 MB program with its own files and settings.

1. **The game starts newserv for the host.** The host picks "Host a room", and the game starts newserv with settings we write, then ends it on quit.
   Needs a check of newserv's licence and its files for bundling, and it can't work on Android, where the player could then only join.
2. **The host installs newserv.** No bundling, but hosting stays a job for the patient.
3. **A small server of our own.** Works everywhere, Android included. Much the largest job: login, lobbies, teams, quests, item drops.

**Recommendation: 1,** with joining on every system and hosting on PC only.

## Decision 3: links that can't be direct

One pair of real networks has been tried, and it was direct. Some pairs won't be, and those need a TURN relay, which somebody runs and pays for.
- **No relay:** the game says plainly that these two networks can't be joined. Costs nothing.
- **Our relay:** Cloudflare Realtime TURN's free tier is the candidate. It needs an account in the project's name and a way to hand out
  short-lived passwords, so a small service to look after.
- **The player's own:** a TURN address in `pso.ini`. Cheap to add beside either.

**Recommendation:** no relay at first, plus the `pso.ini` line; decide on our own relay after a few more pairs of networks.

## Needed in every option

- **Privacy.** The offer, with the players' IP addresses, crosses a public tracker unencrypted, and the tracker's certificate isn't checked on
  Windows. Encrypt it with a key made from the room code, and make the codes long enough not to be guessed (8 letters or more, made by the game).
- **Losing the link.** Say so in the game. Whether PSO can rejoin its team after a reconnect hasn't been tested.
- **Screens.** "Host a room" (shows the code, who has joined) and "Join a room" (takes a code, by pad as well), in our menu, before ONLINE GAME.

## Order of work, if B + 1 + no relay

1. Portable sockets and the bridge as a library, tested against today's program. 2. Encrypted offers and generated codes. 3. Join screen.
4. Host screen and newserv. 5. Linux, then Android (join only).
