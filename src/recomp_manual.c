/**
 * Manual function overrides and ICALL diagnostics
 *
 * This file provides:
 *   - recomp_lookup_manual()  : intercept specific Xbox VAs with hand-written code
 *   - recomp_icall_fail_log() : log when an indirect call target can't be resolved
 *   - ICALL trace ring buffer  : globals used by the RECOMP_ICALL macro
 *
 * The recomp pipeline generates an auto-dispatch table (recomp_lookup) that
 * resolves most function addresses. recomp_lookup_manual() is called FIRST,
 * giving you a chance to override any function with a custom implementation.
 *
 * Common reasons to add manual overrides:
 *   - Trace a function to understand call flow (wrap the generated version)
 *   - Fix a function the lifter translated incorrectly
 *   - Stub out a function that crashes (return early, set eax to a safe value)
 *   - Redirect a function to a native implementation (e.g., skip CRT init)
 *   - Intercept D3D/audio calls for custom rendering or sound
 */

#include <stdio.h>
#include <stdint.h>
#include <stddef.h>   /* ptrdiff_t */
#include <stdlib.h>   /* getenv */
#include <string.h>   /* strchr */
#include <math.h>
#include "platform/xbox_winnt.h"     /* SRWLOCK: windows.h, or the SDK's */
#include "platform/win32_compat.h"  /* POSIX version of it */
#include "platform/host_time.h"     /* xbox_HostNowNs */
#include "gen/recomp_types.h"
#include "guest_frame.h"
#include "host.h"
#include "text_input.h"
#include "analog_move.h"
#include "analog_camera.h"

/* ── ICALL trace ring buffer ───────────────────────────────── */

/*
 * These globals are written by the RECOMP_ICALL macro (defined in
 * recomp_types.h) every time an indirect call is dispatched. When a
 * crash occurs, the VEH handler or recomp_icall_fail_log() can dump
 * the last 16 call targets to help you trace what happened.
 *
 * The runtime owns them: xbox_kernel defines all three in
 * src/kernel/xbox_memory_layout.c, and recomp_types.h declares them extern.
 * Declare, do not define -- a definition here as well is a duplicate symbol,
 * and a project copied from this template failed to link on all three:
 *
 *   xbox_memory_layout.obj : error LNK2005: g_icall_count already defined
 *                            in recomp_manual.obj
 */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;
extern volatile uint64_t g_icall_count;

typedef void (*recomp_func_t)(void);

/* ── CRI audio lock ────────────────────────────────────────── */

/*
 * CRI's lock (0x00342640 / 0x00342680) is not a lock: it raises the caller to
 * priority 15 and starts a spinning thread, so on the console's one CPU no
 * other thread gets to run. The VBlank thread's audio tick takes no lock at
 * all, since it already outranks the main thread. Windows breaks both rules (it
 * boosts a thread that wakes from a wait), so the main thread could stop a
 * stream while the tick was decoding it. CRI's ring buffer then finds itself
 * inconsistent and hangs in 0x00344500.
 *
 * Here one real lock covers CRI's lock and the two tick callbacks. CRI's own
 * code still runs inside it: 0x0034CF10 reads the thread's priority to count
 * how many times it holds the lock.
 */
extern void sub_00342640(void);     /* lock */
extern void sub_00342680(void);     /* unlock */
extern void sub_00342450(void);     /* tick: ADXT server */
extern void sub_00342460(void);     /* tick: file and decode server */
extern void sub_003426B0(void);     /* wait for the frame thread's callbacks */

static SRWLOCK s_cri_lock = SRWLOCK_INIT;
static RECOMP_TLS int t_cri_depth;

/*
 * RECOMP_CRI_TRACE=1: log each wait for the lock and each hold of it over 5 ms,
 * and each gap over 50 ms between ADXT ticks, at t= seconds on the host's clock
 * (the performance counter on Windows, as Python's perf_counter). For the music
 * hitches in the Forest (2026-12-14).
 */
#define CRI_TRACE_NS     5000000ull
#define CRI_TICK_GAP_NS 50000000ull
static int s_cri_trace = -1;
static RECOMP_TLS uint64_t t_cri_held_ns;
static RECOMP_TLS const char *t_cri_site;

static int cri_trace(void)
{
    if (s_cri_trace < 0) {
        const char *e = getenv("RECOMP_CRI_TRACE");
        s_cri_trace = e && *e == '1';
    }
    return s_cri_trace;
}

static void cri_take(const char *site)
{
    uint64_t t0 = cri_trace() ? xbox_HostNowNs() : 0;

    AcquireSRWLockExclusive(&s_cri_lock);
    if (t0) {
        uint64_t now = xbox_HostNowNs();
        if (now - t0 > CRI_TRACE_NS)
            fprintf(stderr, "[CRI] t=%.3f %s waited %.1f ms for the lock\n",
                    now / 1e9, site, (now - t0) / 1e6);
        t_cri_held_ns = now;
        t_cri_site = site;
    }
}

static void cri_drop(void)
{
    if (t_cri_held_ns) {
        uint64_t now = xbox_HostNowNs();
        if (now - t_cri_held_ns > CRI_TRACE_NS)
            fprintf(stderr, "[CRI] t=%.3f %s held the lock %.1f ms\n",
                    now / 1e9, t_cri_site, (now - t_cri_held_ns) / 1e6);
        t_cri_held_ns = 0;
    }
    ReleaseSRWLockExclusive(&s_cri_lock);
}

static void cri_acquire(const char *site)
{
    if (t_cri_depth++ == 0)
        cri_take(site);
}

static void cri_release(void)
{
    if (t_cri_depth > 0 && --t_cri_depth == 0)
        cri_drop();
}

static void cri_lock(void)        { cri_acquire("lock"); sub_00342640(); }
static void cri_unlock(void)      { sub_00342680(); cri_release(); }
static void cri_tick_server(void) { cri_acquire("tick server"); sub_00342460(); cri_release(); }

static void cri_tick_adxt(void)
{
    static uint64_t last;

    if (cri_trace()) {
        uint64_t now = xbox_HostNowNs();
        if (last && now - last > CRI_TICK_GAP_NS)
            fprintf(stderr, "[CRI] t=%.3f ADXT tick gap %.1f ms\n", now / 1e9, (now - last) / 1e6);
        last = now;
    }
    cri_acquire("tick ADXT");
    sub_00342450();
    cri_release();
}

