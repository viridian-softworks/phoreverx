/**
 * PSO's finished frames, kept for our own window (frontend/window_win32.cpp,
 * and window_sdl.cpp on Linux, where this stands in for fb_present_sdl.c).
 *
 * This stands in for the SDK's framebuffer window. The kernel and the
 * pushbuffer executor report frames through the xbox_FramebufferWindow*
 * functions, and since these are linked first, the SDK's fb_present.c is left
 * out of the program. The conversion and the video overlay are that file's
 * (xboxrecomp, MIT), without its diagnostics: RECOMP_FB_VA, RECOMP_FB_DUMP and
 * RECOMP_CLOSE_KEEPS_RUNNING do nothing here. RECOMP_FB_DUMP_FLIPS still works,
 * being the executor's.
 */

#if defined(_WIN32)
#include <windows.h>
#else
/* Linux: the SDK's Win32 compat layer, and what it lacks. */
#include "platform/win32_compat.h"
#include <wchar.h>
#define InterlockedExchangePointer(p, v) __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
#ifndef PAGE_GUARD
#define PAGE_GUARD 0
#endif
#define _snwprintf swprintf
#endif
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

typedef struct {
    uint32_t *px;
    uint32_t  cap;
    uint32_t  w;
    uint32_t  h;
} FrameBuf;

/* Triple-buffered so the window never reads memory the game is drawing into,
 * and pointer-swapped under s_lock to avoid copying multi-megapixel frames. */
static FrameBuf      s_stage, s_next, s_frame;
static SRWLOCK       s_lock = SRWLOCK_INIT;
static uint32_t      s_next_vblank;
static int           s_pending;
static int           s_have;
static volatile LONG s_on;

static GuestFrameProvider  s_provider;
static GuestSharedProvider s_shared_provider;
static GuestInterpRenderer s_interp_renderer;
static volatile LONG       s_shared_disabled;
static volatile LONG       s_interp_set, s_interp_on;
static GuestSharedFrame    s_next_shared, s_frame_shared;
static int                 s_next_is_shared, s_frame_is_shared;
static uint64_t            s_frame_seq, s_copied_seq;
static volatile LONG64     s_target_size;
static volatile LONG       s_target_aspect_bits;
static volatile LONG       s_hud_edges;
static volatile LONG       s_draw_distance_pct = 100;

static uint32_t      s_aa_rows = 1;     /* rows per shown row: 2 for 2x2 AA */
static wchar_t       s_title[48] = L"Phantasy Star Online";
static volatile LONG s_flips, s_draws;
static volatile LONG s_pvideo_active;

static int pvideo_is_active(void);

void guest_frame_enable(void)
{
    InterlockedExchange(&s_on, 1);
}

void guest_frame_set_provider(GuestFrameProvider provider)
{
    InterlockedExchangePointer((PVOID volatile *)&s_provider, (PVOID)provider);
}

void guest_frame_set_shared_provider(GuestSharedProvider provider)
{
    InterlockedExchangePointer((PVOID volatile *)&s_shared_provider, (PVOID)provider);
}

void guest_frame_disable_shared(void)
{
    InterlockedExchange(&s_shared_disabled, 1);
}

void guest_frame_set_interp(int fps)
{
    InterlockedExchange(&s_interp_on, fps);
    InterlockedExchange(&s_interp_set, 1);
}

int guest_frame_get_interp(void)
{
    static volatile LONG env_init;
    static int env_on;
    if (InterlockedCompareExchange(&s_interp_set, 0, 0))
        return InterlockedCompareExchange(&s_interp_on, 0, 0) != 0;
    if (InterlockedCompareExchange(&env_init, 0, 0) == 0) {
        const char *e = getenv("RECOMP_FRAME_RATE");
        env_on = e && *e && strcmp(e, "30") != 0 && strcmp(e, "0") != 0;
        InterlockedExchange(&env_init, 1);
    }
    return env_on;
}

int guest_frame_interp_fps(void)
{
    return (int)InterlockedCompareExchange(&s_interp_on, 0, 0);
}

void guest_frame_set_interp_renderer(GuestInterpRenderer fn)
{
    InterlockedExchangePointer((PVOID volatile *)&s_interp_renderer, (PVOID)fn);
}

