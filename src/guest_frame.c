/**
 * PSO's finished frames, kept for our own window (frontend/window_win32.cpp).
 *
 * This stands in for the SDK's framebuffer window. The kernel and the
 * pushbuffer executor report frames through the xbox_FramebufferWindow*
 * functions, and since these are linked first, the SDK's fb_present.c is left
 * out of the program. The conversion and the video overlay are that file's
 * (xboxrecomp, MIT), without its diagnostics: RECOMP_FB_VA, RECOMP_FB_DUMP and
 * RECOMP_CLOSE_KEEPS_RUNNING do nothing here. RECOMP_FB_DUMP_FLIPS still works,
 * being the executor's.
 */

#include <windows.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv2a/nv2a_mmio_hook.h"
#include "video/pvideo_scanout.h"
#include "video/video_player.h"

#include "guest_frame.h"

#define FB_W 640u
#define FB_H 480u

extern ptrdiff_t xbox_GetMemoryOffset(void);
extern uint32_t xbox_VblankCount(void);

/* Copied once, at the flip, so the window never reads memory the game is
 * already drawing the next frame into. The lock covers the copy out too. */
static uint32_t      s_frame[FB_W * FB_H];
static SRWLOCK       s_lock = SRWLOCK_INIT;
static uint32_t      s_next[FB_W * FB_H];    /* finished, waiting for its vblank */
static uint32_t      s_next_vblank;
static int           s_pending;
static int           s_have;
static volatile LONG s_on;

static uint32_t      s_aa_rows = 1;     /* rows per shown row: 2 for 2x2 AA */
static wchar_t       s_title[48] = L"Phantasy Star Online";
static volatile LONG s_flips, s_draws;

void guest_frame_enable(void)
{
    InterlockedExchange(&s_on, 1);
}

/* ── Called by the SDK ─────────────────────────────────────── */

/* The window is open already, and shows only finished frames. */
void xbox_FramebufferWindowStart(void)
{
}

void xbox_FramebufferWindowSet(uint32_t fb_va, uint32_t pitch)
{
    (void)fb_va;
    (void)pitch;
}

void xbox_FramebufferWindowSetAA(uint32_t sy)
{
    s_aa_rows = sy ? sy : 1;
}

void xbox_FramebufferWindowSetTitle(const uint16_t *name, int max_chars)
{
    int i;
    for (i = 0; i < max_chars && i < 47 && name[i]; i++)
        s_title[i] = (wchar_t)name[i];
    if (i)
        s_title[i] = 0;
}

void xbox_FramebufferWindowFrameStats(uint32_t draws)
{
    InterlockedIncrement(&s_flips);
    InterlockedExchange(&s_draws, (LONG)draws);
}

/* Show the finished frame once a vblank has passed since it was finished, as
 * the console does. Frames finish a few ms earlier or later each time; shown
 * at once, that made some stay up a refresh too long and the next too short.
 * Called with s_lock held. */
static void latch(void)
{
    if (!s_pending || xbox_VblankCount() == s_next_vblank)
        return;
    memcpy(s_frame, s_next, sizeof s_frame);
    s_have = 1;
    s_pending = 0;
}

void xbox_FramebufferWindowPresent(uint32_t fb_va, uint32_t pitch)
{
    const uint8_t *src;
    uint32_t bpp, x, y;

    if (!s_on || !fb_va || !pitch)
        return;
    bpp = pitch / FB_W;
    src = (const uint8_t *)((uintptr_t)fb_va + xbox_GetMemoryOffset());
    AcquireSRWLockExclusive(&s_lock);
    latch();                    /* one the window hasn't picked up yet */
    for (y = 0; y < FB_H; y++) {
        const uint8_t *row = src + (size_t)y * pitch * (bpp == 8 ? s_aa_rows : 1);
        uint32_t *dst = s_next + (size_t)y * FB_W;

        if (bpp == 4) {
            memcpy(dst, row, FB_W * 4);
        } else if (bpp == 8) {              /* 2x-wide AA: every other pixel */
            const uint32_t *p = (const uint32_t *)row;
            for (x = 0; x < FB_W; x++)
                dst[x] = p[x * 2];
        } else if (bpp == 2) {              /* 5:6:5 */
            const uint16_t *p = (const uint16_t *)row;
            for (x = 0; x < FB_W; x++) {
                uint16_t v = p[x];
                uint32_t r = (uint32_t)((v >> 11) & 0x1F) * 255u / 31u;
                uint32_t g = (uint32_t)((v >>  5) & 0x3F) * 255u / 63u;
                uint32_t b = (uint32_t)( v        & 0x1F) * 255u / 31u;
                dst[x] = (r << 16) | (g << 8) | b;
            }
        } else {
            memset(dst, 0, FB_W * 4);
        }
    }
    s_next_vblank = xbox_VblankCount();
    s_pending = 1;
    ReleaseSRWLockExclusive(&s_lock);
}