/* The frame thread may need the lock to finish, so let go of it meanwhile. */
static void cri_wait_frame(void)
{
    int depth = t_cri_depth;
    const char *site = t_cri_site;

    if (depth) {
        t_cri_depth = 0;
        cri_drop();
    }
    sub_003426B0();
    if (depth) {
        cri_take(site);
        t_cri_depth = depth;
    }
}

/* ── DirectSound's lock ────────────────────────────────────── */

/*
 * DirectSound's voice lists have three users: game threads, which raise to
 * DISPATCH_LEVEL first (its lock object's constructor, 0x003B1AA0; the
 * destructor, 0x003B1AD3, lowers), its deferred routine (0x003B236E) and its
 * interrupt (0x003B1E7F). On the console's one CPU no two of them overlap. Here
 * they run on the game's, the timer's and the APU's threads: the interrupt could
 * append a voice to the deferred list while the routine took one off, which left
 * a wild pointer in the list and crashed 0x003B1D7C.
 *
 * One real lock covers all three. It is taken after the raise and released
 * before the lowering, so with RECOMP_DISPATCH_GATE=1 the order is always gate,
 * lock. The interrupt waits only DSOUND_ISR_WAIT_NS: the holder may itself be
 * waiting for the APU's thread, and then it isn't touching the lists.
 */
extern void sub_003B1AA0_gen(void);
extern void sub_003B1AD3_gen(void);
extern void sub_003B1E7F_gen(void);
extern void sub_003B236E_gen(void);

#define DSOUND_ISR_WAIT_NS 2000000ull
static SRWLOCK s_dsound_lock = SRWLOCK_INIT;
static RECOMP_TLS int t_dsound_depth;

static void dsound_acquire(void)
{
    if (t_dsound_depth++ == 0)
        AcquireSRWLockExclusive(&s_dsound_lock);
}

static void dsound_release(void)
{
    if (t_dsound_depth > 0 && --t_dsound_depth == 0)
        ReleaseSRWLockExclusive(&s_dsound_lock);
}

/* The object (ecx): +0 the level before, +4 whether this one raised it. */
void sub_003B1AA0(void)
{
    uint32_t lock = g_ecx;

    sub_003B1AA0_gen();
    if (MEM32(lock + 4))
        dsound_acquire();
}

void sub_003B1AD3(void)
{
    if (MEM32(g_ecx + 4))
        dsound_release();
    sub_003B1AD3_gen();
}

void sub_003B236E(void)
{
    dsound_acquire();
    sub_003B236E_gen();
    dsound_release();
}

void sub_003B1E7F(void)
{
    uint64_t start = xbox_HostNowNs();
    int taken = 0;

    while (t_dsound_depth == 0 && !taken && xbox_HostNowNs() - start < DSOUND_ISR_WAIT_NS)
        if (!(taken = TryAcquireSRWLockExclusive(&s_dsound_lock)))
            YieldProcessor();
    t_dsound_depth += taken;
    sub_003B1E7F_gen();
    if (taken)
        dsound_release();
}

/*
 * The functions below are called directly, so the lookup cannot catch them. The
 * recompiler is pointed at this file instead (--exclude-manual): it emits each
 * one as sub_X_gen and every caller reaches the wrapper here. Adding or removing
 * one needs a recompile pass, not just a build.
 *
 * All of them rely on the main thread never running while the tick is halfway
 * through, or on the tick never finishing a load while it is being started.
 */
extern void sub_003444D0_gen(void);
extern void sub_003444F0_gen(void);
extern void sub_003415D0_gen(void);
extern void sub_00341A70_gen(void);
extern void sub_00341E30_gen(void);

/* Nested lock and unlock. CRI only takes the lock when its count (0x005AC5A4) is
 * zero, so the main thread could see the tick's count and skip the lock. */
void sub_003444D0(void) { cri_acquire("nested lock"); sub_003444D0_gen(); }
void sub_003444F0(void) { sub_003444F0_gen(); cri_release(); }

/* ADXF_ReadNw32: start loading a file. It stores the buffer handle (adxf+8)
 * last. If the tick finished the load before that, the handle was never cleared,
 * the next load was refused, and its status still said "done" from this one.
 * PSO loads a file's last partial sector separately, so it got a file without
 * its tail and crashed in 0x0016C320 or 0x003138C3. */
void sub_003415D0(void) { cri_acquire("ADXF_ReadNw32"); sub_003415D0_gen(); cri_release(); }

/* ADXF_GetStat: is the load done? The tick (0x00341860) writes the status before
 * it moves the file position on, so only read it between ticks. */
void sub_00341A70(void) { cri_acquire("ADXF_GetStat"); sub_00341A70_gen(); cri_release(); }

/* ADXF_GetPtStat: go on loading an archive's index. After starting to read the
 * next block it returns the file's status as its own. If the tick finished that
 * read first, the status is "done", which the caller takes for the whole index:
 * it stops asking, the loader stays busy, and every later archive fails to open. */
void sub_00341E30(void) { cri_acquire("ADXF_GetPtStat"); sub_00341E30_gen(); cri_release(); }

/* ── Analog movement (analog_move.c) ───────────────────────── */

extern void sub_003FCB0A_gen(void);
extern void sub_002D9800_gen(void);

/* XInputGetState(handle, state), called only by the pad read 0x00308D70, which
 * keeps the sticks only after zeroing each axis under half tilt. */
void sub_003FCB0A(void)
{
    const uint32_t handle = MEM32(g_esp + 4), state = MEM32(g_esp + 8);
    sub_003FCB0A_gen();
    analog_move_read(handle, state, g_eax);
}

static void update_session_state(void);

/* update_controllers: each port's sticks to its angle and strength. */
void sub_002D9800(void)
{
    update_session_state();
    analog_move_before_update();
    sub_002D9800_gen();
    analog_move_after_update();
}

/* ── Right-stick camera (analog_camera.c) ──────────────────── */

extern void sub_000B9BC0_gen(void);
extern void sub_000BA7B0_gen(void);