int guest_frame_render_interp(GuestSharedFrame *out)
{
    GuestInterpRenderer fn;
    if (!out || !guest_frame_get_interp()
            || InterlockedCompareExchange(&s_shared_disabled, 0, 0)
            || pvideo_is_active())
        return 0;
    fn = (GuestInterpRenderer)InterlockedCompareExchangePointer(
        (PVOID volatile *)&s_interp_renderer, NULL, NULL);
    return fn ? fn(out) : 0;
}

static GuestInterpPixels s_interp_pixels;

void guest_frame_set_interp_pixels(GuestInterpPixels fn)
{
    InterlockedExchangePointer((PVOID volatile *)&s_interp_pixels, (PVOID)fn);
}

int guest_frame_render_interp_pixels(uint32_t **buf, uint32_t *cap, uint32_t *out_w, uint32_t *out_h)
{
    GuestInterpPixels fn;
    if (!buf || !guest_frame_get_interp() || pvideo_is_active())
        return 0;
    fn = (GuestInterpPixels)InterlockedCompareExchangePointer((PVOID volatile *)&s_interp_pixels, NULL, NULL);
    return fn ? fn(buf, cap, out_w, out_h) : 0;
}

void guest_frame_set_target_size(uint32_t w, uint32_t h)
{
    LONG64 packed = ((LONG64)w << 32) | (LONG64)h;
    InterlockedExchange64(&s_target_size, packed);
}

int guest_frame_get_target_size(uint32_t *w, uint32_t *h)
{
    LONG64 packed = InterlockedCompareExchange64(&s_target_size, 0, 0);
    uint32_t tw = (uint32_t)((uint64_t)packed >> 32);
    uint32_t th = (uint32_t)(uint64_t)packed;
    if (!tw || !th)
        return 0;
    if (w) *w = tw;
    if (h) *h = th;
    return 1;
}

static float clamp_aspect(float a)
{
    const float min_a = 4.0f / 3.0f;
    if (!(a > 0.0f))
        return min_a;
    if (a < min_a) return min_a;
    if (a > 3.6f)  return 3.6f;
    return a;
}

static uint32_t pack_float_bits(float v)
{
    uint32_t u = 0;
    memcpy(&u, &v, sizeof u);
    return u;
}

static float unpack_float_bits(uint32_t u)
{
    float v = 0.0f;
    memcpy(&v, &u, sizeof v);
    return v;
}

void guest_frame_set_aspect(float aspect)
{
    LONG bits = (aspect > 0.0f) ? (LONG)pack_float_bits(clamp_aspect(aspect)) : 0;
    InterlockedExchange(&s_target_aspect_bits, bits);
}

float guest_frame_get_aspect(void)
{
    static volatile LONG env_init;
    static float env_aspect = 4.0f / 3.0f;
    LONG bits = InterlockedCompareExchange(&s_target_aspect_bits, 0, 0);
    if (bits != 0)
        return clamp_aspect(unpack_float_bits((uint32_t)bits));
    if (InterlockedCompareExchange(&env_init, 0, 0) == 0) {
        const char *e = getenv("RECOMP_DISPLAY_ASPECT");
        float a = 4.0f / 3.0f, ax = 0.0f, ay = 0.0f;
        if (e && *e && _stricmp(e, "window") != 0) {
            if (sscanf(e, "%f:%f", &ax, &ay) == 2 && ax > 0.0f && ay > 0.0f)
                a = ax / ay;
            else {
                double f = atof(e);
                if (f > 0.0)
                    a = (float)f;
            }
        }
        env_aspect = clamp_aspect(a);
        InterlockedExchange(&env_init, 1);
    }
    return env_aspect;
}

void guest_frame_set_hud_edges(int on)
{
    InterlockedExchange(&s_hud_edges, on != 0);
}

int guest_frame_get_hud_edges(void)
{
    return (int)InterlockedCompareExchange(&s_hud_edges, 0, 0);
}

void guest_frame_set_draw_distance(float scale)
{
    LONG pct = scale > 1.0f && scale <= 10.0f ? (LONG)(scale * 100.0f + 0.5f) : 100;
    InterlockedExchange(&s_draw_distance_pct, pct);
}

float guest_frame_get_draw_distance(void)
{
    return (float)InterlockedCompareExchange(&s_draw_distance_pct, 0, 0) / 100.0f;
}

