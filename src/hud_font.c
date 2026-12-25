/*
 * The clean HUD font.
 *
 * The HUD, names and damage numbers are written with page 0 of Texture<language>.xvm, 256x256 with 4 bits
 * used of 8: 16x16 cells holding ! to ~ once with a black shadow (from y 32) and once without (from y 140).
 * The letters are 12 pixels high with a ragged edge, which a television hid. The game draws each as a
 * quad of its own width and the cell's first 13 rows, addressed in [0,1], so a larger sheet with other
 * letters in the same places needs nothing else changed. The other things on the page are only enlarged.
 *
 * Each new letter keeps the middle and about the width of the old one, which is measured on the page itself.
 */
#include "hud_font.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "hud_font_outlines.h"
#include "nv2a_tex.h"

#define PAGE 256
#define CELL 16
#define SHADOW_Y 32
#define PLAIN_Y 140
#define MAX_N 8

#define CAP_TOP 0.75f       /* where capitals and digits are in a cell */
#define BASE 12.1f
#define BOTTOM 12.7f        /* the quads end at 13 */
#define RAISE 1.5f          /* how far g, p, q and y go up to have room below */

extern ptrdiff_t g_xbox_mem_offset;

static volatile int s_on;

void hud_font_enable(int on)
{
    s_on = on;
}

uint32_t hud_font_scale(const Nv2aTexture *t, float scale)
{
    const uint64_t seed = 1469598103934665603ull;
    int n;

    if (!s_on || t->color != 0x0B || t->width != PAGE || t->height != PAGE || t->cube || !t->palette
            || nv2a_tex_levels(t) != 1
            || nv2a_tex_hash_bytes(seed, t->offset + 0x3000, 0x100) != 0xf0e35dfd60903264ull
            || nv2a_tex_hash_bytes(seed, t->offset, PAGE * PAGE) != 0x93a6658951a0f78full)
        return 0;
    n = (int)ceilf(scale - 0.01f);
    return (uint32_t)(n < 1 ? 1 : n > MAX_N ? MAX_N : n);
}

/* ---- One letter --------------------------------------------------------- */

#define SIDE (CELL * MAX_N)
static float s_area[SIDE * SIDE], s_cover[SIDE * SIDE];

/* How much of what is left of t lies right of an edge that runs from x lo to hi. */
static float right_of(float t, float lo, float hi)
{
    if (t <= lo)
        return 0.0f;
    return t >= hi ? t - (lo + hi) * 0.5f : (t - lo) * (t - lo) / (2.0f * (hi - lo));
}

/* Adds a line of an outline: each row's running sum is then the cover of its pixels. */
static void line(float x0, float y0, float x1, float y1, int side)
{
    float dir = y0 < y1 ? 1.0f : -1.0f, y_top = fminf(y0, y1), y_end = fmaxf(y0, y1), max = (float)side - 1.0f;
    int y, i;

    for (y = (int)fmaxf(y_top, 0.0f); y < side && (float)y < y_end; y++) {
        float a = fmaxf(y_top, (float)y), b = fminf(y_end, (float)y + 1.0f), was = 0.0f;
        float xa = x0 + (x1 - x0) * (a - y0) / (y1 - y0), xb = x0 + (x1 - x0) * (b - y0) / (y1 - y0);
        float lo = fminf(fmaxf(fminf(xa, xb), 0.0f), max), hi = fminf(fmaxf(fmaxf(xa, xb), 0.0f), max);
        for (i = (int)lo; i <= (int)ceilf(hi); i++) {
            float now = right_of((float)i + 1.0f, lo, hi) - right_of((float)i, lo, hi);
            s_area[y * side + i] += (b - a) * dir * (now - was);
            was = now;
        }
    }
}

/* Letter c's cover of its cell, side pixels square, into s_cover. x0..x1: the old letter's ink. */
static void letter(int c, float x0, float x1, int n)
{
    const int16_t *o = s_outlines + s_outline_first[c - '!'], *end = s_outlines + s_outline_first[c - '!' + 1], *p;
    int side = CELL * n, i, k;
    float s = (BASE - CAP_TOP) / HUD_FONT_CAP, base = BASE, below = s, sx, sum;
    float left = 1e9f, right = -1e9f, top = -1e9f, low = 1e9f;

    for (p = o; p < end; p += 1 + p[0] * 2)
        for (i = 0; i < p[0]; i++) {
            left = fminf(left, p[1 + i * 2]);
            right = fmaxf(right, p[1 + i * 2]);
            low = fminf(low, p[2 + i * 2]);
            top = fmaxf(top, p[2 + i * 2]);
        }
    /* As wide as the old one where that is near. */
    sx = (x1 - x0) / (right - left);
    sx = (right - left) * s < 4.0f ? s : fminf(fmaxf(sx, s * 0.8f), s * 1.2f);
    if (top > HUD_FONT_CAP * 1.03f && low < -HUD_FONT_CAP * 0.03f) {    /* brackets and the like */
        s = below = (BOTTOM - 0.5f) / (top - low);
        base = BOTTOM + low * s;
    } else if (-low * s > BOTTOM - BASE) {
        float up = -low * s - (BOTTOM - BASE);
        if (c != '_')
            up = fminf(up, fminf(RAISE, BASE - top * s - 0.2f));
        base -= up;
        below = (BOTTOM - base) / -low;
    }

    memset(s_area, 0, sizeof s_area);
    for (p = o; p < end; p += 1 + p[0] * 2) {
        float x[3], y[3];
#define PX(j) (((x0 + x1) * 0.5f + ((float)p[1 + (j) * 2] - (left + right) * 0.5f) * sx) * (float)n)
#define PY(j) ((base - (float)p[2 + (j) * 2] * (p[2 + (j) * 2] < 0 ? below : s)) * (float)n)
        for (i = 0; i < p[0]; i += 2) {
            float qx, qy;
            int j = (i + 2) % p[0];
            x[0] = PX(i); y[0] = PY(i);
            x[1] = PX(i + 1); y[1] = PY(i + 1);
            x[2] = PX(j); y[2] = PY(j);
            qx = x[0]; qy = y[0];
            for (k = 1; k <= 8; k++) {
                float t = (float)k / 8.0f, u = 1.0f - t;
                float nx = u * u * x[0] + 2.0f * u * t * x[1] + t * t * x[2];
                float ny = u * u * y[0] + 2.0f * u * t * y[1] + t * t * y[2];
                line(qx, qy, nx, ny, side);
                qx = nx; qy = ny;
            }
        }
#undef PX
#undef PY
    }
    for (i = 0; i < side; i++)
        for (k = 0, sum = 0.0f; k < side; k++) {
            sum += s_area[i * side + k];
            s_cover[i * side + k] = fminf(fabsf(sum), 1.0f);
        }
}