/* TCameraFollow::run_task (ecx = camera): through the vtable, and directly from
 * the camera that extends it (0x000B5040). */
void sub_000B9BC0(void)
{
    analog_camera_before_run(g_ecx);
    sub_000B9BC0_gen();
}

/* TCameraFollow::update_follow_motion_state (esi = camera). */
void sub_000BA7B0(void)
{
    const uint32_t camera = g_esi, yaw = MEM32(camera + 0x30);
    sub_000BA7B0_gen();
    analog_camera_after_follow(camera, yaw);
}

/* ── USB pad transfer wait ─────────────────────────────────── */

/*
 * XPP sends the pad a control transfer (0x003FF7CD), waits 50 ms, and on a
 * timeout cancels it without checking whether it has finished meanwhile. If it
 * has, the cancel walks freed descriptors and crashes in 0x00401CC8. The
 * emulated controller answers in a few ms, but a busy PC can delay it past
 * 50 ms, so give this one wait two seconds.
 */
#define KERNEL_KE_WAIT_SINGLE   0xFE0000DCu     /* import slot 55, 0x0040449C */
#define XPP_PAD_WAIT_RETURN     0x003FF7FAu

static void ke_wait_single(void)
{
    uint32_t timeout = MEM32(g_esp + 20);       /* LARGE_INTEGER * */

    if (MEM32(g_esp) == XPP_PAD_WAIT_RETURN && timeout) {
        MEM32(timeout) = (uint32_t)-20000000;   /* relative, in 100 ns */
        MEM32(timeout + 4) = 0xFFFFFFFFu;
    }
    recomp_lookup_kernel(KERNEL_KE_WAIT_SINGLE)();
}

/* ── Invincibility (test cheat) ────────────────────────────── */

/*
 * RECOMP_INVINCIBLE=1: attacks and poison still hit the player and knock them
 * down, but take no HP. Every one reaches the player (TObjPlayer) through one of
 * four entries in its virtual function table, so wrapping those covers them all.
 * Each can also mark the player dead; that is undone here, before the player's
 * next update looks at it. HP spent by the player's own equipment still counts.
 */
extern void sub_00202230(void);     /* +0x50: techniques and areas */
extern void sub_002A7CC0(void);     /* +0x54: attacks */
extern void sub_002A87C0(void);     /* +0x58: attacks */
extern void sub_002002E0(void);     /* +0x84: poison */

#define PLAYER_VTABLE   0x0044ED50u
#define PLAYER_FLAGS    0x30
#define PLAYER_DEAD     0x800u
#define PLAYER_CONTROL  0x328       /* 1: by a controller on this console */
#define PLAYER_HP       0x330

static int invincible(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("RECOMP_INVINCIBLE");
        on = e && *e && *e != '0';
    }
    return on;
}

static void take_hit(recomp_func_t hit)
{
    uint32_t player = g_ecx;
    int16_t hp;

    if (!invincible() || MEM32(player) != PLAYER_VTABLE || MEM16(player + PLAYER_CONTROL) != 1 ||
        (MEM32(player + PLAYER_FLAGS) & PLAYER_DEAD)) {
        hit();
        return;
    }
    hp = (int16_t)MEM16(player + PLAYER_HP);
    hit();
    if ((int16_t)MEM16(player + PLAYER_HP) < hp)    /* not if it healed */
        MEM16(player + PLAYER_HP) = (uint16_t)hp;
    MEM32(player + PLAYER_FLAGS) &= ~PLAYER_DEAD;
}

static void hit_technique(void) { take_hit(sub_00202230); }
static void hit_attack(void)    { take_hit(sub_002A7CC0); }
static void hit_attack2(void)   { take_hit(sub_002A87C0); }
static void hit_poison(void)    { take_hit(sub_002002E0); }

/* ── Test cheats: warp, EXP, items ─────────────────────────── */

/*
 * RECOMP_CHEAT_LIVE=<file>: each line appended to the file is done as soon as it
 * is read, by the game's own code, so the result is what play would give:
 *
 *   warp <floor>    go to a floor of the episode being played (notes/plan.md),
 *                   through the handler of the network command that does it (6x94)
 *   exp <amount>    add EXP (TObjPlayer::add_actor_exp); the player's next update
 *                   levels up as far as it reaches, stats and all
 *   item <hex>      put an item in the inventory: up to 16 bytes, its 12 bytes of
 *                   data and then the 4 of its second word (6x2B). Not Meseta
 *   meseta <amount> set the Meseta carried
 *   techs           learn every technique the class can, at its highest level
 *
 * Run from the player's update, so the game is in an area and on the main thread.
 */
extern void sub_001F8990(void);     /* TObjPlayer +0x04: update */
extern void sub_00201350(void);     /* TObjPlayer +0x30: add_actor_exp */
extern void sub_001E7C90(void);     /* 6x94: warp to a floor */
extern void sub_001FB380(void);     /* 6x2B: create an item in an inventory */

#define LOCAL_SLOT      0x00724660u /* this console's first player... */
#define PLAYER_SLOTS    0x006322BCu /* ...as an index into these 12 pointers */
#define ONLINE          0x00723F68u /* 6x2B refuses this console's players unless set */
#define PLAYER_STATS    0x2B4       /* the player's stat block: level index, EXP, then */
#define STATS_MESETA    0x20        /* ...Meseta */
#define PLAYER_TECHS    0x480       /* 19 technique levels less one, 0xFF unlearned... */
#define PLAYER_TECH_CAP 0x494       /* ...and the class's highest, 0xFF for none */
#define TECH_COUNT      19
#define TECH_RYUKER     14          /* one level only */
#define TECH_REVERSER   17
#define FLOOR_COUNT     18

/* ── Active gameplay session tracking ──────────────────────── */

#define AREA_LOADING    0x0072457Cu /* non-zero while loading/warping between areas */

/* Keep in-session set for ~0.5 s at 30 fps across area transitions or brief
 * cutscenes where the player slot pointers may momentarily clear. */
#define SESSION_END_FRAMES 15

static volatile LONG s_in_session;
static int s_no_player_frames;

static int has_active_player(void)
{
    uint32_t i;

    for (i = 0; i < 12; i++)
        if (MEM32(PLAYER_SLOTS + i * 4u) != 0)
            return 1;
    return 0;
}