static int ensure_buf(FrameBuf *b, uint32_t need)
{
    uint32_t *p;
    if (!need)
        return 0;
    if (b->px && b->cap >= need && !(b->cap > need * 2u && b->cap > FB_W * FB_H * 4u))
        return 1;
    p = (uint32_t *)realloc(b->px, (size_t)need * sizeof(uint32_t));
    if (!p)
        return b->px && b->cap >= need;
    b->px = p;
    b->cap = need;
    return 1;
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
    FrameBuf tmp;
    if (!s_pending || xbox_VblankCount() == s_next_vblank)
        return;
    if (s_next_is_shared) {
        s_frame_shared = s_next_shared;
        s_frame_is_shared = 1;
    } else {
        tmp = s_frame;
        s_frame = s_next;
        s_next = tmp;
        s_frame_is_shared = 0;
    }
    s_frame_seq++;
    s_have = 1;
    s_pending = 0;
}

static int pvideo_is_active(void)
{
    uint32_t regs[0x1000 / 4];
    if (!nv2a_hook_pvideo_snapshot(regs))
        return 0;
    if (regs[NV_PVIDEO_STOP / 4] & 1u)
        return 0;
    if (InterlockedCompareExchange(&s_pvideo_active, 0, 0))
        return 1;
    return (regs[NV_PVIDEO_BUFFER / 4] & 0x11u) != 0;
}