/* ---- The sheet ---------------------------------------------------------- */

static uint32_t mix(uint32_t a, uint32_t b, float f)
{
    uint32_t out = 0;
    int k;
    for (k = 0; k < 32; k += 8)
        out |= (uint32_t)((float)(a >> k & 0xFF) * (1.0f - f) + (float)(b >> k & 0xFF) * f + 0.5f) << k;
    return out;
}

/* s_cover into the cell at (cx, cy), in ink, over a shadow down and right of it if there is one. */
static void put(uint32_t *out, int cx, int cy, int n, uint32_t ink, uint32_t shadow)
{
    int side = CELL * n, x, y, k;

    for (y = 0; y < side; y++) {
        uint32_t *o = out + (size_t)(cy * n + y) * PAGE * n + cx * n;
        for (x = 0; x < side; x++) {
            float g = s_cover[y * side + x], b = 0.0f, a;
            if (!shadow) {
                o[x] = (ink & 0xFFFFFFu) | (uint32_t)(g * (float)(ink >> 24) + 0.5f) << 24;
                continue;
            }
            for (k = 1; k <= n && k <= x && k <= y; k++)
                b = fmaxf(b, s_cover[(y - k) * side + x - k]);
            a = g + b * (1.0f - g);
            o[x] = (mix(shadow, ink, a > 0.0f ? g / a : 0.0f) & 0xFFFFFFu)
                 | (uint32_t)(a * (float)(ink >> 24) + 0.5f) << 24;
        }
    }
}

const uint32_t *hud_font_draw(const Nv2aTexture *t, uint32_t n)
{
    static uint32_t *out;
    static uint32_t out_n;
    const uint32_t *px = nv2a_tex_decode(t);
    const uint32_t *pal = (const uint32_t *)((uint8_t *)g_xbox_mem_offset + t->palette);  /* 0 white, 15 black */
    int c, x, y, w = PAGE * (int)n;

    if (!px)
        return NULL;
    if (out_n < n) {
        free(out);
        out = (uint32_t *)malloc((size_t)w * w * 4);
        out_n = out ? n : 0;
        if (!out)
            return NULL;
    }
    /* Everything enlarged as the GPU would; the letters' cells are drawn over it. */
    for (y = 0; y < w; y++) {
        float fy = fminf(fmaxf(((float)y + 0.5f) / (float)n - 0.5f, 0.0f), PAGE - 1.0f);
        int iy = (int)fy, jy = iy < PAGE - 1 ? iy + 1 : iy;
        for (x = 0; x < w; x++) {
            float fx = fminf(fmaxf(((float)x + 0.5f) / (float)n - 0.5f, 0.0f), PAGE - 1.0f);
            int ix = (int)fx, jx = ix < PAGE - 1 ? ix + 1 : ix;
            out[(size_t)y * w + x] = mix(mix(px[iy * PAGE + ix], px[iy * PAGE + jx], fx - (float)ix),
                                         mix(px[jy * PAGE + ix], px[jy * PAGE + jx], fx - (float)ix), fy - (float)iy);
        }
    }
    for (c = ' '; c < 128; c++) {
        int cx = (c - ' ') % CELL * CELL, cy = (c - ' ') / CELL * CELL, x0 = CELL, x1 = -1;
        memset(s_cover, 0, sizeof s_cover);
        /* The old letter's ink; the last two columns can hold the start of the next. */
        for (y = 0; y < CELL; y++)
            for (x = 0; x < CELL - 2; x++) {
                uint32_t v = px[(PLAIN_Y + cy + y) * PAGE + cx + x];
                if (v >> 24 >= 0x60) {
                    if (x < x0) x0 = x;
                    if (x > x1) x1 = x;
                }
            }
        if (c > ' ' && c < 127 && x1 >= x0)
            letter(c, (float)x0, (float)(x1 + 1), (int)n);
        put(out, cx, SHADOW_Y + cy, (int)n, pal[0], pal[15]);
        put(out, cx, PLAIN_Y + cy, (int)n, pal[0], 0);
    }
    return out;
}