static void update_session_state(void)
{
    if (has_active_player()) {
        s_no_player_frames = 0;
        InterlockedExchange(&s_in_session, 1);
    } else if (InterlockedCompareExchange(&s_in_session, 0, 0) != 0) {
        if (MEM32(AREA_LOADING) != 0) {
            s_no_player_frames = 0;
        } else if (++s_no_player_frames >= SESSION_END_FRAMES) {
            s_no_player_frames = 0;
            InterlockedExchange(&s_in_session, 0);
        }
    }
}

int pso_in_session(void)
{
    return InterlockedCompareExchange(&s_in_session, 0, 0) != 0;
}

/* The next complete line of the file, or 0. Looks about twice a second. */
static int next_cheat(char *line, int size)
{
    static const char *path;
    static int checked, wait;
    static long consumed;
    int got = 0;
    FILE *f;

    if (!checked) {
        checked = 1;
        path = getenv("RECOMP_CHEAT_LIVE");
        f = path && *path ? fopen(path, "rb") : NULL;
        if (f) {            /* skip what an earlier run left in it */
            fseek(f, 0, SEEK_END);
            consumed = ftell(f);
            fclose(f);
        }
    }
    if (!path || !*path || --wait > 0)
        return 0;
    f = fopen(path, "rb");
    if (!f)
        return 0;
    if (fseek(f, consumed, SEEK_SET) == 0 && fgets(line, size, f) && strchr(line, '\n')) {
        consumed = ftell(f);
        got = 1;
    }
    fclose(f);
    wait = got ? 1 : 15;    /* several lines go one per update */
    return got;
}

/* Call a game function with one stack argument, as its callers do. */
static void call_with(recomp_func_t fn, uint32_t arg)
{
    uint32_t sp = g_esp;

    MEM32(sp - 4) = arg;
    g_esp = sp - 8;                             /* and a return address */
    MEM32(g_esp) = 0;
    fn();
    g_esp = sp;
}

static void cheat_warp(int floor)
{
    uint32_t cmd = g_esp - 0x40;                /* below anything call_with uses */

    if (floor < 0 || floor >= FLOOR_COUNT)
        return;
    MEM32(cmd) = 0x0294;                        /* the command: number, size in words */
    MEM32(cmd + 4) = (uint32_t)floor;
    call_with(sub_001E7C90, cmd);
}

static void cheat_item(uint32_t slot, const char *hex)
{
    static uint32_t next_id = 0x00F00000;       /* clear of the game's own */
    uint32_t cmd = g_esp - 0x40, online = MEM32(ONLINE);
    unsigned v;
    int n = 0, used;

    for (int i = 0; i < 0x1C; i += 4)
        MEM32(cmd + i) = 0;
    MEM8(cmd) = 0x2B;                           /* number, size in words, client */
    MEM8(cmd + 1) = 7;
    MEM16(cmd + 2) = (uint16_t)slot;
    while (n < 16 && sscanf(hex, " %2x%n", &v, &used) == 1) {
        MEM8(cmd + 4 + (n < 12 ? n : n + 4)) = (uint8_t)v;   /* the ID sits between */
        hex += used;
        n++;
    }
    MEM32(cmd + 4 + 12) = next_id++;
    MEM8(cmd + 0x18) = 2;                       /* as the game sends it */
    MEM32(ONLINE) = 1;
    call_with(sub_001FB380, cmd);
    MEM32(ONLINE) = online;
}

static void player_update(void)
{
    uint32_t player = g_ecx, slot = MEM32(LOCAL_SLOT);
    char line[96], word[8];
    int value, used;

    sub_001F8990();
    if (slot >= 12 || MEM32(PLAYER_SLOTS + slot * 4) != player || !next_cheat(line, sizeof line))
        return;
    fprintf(stderr, "[CHEAT] %s", line);
    fflush(stderr);
    if (sscanf(line, "%7s %n", word, &used) != 1)
        return;
    if (strcmp(word, "warp") == 0 && sscanf(line + used, "%d", &value) == 1) {
        cheat_warp(value);
    } else if (strcmp(word, "exp") == 0 && sscanf(line + used, "%d", &value) == 1) {
        g_ecx = player;
        call_with(sub_00201350, (uint32_t)value);
    } else if (strcmp(word, "item") == 0) {
        cheat_item(slot, line + used);
    } else if (strcmp(word, "meseta") == 0 && sscanf(line + used, "%d", &value) == 1 && value >= 0) {
        MEM32(MEM32(player + PLAYER_STATS) + STATS_MESETA) = (uint32_t)(value < 999999 ? value : 999999);
    } else if (strcmp(word, "techs") == 0) {
        for (int i = 0; i < TECH_COUNT; i++) {
            uint8_t cap = MEM8(player + PLAYER_TECH_CAP + i);
            if (cap != 0xFF)
                MEM8(player + PLAYER_TECHS + i) = (i == TECH_RYUKER || i == TECH_REVERSER) ? 0 : cap;
        }
    }
}

/* ── Widescreen (Hor+ 3D projection + centered 4:3 UI/HUD) ── */

extern void sub_0039EAC0(void); /* D3DDevice_SetTransform(state, mat_va) */
extern void sub_002FDA60(void); /* rebuild cached 0x589A70 matrix */
extern void sub_0039F940(void); /* D3DDevice_SetScissors(count, excl, pRects) */
extern void sub_0039FAE0(void); /* D3DDevice_SetScreenSpaceOffset(fx, fy) */

extern void sub_002F86A0_gen(void);
extern void sub_002F8530_gen(void);
extern void sub_002F88B0_gen(void);
extern void sub_002F8960_gen(void);
extern void sub_0039E010_gen(void);
extern void sub_0039CFD0_gen(void);
extern void sub_002F5DE0_gen(void);

static float    s_ws_base_proj11 = 0.0f;
static float    s_ws_applied_proj_r = 1.0f;
static int      s_ws_proj_main_rt = 0;
static uint32_t s_ws_cur_fvf = 0;

/* HUD at the screen's edges (pso.ini [Display] HudEdges): while one of the
 * gameplay HUD's windows draws, its 2D is squeezed towards the edge it keeps
 * to instead of the middle, so its margin to that edge stays what it was at
 * 4:3. -1 left edge, 0 the middle (menus and everything else), 1 right edge. */