void xbox_FramebufferWindowPresent(uint32_t fb_va, uint32_t pitch)
{
    const uint8_t *src;
    uint32_t bpp, x, y, pw = 0, ph = 0;
    GuestFrameProvider provider;
    GuestSharedProvider shared_provider;
    GuestSharedFrame sf;
    int got = 0;
    FrameBuf tmp;

    if (!s_on || !fb_va || !pitch)
        return;

    if (!InterlockedCompareExchange(&s_shared_disabled, 0, 0) && !pvideo_is_active()) {
        shared_provider = s_shared_provider;
        if (shared_provider) {
            memset(&sf, 0, sizeof sf);
            if (shared_provider(fb_va, pitch, &sf) && sf.handle && sf.w && sf.h) {
                AcquireSRWLockExclusive(&s_lock);
                latch();
                s_next_shared = sf;
                s_next_is_shared = 1;
                s_next_vblank = xbox_VblankCount();
                s_pending = 1;
                ReleaseSRWLockExclusive(&s_lock);
                return;
            }
        }
    }

    provider = s_provider;
    if (provider && provider(fb_va, pitch, &s_stage.px, &s_stage.cap, &pw, &ph) && pw && ph) {
        s_stage.w = pw;
        s_stage.h = ph;
        got = 1;
    }
    if (!got) {
        if (!ensure_buf(&s_stage, FB_W * FB_H))
            return;
        bpp = pitch / FB_W;
        src = (const uint8_t *)((uintptr_t)fb_va + xbox_GetMemoryOffset());
        for (y = 0; y < FB_H; y++) {
            const uint8_t *row = src + (size_t)y * pitch * (bpp == 8 ? s_aa_rows : 1);
            uint32_t *dst = s_stage.px + (size_t)y * FB_W;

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
        s_stage.w = FB_W;
        s_stage.h = FB_H;
    }

    AcquireSRWLockExclusive(&s_lock);
    latch();                    /* one the window hasn't picked up yet */
    tmp = s_next;
    s_next = s_stage;
    s_stage = tmp;
    s_next_is_shared = 0;
    s_next_vblank = xbox_VblankCount();
    s_pending = 1;
    ReleaseSRWLockExclusive(&s_lock);
}

/* ── Called by the window ──────────────────────────────────── */

static void pvideo_43_region(uint32_t w, uint32_t h, uint32_t *out_x, uint32_t *out_w)
{
    if ((uint64_t)w * FB_H > (uint64_t)h * FB_W + h) {
        uint32_t w43 = (uint32_t)(((uint64_t)h * FB_W + FB_H / 2) / FB_H);
        if (w43 > w) w43 = w;
        *out_w = w43;
        *out_x = (w - w43) / 2;
    } else {
        *out_w = w;
        *out_x = 0;
    }
}

static void prepare_pvideo_buf(uint32_t *pvid, const uint32_t *dst, uint32_t w, uint32_t h,
                               const uint32_t *regs, unsigned bank)
{
    unsigned format = regs[(NV_PVIDEO_FORMAT + bank * 4u) / 4u];
    unsigned ox = regs[(NV_PVIDEO_POINT_OUT + bank * 4u) / 4u] & 0xfff;
    unsigned oy = (regs[(NV_PVIDEO_POINT_OUT + bank * 4u) / 4u] >> 16) & 0xfff;
    unsigned ow = regs[(NV_PVIDEO_SIZE_OUT + bank * 4u) / 4u] & 0xfff;
    unsigned oh = (regs[(NV_PVIDEO_SIZE_OUT + bank * 4u) / 4u] >> 16) & 0xfff;
    unsigned x1 = ox + ow, y1 = oy + oh, x, y;
    uint32_t x43 = 0, w43 = w;
    if (x1 > FB_W) x1 = FB_W;
    if (y1 > FB_H) y1 = FB_H;
    if (ox >= x1 || oy >= y1)
        return;
    pvideo_43_region(w, h, &x43, &w43);
    if (format & NV_PVIDEO_FORMAT_DISPLAY) {
        for (y = oy; y < y1; y++) {
            uint32_t dy = (uint32_t)(((uint64_t)y * h) / FB_H);
            const uint32_t *dr = dst + (size_t)dy * w;
            uint32_t *pr = pvid + (size_t)y * FB_W;
            for (x = ox; x < x1; x++) {
                uint32_t dx = x43 + (uint32_t)(((uint64_t)x * w43) / FB_W);
                pr[x] = dr[dx] & 0x00ffffffu;
            }
        }
    } else {
        for (y = oy; y < y1; y++)
            memset(pvid + (size_t)y * FB_W + ox, 0, (size_t)(x1 - ox) * 4);
    }
}

static void composite_pvideo(uint32_t *dst, uint32_t w, uint32_t h,
                             const uint32_t *src_640, const uint32_t *regs, unsigned bank)
{
    unsigned ox = regs[(NV_PVIDEO_POINT_OUT + bank * 4u) / 4u] & 0xfff;
    unsigned oy = (regs[(NV_PVIDEO_POINT_OUT + bank * 4u) / 4u] >> 16) & 0xfff;
    unsigned ow = regs[(NV_PVIDEO_SIZE_OUT + bank * 4u) / 4u] & 0xfff;
    unsigned oh = (regs[(NV_PVIDEO_SIZE_OUT + bank * 4u) / 4u] >> 16) & 0xfff;
    uint32_t x43 = 0, w43 = w;
    uint32_t dx0, dy0, dx1, dy1, x, y;
    pvideo_43_region(w, h, &x43, &w43);
    dx0 = x43 + (uint32_t)(((uint64_t)ox * w43) / FB_W);
    dy0 = (uint32_t)(((uint64_t)oy * h) / FB_H);
    dx1 = x43 + (uint32_t)(((uint64_t)(ox + ow) * w43 + FB_W - 1) / FB_W);
    dy1 = (uint32_t)(((uint64_t)(oy + oh) * h + FB_H - 1) / FB_H);
    if (dx1 > w) dx1 = w;
    if (dy1 > h) dy1 = h;
    for (y = dy0; y < dy1; y++) {
        uint32_t sy = (uint32_t)(((uint64_t)y * FB_H) / h);
        const uint32_t *sr = src_640 + (size_t)sy * FB_W;
        uint32_t *dr = dst + (size_t)y * w;
        for (x = dx0; x < dx1; x++) {
            uint32_t sx = (uint32_t)(((uint64_t)(x - x43) * FB_W) / w43);
            uint32_t px = sr[sx];
            if (px & 0xff000000u)
                dr[x] = px;
        }
    }
}

static int overlay_scanout(const uint32_t *regs, const uint8_t *src, size_t bytes,
                           uint32_t *dst, uint32_t w, uint32_t h, unsigned bank)
{
    static uint32_t *pvid;
    if (w == FB_W && h == FB_H)
        return pvideo_scanout(regs, src, bytes, dst, FB_W, FB_H, bank);
    if (!pvid) {
        pvid = (uint32_t *)malloc((size_t)FB_W * FB_H * sizeof(uint32_t));
        if (!pvid)
            return 0;
    }
    prepare_pvideo_buf(pvid, dst, w, h, regs, bank);
    if (!pvideo_scanout(regs, src, bytes, pvid, FB_W, FB_H, bank))
        return 0;
    composite_pvideo(dst, w, h, pvid, regs, bank);
    return 1;
}

/* Draw the NV2A's video overlay over the frame: a newly submitted bank if
 * there is one (copied, drawn, then handed back to the game), else the last
 * one again. It stays up until the next or STOP, but the game may reuse a
 * consumed bank's memory, so its pixels are kept here. */
static void overlay(uint32_t *dst, uint32_t w, uint32_t h)
{
    static uint8_t  *source;
    static size_t    source_bytes;
    static unsigned  source_bank;
    static uint32_t  source_regs[0x1000 / 4];
    uint32_t regs[0x1000 / 4];
    unsigned bank;
    bool presented = false;

    if (!nv2a_hook_pvideo_snapshot(regs)) {
        InterlockedExchange(&s_pvideo_active, 0);
        return;
    }
    if ((regs[NV_PVIDEO_STOP / 4] & 1u)
        || (source && regs[(NV_PVIDEO_SIZE_IN + source_bank * 4) / 4] == UINT32_MAX)) {
        free(source);
        source = NULL;
        if (regs[NV_PVIDEO_STOP / 4] & 1u) {
            InterlockedExchange(&s_pvideo_active, 0);
            return;
        }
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
        if (!overlay_scanout(regs, copy, (size_t)bytes, dst, w, h, bank)) {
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
        overlay_scanout(source_regs, source, source_bytes, dst, w, h, source_bank);
    InterlockedExchange(&s_pvideo_active, source ? 1 : 0);
}

int guest_frame_acquire_shared(GuestSharedFrame *out)
{
    int ok = 0;

    if (!out || InterlockedCompareExchange(&s_shared_disabled, 0, 0))
        return 0;
    AcquireSRWLockExclusive(&s_lock);
    latch();
    if (s_have && s_frame_is_shared && s_frame_shared.handle && s_frame_shared.w && s_frame_shared.h) {
        *out = s_frame_shared;
        ok = 1;
    }
    ReleaseSRWLockExclusive(&s_lock);
    return ok;
}

int guest_frame_copy(uint32_t *dst, uint32_t dst_pixels, uint32_t *w, uint32_t *h)
{
    int have;
    int pvid;
    uint32_t fw = 0, fh = 0, need;

    pvid = pvideo_is_active();
    AcquireSRWLockExclusive(&s_lock);
    latch();
    have = s_have && !s_frame_is_shared && s_frame.px && s_frame.w && s_frame.h;
    if (have) {
        fw = s_frame.w;
        fh = s_frame.h;
        need = fw * fh;
        if (w) *w = fw;
        if (h) *h = fh;
        if (dst_pixels < need) {
            ReleaseSRWLockExclusive(&s_lock);
            return -1;
        }
        if (s_copied_seq == s_frame_seq && !pvid) {
            ReleaseSRWLockExclusive(&s_lock);
            return 2;
        }
        memcpy(dst, s_frame.px, (size_t)need * 4);
        s_copied_seq = s_frame_seq;
    }
    ReleaseSRWLockExclusive(&s_lock);
    if (have)
        overlay(dst, fw, fh);
    return have;
}

int guest_frame_stats(float *out_fps, uint32_t *out_draws)
{
    static SRWLOCK s_stats_lock = SRWLOCK_INIT;
    static LARGE_INTEGER s_freq, s_last_qpc;
    static LONG s_last_flips;
    static float s_fps;
    LARGE_INTEGER now;
    LONG flips;
    uint32_t draws;

    flips = InterlockedCompareExchange(&s_flips, 0, 0);
    draws = (uint32_t)InterlockedCompareExchange(&s_draws, 0, 0);
    if (flips <= 0) {
        if (out_fps) *out_fps = 0.0f;
        if (out_draws) *out_draws = 0;
        return 0;
    }

    AcquireSRWLockExclusive(&s_stats_lock);
    if (!s_freq.QuadPart)
        QueryPerformanceFrequency(&s_freq);
    QueryPerformanceCounter(&now);
    if (!s_last_qpc.QuadPart) {
        s_last_qpc = now;
        s_last_flips = flips;
    } else {
        double dt = (double)(now.QuadPart - s_last_qpc.QuadPart) / (double)s_freq.QuadPart;
        if (dt >= 0.4) {
            s_fps = (float)((double)(flips - s_last_flips) / dt);
            s_last_qpc = now;
            s_last_flips = flips;
        }
    }
    if (out_fps) *out_fps = s_fps;
    if (out_draws) *out_draws = draws;
    ReleaseSRWLockExclusive(&s_stats_lock);
    return 1;
}

void guest_frame_title(wchar_t *out, int max)
{
    float fps = 0.0f;
    uint32_t draws = 0;

    guest_frame_stats(&fps, &draws);
    _snwprintf(out, max, L"%ls | FPS: %.1f | draws: %u", s_title, fps, draws);
    out[max - 1] = 0;
}
