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
#include "platform/xbox_winnt.h"     /* SRWLOCK: windows.h, or the SDK's */
#include "platform/win32_compat.h"  /* POSIX version of it */
#include "gen/recomp_types.h"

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

static void cri_acquire(void)
{
    if (t_cri_depth++ == 0)
        AcquireSRWLockExclusive(&s_cri_lock);
}

static void cri_release(void)
{
    if (t_cri_depth > 0 && --t_cri_depth == 0)
        ReleaseSRWLockExclusive(&s_cri_lock);
}

static void cri_lock(void)        { cri_acquire(); sub_00342640(); }
static void cri_unlock(void)      { sub_00342680(); cri_release(); }
static void cri_tick_adxt(void)   { cri_acquire(); sub_00342450(); cri_release(); }
static void cri_tick_server(void) { cri_acquire(); sub_00342460(); cri_release(); }

/* The frame thread may need the lock to finish, so let go of it meanwhile. */
static void cri_wait_frame(void)
{
    int depth = t_cri_depth;

    if (depth) {
        t_cri_depth = 0;
        ReleaseSRWLockExclusive(&s_cri_lock);
    }
    sub_003426B0();
    if (depth) {
        AcquireSRWLockExclusive(&s_cri_lock);
        t_cri_depth = depth;
    }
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
void sub_003444D0(void) { cri_acquire(); sub_003444D0_gen(); }
void sub_003444F0(void) { sub_003444F0_gen(); cri_release(); }

/* ADXF_ReadNw32: start loading a file. It stores the buffer handle (adxf+8)
 * last. If the tick finished the load before that, the handle was never cleared,
 * the next load was refused, and its status still said "done" from this one.
 * PSO loads a file's last partial sector separately, so it got a file without
 * its tail and crashed in 0x0016C320 or 0x003138C3. */
void sub_003415D0(void) { cri_acquire(); sub_003415D0_gen(); cri_release(); }

/* ADXF_GetStat: is the load done? The tick (0x00341860) writes the status before
 * it moves the file position on, so only read it between ticks. */
void sub_00341A70(void) { cri_acquire(); sub_00341A70_gen(); cri_release(); }

/* ADXF_GetPtStat: go on loading an archive's index. After starting to read the
 * next block it returns the file's status as its own. If the tick finished that
 * read first, the status is "done", which the caller takes for the whole index:
 * it stops asking, the loader stays busy, and every later archive fails to open. */
void sub_00341E30(void) { cri_acquire(); sub_00341E30_gen(); cri_release(); }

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