static int s_ws_hud_side = 0;

static float ws_ratio(void)
{
    float r = guest_frame_get_aspect() / (4.0f / 3.0f);
    return r > 1.001f ? r : 1.0f;
}

static int ws_is_main_rt(void)
{
    uint32_t rt = MEM32(0x589020);
    return !rt || ZX16(MEM16(rt + 8)) == 480u;
}

typedef struct {
    uint32_t eax, ecx, edx, ebx, esi, edi, ebp, seh_ebp;
} WsSavedRegs;

static void ws_save_regs(WsSavedRegs *s)
{
    s->eax = g_eax;
    s->ecx = g_ecx;
    s->edx = g_edx;
    s->ebx = g_ebx;
    s->esi = g_esi;
    s->edi = g_edi;
    s->ebp = g_ebp;
    s->seh_ebp = g_seh_ebp;
}

static void ws_restore_regs(const WsSavedRegs *s)
{
    g_eax = s->eax;
    g_ecx = s->ecx;
    g_edx = s->edx;
    g_ebx = s->ebx;
    g_esi = s->esi;
    g_edi = s->edi;
    g_ebp = s->ebp;
    g_seh_ebp = s->seh_ebp;
}

static void ws_call_set_proj_and_cache(void)
{
    WsSavedRegs s;
    ws_save_regs(&s);
    PUSH32(g_esp, 0x589158u);
    PUSH32(g_esp, 1u);
    PUSH32(g_esp, 0u);
    sub_0039EAC0();
    PUSH32(g_esp, 0u);
    sub_002FDA60();
    ws_restore_regs(&s);
}

static void ws_sync_proj_live(float r)
{
    if (s_ws_proj_main_rt && s_ws_base_proj11 != 0.0f && fabsf(r - s_ws_applied_proj_r) > 0.0005f) {
        WsSavedRegs s;
        MEMF(0x589158) = s_ws_base_proj11 / r;
        MEMF(0x589060) = s_ws_base_proj11 / r;
        s_ws_applied_proj_r = r;
        ws_save_regs(&s);
        PUSH32(g_esp, 0u);
        sub_002FDA60();
        ws_restore_regs(&s);
    }
}

void sub_002F86A0(void)
{
    float r;
    sub_002F86A0_gen();
    s_ws_proj_main_rt = ws_is_main_rt();
    s_ws_base_proj11 = MEMF(0x589158);
    r = ws_ratio();
    if (r > 1.001f && s_ws_proj_main_rt && s_ws_base_proj11 != 0.0f) {
        MEMF(0x589158) = s_ws_base_proj11 / r;
        MEMF(0x589060) = s_ws_base_proj11 / r;
        s_ws_applied_proj_r = r;
        ws_call_set_proj_and_cache();
    } else {
        s_ws_applied_proj_r = 1.0f;
    }
}

/* Where an object's view test calls the projection (directly or through
 * sub_002F8830): the decomp's update_object_view_visibility and its kin project
 * a point at the object's edge and drop the object when it lands left of 0 or
 * right of 640. With the 4:3 projection that was the 4:3 edge, and objects
 * vanished in the wider view; these get the widened projection instead. */
static const uint32_t s_ws_view_test_sites[] = {
    0x000A8785, 0x000A87D9, 0x000B7A93, 0x000B7AD7, 0x001569D4, 0x00156A2B, 0x00156B34,
    0x00156B89, 0x00173826, 0x00173875, 0x001CAFDC, 0x001CB02F, 0x001CB3EB, 0x001CB43D,
    0x001D5373, 0x001D53C6, 0x001D97F8, 0x001DD60C, 0x001DD665, 0x002D2E2C, 0x002D2E83,
};

static int ws_is_view_test(void)
{
    uint32_t ret = MEM32(g_esp), i;
    if (ret == 0x002F883Bu)
        ret = MEM32(g_esp + 4);
    for (i = 0; i < sizeof s_ws_view_test_sites / sizeof s_ws_view_test_sites[0]; i++)
        if (ret == s_ws_view_test_sites[i])
            return 1;
    return 0;
}

void sub_002F8530(void)
{
    if (s_ws_proj_main_rt && s_ws_applied_proj_r > 1.001f && s_ws_base_proj11 != 0.0f
            && !ws_is_view_test()) {
        float cur = MEMF(0x589158);
        MEMF(0x589158) = s_ws_base_proj11;
        sub_002F8530_gen();
        MEMF(0x589158) = cur;
    } else {
        sub_002F8530_gen();
    }
}

/* Object draw distance (pso.ini [Graphics] DrawDistance, pass 87): a local
 * switch, only this screen's picture. Every enemy, box and other object draws
 * only while its view test passes: in front of the camera, inside the screen's
 * edges, and no deeper than a far depth its render passes in (mostly 400; 300
 * to 800 by class). The base tests are TObjBase::update_object_view_visibility
 * (far, radius) and classify_actor_view_detail (near, far, radius); five
 * classes have copies of their own. Boxes and laser fences also fade out past
 * a distance from the camera (CameraDistanceFade, 300 for boxes). These scale
 * the far depths and the fade distance; the near depth of the detail test (the
 * model's detail level) stays. The results gate drawing, not AI or spawning.
 * RECOMP_DRAW_DISTANCE_LIVE=<file> (tests): its first number overrides the
 * setting, read every 0.2 s, so pictures can be compared from one spot. */
extern void sub_002D2D50_gen(void);  /* TObjBase::update_object_view_visibility */
extern void sub_00156A50_gen(void);  /* TObjBase::classify_actor_view_detail */
extern void sub_001568F0_gen(void);  /* class copies: (far, radius) */
extern void sub_001CAF60_gen(void);
extern void sub_001D5290_gen(void);
extern void sub_001DD530_gen(void);
extern void sub_001CB360_gen(void);  /* class copy: (near, far, radius) */
extern void sub_001A3DD0_gen(void);  /* CameraDistanceFade::update_visibility */