/* ── Called by the window ──────────────────────────────────── */

/* Draw the NV2A's video overlay over the frame: a newly submitted bank if
 * there is one (copied, drawn, then handed back to the game), else the last
 * one again. It stays up until the next or STOP, but the game may reuse a
 * consumed bank's memory, so its pixels are kept here. */
static void overlay(uint32_t *dst)
{
    static uint8_t  *source;
    static size_t    source_bytes;
    static unsigned  source_bank;
    static uint32_t  source_regs[0x1000 / 4];
    uint32_t regs[0x1000 / 4];
    unsigned bank;
    bool presented = false;

    if (!nv2a_hook_pvideo_snapshot(regs))
        return;
    if ((regs[NV_PVIDEO_STOP / 4] & 1u)
        || (source && regs[(NV_PVIDEO_SIZE_IN + source_bank * 4) / 4] == UINT32_MAX)) {
        free(source);
        source = NULL;
        if (regs[NV_PVIDEO_STOP / 4] & 1u)
            return;
    }
    for (bank = 0; bank < 2; ++bank) {
        uint64_t physical = (uint64_t)regs[(NV_PVIDEO_BASE + bank * 4) / 4]
                          + regs[(NV_PVIDEO_OFFSET + bank * 4) / 4];
        unsigned pitch = regs[(NV_PVIDEO_FORMAT + bank * 4) / 4] & NV_PVIDEO_FORMAT_PITCH;
        unsigned height = (regs[(NV_PVIDEO_SIZE_IN + bank * 4) / 4] >> 16) & 0x7ff;
        uint64_t bytes = (uint64_t)pitch * height;
        MEMORY_BASIC_INFORMATION mapping;
        uint8_t *copy;
        uintptr_t va;

        if (!(regs[NV_PVIDEO_BUFFER / 4] & (1u << (bank * 4u))))
            continue;
        if (!bytes || physical + bytes > 0x04000000u)
            continue;
        va = (uintptr_t)(0x80000000u + (uint32_t)physical) + (uintptr_t)xbox_GetMemoryOffset();
        if (!VirtualQuery((const void *)va, &mapping, sizeof mapping)
            || mapping.State != MEM_COMMIT
            || (mapping.Protect & (PAGE_GUARD | PAGE_NOACCESS))
            || bytes > mapping.RegionSize - (size_t)(va - (uintptr_t)mapping.BaseAddress))
            continue;
        copy = (uint8_t *)malloc((size_t)bytes);
        if (!copy)
            continue;
        memcpy(copy, (const void *)va, (size_t)bytes);
        if (!pvideo_scanout(regs, copy, (size_t)bytes, dst, FB_W, FB_H, bank)) {
            free(copy);
            continue;
        }
        free(source);
        source = copy;
        source_bytes = (size_t)bytes;
        source_bank = bank;
        memcpy(source_regs, regs, sizeof source_regs);
        presented = true;
        nv2a_hook_pvideo_consume(bank);
    }
    if (!presented && source)
        pvideo_scanout(source_regs, source, source_bytes, dst, FB_W, FB_H, source_bank);
}

int guest_frame_copy(uint32_t *dst)
{
    int have;

    AcquireSRWLockExclusive(&s_lock);
    latch();
    have = s_have;
    if (have)
        memcpy(dst, s_frame, sizeof s_frame);
    ReleaseSRWLockExclusive(&s_lock);
    if (have)
        overlay(dst);
    return have;
}

void guest_frame_title(wchar_t *out, int max)
{
    static DWORD last_ms;
    static LONG last_flips;
    DWORD now = GetTickCount();
    LONG flips = s_flips;

    _snwprintf(out, max, L"%ls | FPS: %.1f | draws: %ld", s_title,
               last_ms && now != last_ms ? (flips - last_flips) * 1000.0 / (now - last_ms) : 0.0, (long)s_draws);
    out[max - 1] = 0;
    last_ms = now;
    last_flips = flips;
}