static float draw_distance(void)
{
    static int init;
    static const char *live;
    static float live_k;
    static uint64_t next;

    if (!init) {
        live = getenv("RECOMP_DRAW_DISTANCE_LIVE");
        init = 1;
    }
    if (live) {
        uint64_t now = xbox_HostNowNs();
        if (now >= next) {
            FILE *f = fopen(live, "r");
            char b[16] = { 0 };
            next = now + 200000000ull;
            live_k = 0.0f;
            if (f) {
                if (fgets(b, sizeof b, f))
                    live_k = (float)atof(b);
                fclose(f);
            }
        }
        if (live_k >= 1.0f)
            return live_k;
    }
    return guest_frame_get_draw_distance();
}

static void draw_distance_call(recomp_func_t gen, uint32_t far_arg)
{
    float k = draw_distance();
    if (k > 1.0f)
        MEMF(g_esp + far_arg) *= k;     /* the caller's pushed copy, popped by the test */
    gen();
}

void sub_002D2D50(void) { draw_distance_call(sub_002D2D50_gen, 4); }
void sub_001568F0(void) { draw_distance_call(sub_001568F0_gen, 4); }
void sub_001CAF60(void) { draw_distance_call(sub_001CAF60_gen, 4); }
void sub_001D5290(void) { draw_distance_call(sub_001D5290_gen, 4); }
void sub_001DD530(void) { draw_distance_call(sub_001DD530_gen, 4); }
void sub_00156A50(void) { draw_distance_call(sub_00156A50_gen, 8); }
void sub_001CB360(void) { draw_distance_call(sub_001CB360_gen, 8); }

void sub_001A3DD0(void)
{
    float k = draw_distance();
    uint32_t fade = g_ecx;
    float d;

    if (k <= 1.0f) {
        sub_001A3DD0_gen();
        return;
    }
    d = MEMF(fade + 0x1C);
    MEMF(fade + 0x1C) = d * k;
    sub_001A3DD0_gen();
    MEMF(fade + 0x1C) = d;
}

static void ws_set_3d_viewport_rect(int clamped)
{
    float r = ws_ratio();
    uint32_t obj = g_ecx;
    int32_t x = SMEM32(obj + 0x00);
    int32_t y = SMEM32(obj + 0x04);
    int32_t w = SMEM32(obj + 0x08);
    int32_t h = SMEM32(obj + 0x0C);
    int32_t off_x = SMEM32(obj + 0x10);
    int32_t off_y = SMEM32(obj + 0x14);
    int32_t left = x - off_x;
    int32_t top = y - off_y;
    int32_t right = left + w;
    int32_t bottom = top + h;
    int32_t l2, r2;
    float fx, fy, edge = 320.0f + 320.0f * (float)s_ws_hud_side;
    uint32_t rva;
    WsSavedRegs s;

    ws_sync_proj_live(r);

    if (r <= 1.001f || !ws_is_main_rt()
            || (left <= 0 && right >= 640 && off_x == 0)
            || (MEM32(0x53C5F8) > 1 && ((left <= 0 && right == 320) || (left == 320 && right >= 640)))) {
        if (clamped)
            sub_002F88B0_gen();
        else
            sub_002F8960_gen();
        return;
    }

    if (clamped) {
        if (left < 0) left = 0;
        if (top < 0) top = 0;
        if (right > 640) right = 640;
        if (bottom > 480) bottom = 480;
    }
    l2 = (int32_t)lrintf(edge + ((float)left - edge) / r);
    r2 = (int32_t)lrintf(edge + ((float)right - edge) / r);
    if (clamped) {
        if (l2 < 0) l2 = 0;
        if (l2 > 640) l2 = 640;
        if (r2 < l2) r2 = l2;
        if (r2 > 640) r2 = 640;
    }
    /* The widened projection puts the view's 3D around the middle (320); the
     * offset moves it to where the rect went. */
    fx = MEMF(0x48C0C4) - (float)off_x / r + (edge - 320.0f) * (1.0f - 1.0f / r);
    fy = MEMF(0x48C0C4) - (float)off_y;

    ws_save_regs(&s);
    g_esp -= 16;
    rva = g_esp;
    SMEM32(rva + 0x0) = l2;
    SMEM32(rva + 0x4) = top;
    SMEM32(rva + 0x8) = r2;
    SMEM32(rva + 0xC) = bottom;

    PUSH32(g_esp, rva);
    PUSH32(g_esp, 0u);
    PUSH32(g_esp, 1u);
    PUSH32(g_esp, 0u);
    sub_0039F940();

    g_esp -= 8;
    MEMF(g_esp) = fx;
    MEMF(g_esp + 4) = fy;
    PUSH32(g_esp, 0u);
    sub_0039FAE0();

    PUSH32(g_esp, 0x589158u);
    PUSH32(g_esp, 1u);
    PUSH32(g_esp, 0u);
    sub_0039EAC0();

    g_esp += 16;
    ws_restore_regs(&s);
    g_esp += 4;
}

void sub_002F88B0(void)
{
    ws_set_3d_viewport_rect(1);
}

void sub_002F8960(void)
{
    ws_set_3d_viewport_rect(0);
}

/* Where 2D x is squeezed towards: the middle of the viewport, or the edge
 * the HUD window being drawn keeps to. */
static float ws_squeeze_x(float sx, float ox)
{
    float left = 0.0f, width = 640.0f;
    if (sx > 0.01f && sx <= 1.01f) {
        left = ox;
        width = 640.0f * sx;
    }
    return left + width * 0.5f * (float)(1 + s_ws_hud_side);
}

/* Which side a window keeps to with the HUD at the edges: the local player's
 * status (HP and TP, level) and the name and information line under it, the
 * target's name window (bottom left), the party's status windows, and the
 * action palette. TWindowCtrl (0x724914): players[12] at +0x48, each a
 * TWindowCtrlPlayer with main_menu +0x28, message_information +0x2C,
 * simple_status +0x30, action_palette +0x34, lock_on_window +0x38; party
 * status windows[3] at +0x78. The field menu is drawn around the status
 * window and moves the information line next to it, so while a local
 * player's menu (TWindowMainMenu flags +0x4C bit 0) is open the left side
 * stays in the middle with the menu. Split screen stays as it was. */
static int ws_hud_side_of(uint32_t obj)
{
    uint32_t ctrl = MEM32(0x724914), p, m, i;
    int menu = 0, side = 0;

    if (!ctrl || ws_ratio() <= 1.001f || !guest_frame_get_hud_edges() || MEM32(0x53C5F8) > 1)
        return 0;
    for (i = 0; i < 12; i++) {
        if ((p = MEM32(ctrl + 0x48 + i * 4)) == 0)
            continue;
        if ((m = MEM32(p + 0x28)) != 0 && (MEM32(m + 0x4C) & 1))
            menu = 1;
        if (obj == MEM32(p + 0x2C) || obj == MEM32(p + 0x30) || obj == MEM32(p + 0x38))
            side = -1;
        else if (obj == MEM32(p + 0x34))
            return 1;
    }
    for (i = 0; i < 3; i++)
        if (obj == MEM32(ctrl + 0x78 + i * 4))
            side = -1;
    return menu ? 0 : side;
}

extern void sub_00278530(void); /* TWindowStatus::render */
extern void sub_00271420(void); /* TWindowMessageInfomation::render */
extern void sub_00274110(void); /* TWindowPartyStatus::render */
extern void sub_0026AC50(void); /* TWindowLockOn::render */
extern void sub_00253370(void); /* TWindowActionPalette::render */
extern void sub_002DFD90(void); /* TRaderMapCore::render: the radar */

static void ws_hud_render(recomp_func_t render, int side)
{
    int prev = s_ws_hud_side;
    s_ws_hud_side = side;
    render();
    s_ws_hud_side = prev;
}

static void hud_status_render(void)  { ws_hud_render(sub_00278530, ws_hud_side_of(g_ecx)); }
static void hud_info_render(void)    { ws_hud_render(sub_00271420, ws_hud_side_of(g_ecx)); }
static void hud_party_render(void)   { ws_hud_render(sub_00274110, ws_hud_side_of(g_ecx)); }
static void hud_target_render(void)  { ws_hud_render(sub_0026AC50, ws_hud_side_of(g_ecx)); }
static void hud_palette_render(void) { ws_hud_render(sub_00253370, ws_hud_side_of(g_ecx)); }
static void hud_radar_render(void)
{
    ws_hud_render(sub_002DFD90, ws_ratio() > 1.001f && guest_frame_get_hud_edges() && MEM32(0x53C5F8) <= 1);
}

void sub_0039E010(void)
{
    s_ws_cur_fvf = MEM32(g_esp + 4);
    sub_0039E010_gen();
}

void sub_0039CFD0(void)
{
    float r = ws_ratio();
    uint32_t vertCount = MEM32(g_esp + 8);
    uint32_t pVerts = MEM32(g_esp + 12);
    uint32_t stride = MEM32(g_esp + 16);

    if (r > 1.001f && ws_is_main_rt() && (s_ws_cur_fvf == 0x44u || s_ws_cur_fvf == 0x144u)
            && vertCount >= 2 && vertCount <= 4096 && stride >= 16 && pVerts != 0) {
        float min_x = MEMF(pVerts), max_x = min_x;
        float min_y = MEMF(pVerts + 4), max_y = min_y;
        uint32_t i;
        for (i = 1; i < vertCount; i++) {
            float vx = MEMF(pVerts + i * stride);
            float vy = MEMF(pVerts + i * stride + 4);
            if (vx < min_x) min_x = vx;
            if (vx > max_x) max_x = vx;
            if (vy < min_y) min_y = vy;
            if (vy > max_y) max_y = vy;
        }
        if (s_ws_cur_fvf == 0x44u && min_x <= 2.0f && max_x >= 638.0f && min_y <= 2.0f && max_y >= 478.0f) {
            sub_0039CFD0_gen();
            return;
        }
        {
            float stack_x[256];
            float *orig_x = vertCount <= 256 ? stack_x : (float *)malloc((size_t)vertCount * sizeof(float));
            if (orig_x) {
                float sx = MEMF(0x589050), ox = MEMF(0x589048);
                float vp_cx = ws_squeeze_x(sx, ox);
                for (i = 0; i < vertCount; i++) {
                    orig_x[i] = MEMF(pVerts + i * stride);
                    MEMF(pVerts + i * stride) = vp_cx + (orig_x[i] - vp_cx) / r;
                }
                sub_0039CFD0_gen();
                for (i = 0; i < vertCount; i++)
                    MEMF(pVerts + i * stride) = orig_x[i];
                if (orig_x != stack_x)
                    free(orig_x);
                return;
            }
        }
    }
    sub_0039CFD0_gen();
}

void sub_002F5DE0(void)
{
    float r = ws_ratio();
    uint32_t arg0 = MEM32(g_esp + 4);
    int32_t count = (int32_t)MEM32(g_esp + 8);

    if (r > 1.001f && ws_is_main_rt() && arg0 != 0 && count >= 3 && count <= 4096) {
        uint32_t xy_ptr = MEM32(arg0);
        if (xy_ptr != 0) {
            float sx = MEMF(0x589050), ox = MEMF(0x589048);
            float sy = MEMF(0x589054), oy = MEMF(0x58904C);
            float min_x = MEMF(xy_ptr) * sx + ox, max_x = min_x;
            float min_y = MEMF(xy_ptr + 4) * sy + oy, max_y = min_y;
            int32_t i;
            for (i = 1; i < count; i++) {
                float vx = MEMF(xy_ptr + (uint32_t)i * 8u) * sx + ox;
                float vy = MEMF(xy_ptr + (uint32_t)i * 8u + 4u) * sy + oy;
                if (vx < min_x) min_x = vx;
                if (vx > max_x) max_x = vx;
                if (vy < min_y) min_y = vy;
                if (vy > max_y) max_y = vy;
            }
            if (min_x <= 2.0f && max_x >= 638.0f && min_y <= 2.0f && max_y >= 478.0f) {
                sub_002F5DE0_gen();
                return;
            }
            {
                float vp_cx = ws_squeeze_x(sx, ox);
                MEMF(0x589050) = sx / r;
                MEMF(0x589048) = vp_cx + (ox - vp_cx) / r;
                sub_002F5DE0_gen();
                MEMF(0x589050) = sx;
                MEMF(0x589048) = ox;
                return;
            }
        }
    }
    sub_002F5DE0_gen();
}

/* ── Manual function overrides ─────────────────────────────── */

/*
 * Return a function pointer to override the given Xbox VA, or NULL
 * to fall through to the auto-generated dispatch table.
 *
 * This is called on every indirect call (RECOMP_ICALL) and every
 * direct call through the dispatch table, so keep it fast. A chain
 * of if-statements on uint32_t compiles to a simple comparison
 * sequence; for large override tables, consider a sorted array
 * with binary search.
 *
 * Examples of common override patterns:
 *
 *   // Trace wrapper: log entry/exit around the generated function
 *   extern void sub_00012345(void);
 *   static void traced_sub_00012345(void) {
 *       fprintf(stderr, "[TRACE] sub_00012345 entered, eax=0x%08X\n", g_eax);
 *       sub_00012345();
 *       fprintf(stderr, "[TRACE] sub_00012345 returned, eax=0x%08X\n", g_eax);
 *   }
 *
 *   // Stub: skip a function entirely (return 0 in eax)
 *   static void stub_00067890(void) {
 *       g_eax = 0;
 *   }
 *
 *   // Fix: replace a broken lifted function with correct C
 *   static void fixed_sub_000ABCDE(void) {
 *       // Read arguments from stack/registers per calling convention
 *       uint32_t arg1 = g_ecx;
 *       uint32_t arg2 = MEM32(g_esp + 4);
 *       // ... correct implementation ...
 *       g_eax = result;
 *   }
 */
recomp_func_t recomp_lookup_manual(uint32_t xbox_va)
{
    switch (xbox_va) {
    case 0x00342640: return cri_lock;
    case 0x00342680: return cri_unlock;
    case 0x00342450: return cri_tick_adxt;
    case 0x00342460: return cri_tick_server;
    case 0x003426B0: return cri_wait_frame;
    case KERNEL_KE_WAIT_SINGLE: return ke_wait_single;
    case 0x00202230: return hit_technique;
    case 0x002A7CC0: return hit_attack;
    case 0x002A87C0: return hit_attack2;
    case 0x002002E0: return hit_poison;
    case 0x001F8990: return player_update;
    case 0x00268230:                    /* the chat and on-screen keyboards */
    case 0x002682B0:
    case 0x00268EC0: return text_input_lookup(xbox_va);
    case 0x00278530: return hud_status_render;      /* the HUD at the screen's edges */
    case 0x00271420: return hud_info_render;
    case 0x00274110: return hud_party_render;
    case 0x0026AC50: return hud_target_render;
    case 0x00253370: return hud_palette_render;
    case 0x002DFD90: return hud_radar_render;
    }
    return (recomp_func_t)0;
}

/* ── ICALL failure logging ─────────────────────────────────── */

/*
 * Called when RECOMP_ICALL cannot resolve a target address.
 * This usually means one of:
 *   - A vtable dispatch to an address not in the dispatch table
 *   - A function pointer loaded from uninitialized or corrupt memory
 *   - A kernel thunk address that the bridge doesn't handle
 *
 * During early bring-up you will see many of these. Most are harmless
 * (the ICALL macro pops the dummy return address and continues).
 * Focus on the ones that cause crashes or incorrect behavior.
 */
void recomp_icall_fail_log(uint32_t va)
{
    fprintf(stderr, "[ICALL] Failed to resolve VA 0x%08X (total calls: %llu)\n",
            va, (unsigned long long)g_icall_count);

    /* Dump last 16 call targets from the ring buffer */
    fprintf(stderr, "  Recent ICALL targets:\n");
    for (int i = 0; i < 16; i++) {
        int idx = (g_icall_trace_idx - 16 + i) & 15;
        if (g_icall_trace[idx])
            fprintf(stderr, "    [%2d] 0x%08X\n", i, g_icall_trace[idx]);
    }
    fflush(stderr);
}

/* An indirect call whose target is not code: a null or wild function pointer.
 *
 * Skipping these is right -- calling a data address is worse -- but skipping
 * them *silently* is not. They almost always arrive inside a loop, so the
 * symptom is a hang with no output rather than a diagnosable null vtable call.
 *
 * Rate-limited per address: a spin can produce millions of these, and the
 * useful information is which addresses occur, not how often.
 */
void recomp_icall_not_code_log(uint32_t va)
{
    enum { SLOTS = 16 };
    static uint32_t seen[SLOTS];
    static uint64_t hits[SLOTS];
    static int count;
    int i;

    for (i = 0; i < count; i++)
        if (seen[i] == va)
            break;
    if (i == count) {
        if (count == SLOTS)
            return;
        seen[count] = va;
        hits[count] = 0;
        count++;
    }
    hits[i]++;
    /* Report at 1, 10, 100, 1000 ... rather than once. A single line says a
     * wild pointer was skipped; the progression says it is being skipped in a
     * loop, which is the difference between a curiosity and the reason the
     * title is hung. */
    {
        uint64_t n = hits[i];
        while (n >= 10 && n % 10 == 0)
            n /= 10;
        if (n != 1)
            return;
    }
    fprintf(stderr, "[ICALL] target 0x%08X is not code -- skipped %llu time(s) "
                    "(null or wild function pointer, at call #%llu)\n",
            va, (unsigned long long)hits[i],
            (unsigned long long)g_icall_count);
    fflush(stderr);
}

/* ── Untranslated instructions ───────────────────────────────────────────
 *
 * The lifter emits RECOMP_UNIMPL(text, va) at every instruction it has no
 * translation for, in place of the bare comment it used to leave. The
 * instruction is still a no-op; this only stops the omission being silent.
 * RECOMP_UNIMPL_TRAP=1 aborts at the first hit, at the guest address of the
 * cause rather than wherever the damage surfaces. */
#include <stdlib.h>

void recomp_unimpl(const char *text, uint32_t va)
{
    static int printed;
    const char *trap = getenv("RECOMP_UNIMPL_TRAP");
    int stop = trap && *trap && *trap != '0';

    if (printed < 50 || stop) {
        printed++;
        fprintf(stderr,
                "[UNIMPL] untranslated instruction REACHED: `%s` at 0x%08X"
                " (a no-op; set RECOMP_UNIMPL_TRAP=1 to stop here)\n",
                text, va);
        fflush(stderr);
    }
    if (stop) abort();
}
