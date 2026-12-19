/*
 * Texture helpers shared by the renderers: sizes, mip levels, content hashes
 * and decoding to 0xAARRGGBB. Moved out of nv2a_d3d11_backend.c unchanged.
 */
#include "nv2a_tex.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d8_swizzle.h"

extern ptrdiff_t g_xbox_mem_offset;
#define GUEST(va) ((uint8_t *)g_xbox_mem_offset + (uint32_t)(va))

static uint32_t *s_decode;
static size_t s_decode_n;

uint32_t nv2a_tex_texel_bytes(uint32_t fmt)
{
    switch (fmt) {
    case 0x00: case 0x01: case 0x0B: case 0x13: case 0x19: case 0x1F:
        return 1;
    case 0x02: case 0x03: case 0x04: case 0x05: case 0x10: case 0x11:
    case 0x1C: case 0x1D:
        return 2;
    default:
        return 4;
    }
}

/* Swizzled and compressed textures take their size from the format and are
 * addressed in [0,1]; linear ones have a pitch and are addressed in texels.
 * Decided by the format, as the CPU rasteriser does (tex_size_from_format in
 * rc_texel), not by pitch: the pitch register keeps whatever the last linear
 * texture set, so a swizzled font page drawn after a 640-wide linear
 * background arrives with pitch 1280 -- and was scaled as if linear, every
 * glyph sampling a single texel. */
int nv2a_tex_normalized(const Nv2aTexture *t)
{
    return d3d8_format_is_swizzled(t->color) || d3d8_format_dxt_block_bytes(t->color);
}

/* The pitch that means something: 0 for a swizzled or compressed texture. */
uint32_t nv2a_tex_pitch(const Nv2aTexture *t)
{
    return nv2a_tex_normalized(t) ? 0 : t->pitch;
}

/* Bytes of a w x h level of a swizzled or compressed texture. */
uint32_t nv2a_tex_level_bytes(uint32_t color, uint32_t w, uint32_t h)
{
    if (color == 0x0C)                                      /* DXT1 */
        return ((w + 3) / 4) * ((h + 3) / 4) * 8;
    if (color == 0x0E || color == 0x0F)                     /* DXT3/5 */
        return ((w + 3) / 4) * ((h + 3) / 4) * 16;
    return w * h * nv2a_tex_texel_bytes(color);
}

/* Bytes of level 0 in guest memory. */
uint32_t nv2a_tex_bytes(const Nv2aTexture *t)
{
    if (nv2a_tex_pitch(t))
        return t->pitch * t->height;
    return nv2a_tex_level_bytes(t->color, t->width, t->height);
}

/* RECOMP_GPUBE_MIPMAPS=0: level 0 only, sampled with one filter for
 * minifying and magnifying, as before the mip chain was uploaded. */
int nv2a_tex_mips_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_MIPMAPS");
        on = !(e && e[0] == '0');
    }
    return on;
}

uint32_t nv2a_tex_mip_dim(uint32_t d, uint32_t level)
{
    return (d >> level) ? (d >> level) : 1;
}

/* Levels to upload: the format's MIPMAP_LEVELS for a swizzled or compressed
 * texture (each level swizzled on its own, packed after the one before, as
 * the cube face stride counts them), capped at a full chain. A linear
 * texture has level 0 only. Without the chain every distant floor and wall
 * sampled its full-size level: grainy, and shimmering as the camera moved,
 * where the console filters the title's own smaller levels. */
uint32_t nv2a_tex_levels(const Nv2aTexture *t)
{
    uint32_t n = 1, m = t->width > t->height ? t->width : t->height;
    if (!nv2a_tex_mips_on() || !nv2a_tex_normalized(t) || t->levels <= 1)
        return 1;
    while ((m >> n) && n < t->levels)
        n++;
    return n;
}

/* Bytes of every uploaded level, for the range and change checks. */
uint32_t nv2a_tex_bytes_all(const Nv2aTexture *t)
{
    uint32_t l, n = nv2a_tex_levels(t), bytes = 0;
    if (n == 1)
        return nv2a_tex_bytes(t);
    for (l = 0; l < n; l++)
        bytes += nv2a_tex_level_bytes(t->color, nv2a_tex_mip_dim(t->width, l), nv2a_tex_mip_dim(t->height, l));
    return bytes;
}

/* FNV-1a over the texture's bytes; past 256 KB, over 8192 evenly spaced
 * 8-byte words, which catches a re-upload without reading every byte. */
uint64_t nv2a_tex_hash_bytes(uint64_t h, uint32_t va, uint32_t bytes)
{
    const uint8_t *p = GUEST(va);
    uint32_t n = bytes / 8, step = n > 32768 ? n / 8192 : 1, i;

    for (i = 0; i < n; i += step) {
        uint64_t v;
        memcpy(&v, p + (size_t)i * 8, 8);
        h = (h ^ v) * 1099511628211ull;
    }
    return h;
}

uint64_t nv2a_tex_hash(const Nv2aTexture *t, uint32_t face_stride)
{
    uint64_t h = 1469598103934665603ull;
    uint32_t f, faces = t->cube ? 6 : 1;

    for (f = 0; f < faces; f++)
        h = nv2a_tex_hash_bytes(h, t->offset + f * face_stride, nv2a_tex_bytes_all(t));
    if (t->palette)
        h = nv2a_tex_hash_bytes(h, t->palette, 1024);
    return h ? h : 1;
}

/* Whole-texture decode for the common formats.
 *
 * nv2a_backend_decode_texture goes through the CPU rasteriser's sampler once
 * per texel -- border, wrap, format and a bit-by-bit swizzle deposit for each
 * one. In Driving, where a dozen textures are rewritten every frame (render
 * targets, the 2x-wide back buffer), that was 44 ms a frame on the NV2A
 * thread the title waits on.
 *
 * This produces the same texels from the same helpers (d3d8_swizzle.h, which
 * the sampler uses): the swizzle offset is deposit(x, mask_x) | deposit(y,
 * mask_y), so it is two small tables per texture instead of a loop per texel,
 * and the channel expansions are tables of d3d8_expand_channel. Formats not
 * listed here still go through the sampler. RECOMP_GPUBE_TEXCHECK=1 decodes
 * every texture both ways and reports any texel that differs.
 *
 * Returns 1 decoded, 0 not handled here, -1 the sampler would fail too (a
 * palette format without a palette). */
static uint32_t s_xo[4096], s_yo[4096];
static uint8_t s_e4[16], s_e5[32], s_e6[64];

static int fast_decode(const Nv2aTexture *t, uint32_t *out)
{
    const uint8_t *base = GUEST(t->offset);
    const uint32_t *pal = NULL;
    uint32_t w = t->width, h = t->height, fmt = t->color, x, y;
    int swz;

    if (!s_e6[63]) {
        for (x = 0; x < 16; x++) s_e4[x] = (uint8_t)d3d8_expand_channel(x, 4);
        for (x = 0; x < 32; x++) s_e5[x] = (uint8_t)d3d8_expand_channel(x, 5);
        for (x = 0; x < 64; x++) s_e6[x] = (uint8_t)d3d8_expand_channel(x, 6);
    }
    if (t->cube)
        return 0;
    if (d3d8_format_dxt_block_bytes(fmt)) {
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++)
                d3d8_dxt_decode_texel(base, fmt, x, y, w, &out[(size_t)y * w + x]);
        return 1;
    }

    /* The swizzled formats decode as their linear twins (the sampler's
     * linear_twin); 0x0B, the palette format, is only ever swizzled. */
    swz = d3d8_format_is_swizzled(fmt);
    if (swz) {
        switch (fmt) {
        case 0x02: fmt = 0x10; break;
        case 0x03: fmt = 0x1C; break;
        case 0x04: fmt = 0x1D; break;
        case 0x05: fmt = 0x11; break;
        case 0x06: fmt = 0x12; break;
        case 0x07: fmt = 0x1E; break;
        case 0x0B: break;
        default:   return 0;
        }
    } else if (fmt != 0x10 && fmt != 0x11 && fmt != 0x12 && fmt != 0x1C
               && fmt != 0x1D && fmt != 0x1E) {
        return 0;
    }
    if (fmt == 0x0B) {
        if (!t->palette)
            return -1;
        pal = (const uint32_t *)GUEST(t->palette);
    }
    if (swz) {
        uint32_t mx, my;
        xbox_swizzle_masks(w, h, &mx, &my);
        for (x = 0; x < w; x++) s_xo[x] = swizzle_deposit(x, mx);
        for (y = 0; y < h; y++) s_yo[y] = swizzle_deposit(y, my);
    }

    for (y = 0; y < h; y++) {
        const uint8_t *row = swz ? base : base + (size_t)y * t->pitch;
        uint32_t *o = out + (size_t)y * w;
        for (x = 0; x < w; x++) {
            uint32_t i = swz ? (s_xo[x] | s_yo[y]) : x, v;
            switch (fmt) {
            case 0x12:                                      /* A8R8G8B8 */
                o[x] = ((const uint32_t *)row)[i];
                break;
            case 0x1E:                                      /* X8R8G8B8 */
                o[x] = ((const uint32_t *)row)[i] | 0xFF000000u;
                break;
            case 0x11:                                      /* R5G6B5 */
                v = ((const uint16_t *)row)[i];
                o[x] = 0xFF000000u | ((uint32_t)s_e5[(v >> 11) & 0x1F] << 16)
                     | ((uint32_t)s_e6[(v >> 5) & 0x3F] << 8) | s_e5[v & 0x1F];
                break;
            case 0x10:                                      /* A1R5G5B5 */
            case 0x1C:                                      /* X1R5G5B5 */
                v = ((const uint16_t *)row)[i];
                o[x] = (fmt == 0x1C || (v & 0x8000u) ? 0xFF000000u : 0u)
                     | ((uint32_t)s_e5[(v >> 10) & 0x1F] << 16)
                     | ((uint32_t)s_e5[(v >> 5) & 0x1F] << 8) | s_e5[v & 0x1F];
                break;
            case 0x1D:                                      /* A4R4G4B4 */
                v = ((const uint16_t *)row)[i];
                o[x] = ((uint32_t)s_e4[(v >> 12) & 0xF] << 24)
                     | ((uint32_t)s_e4[(v >> 8) & 0xF] << 16)
                     | ((uint32_t)s_e4[(v >> 4) & 0xF] << 8) | s_e4[v & 0xF];
                break;
            default:                                        /* 0x0B, P8 */
                o[x] = pal[row[i]];
                break;
            }
        }
    }
    return 1;
}

static uint32_t *s_check;
static size_t s_check_n;
static uint32_t s_check_tex, s_check_bad;

const uint32_t *nv2a_tex_decode(const Nv2aTexture *t)
{
    static int check = -1;
    size_t n = (size_t)t->width * t->height;
    int r;

    if (s_decode_n < n) {
        free(s_decode);
        s_decode_n = n;
        s_decode = (uint32_t *)malloc(s_decode_n * 4);
        if (!s_decode) {
            s_decode_n = 0;
            return NULL;
        }
    }
    r = fast_decode(t, s_decode);
    if (r < 0)
        return NULL;
    if (!r)
        return nv2a_backend_decode_texture(t, s_decode) ? s_decode : NULL;

    if (check < 0)
        check = getenv("RECOMP_GPUBE_TEXCHECK") != NULL;
    if (check) {
        size_t i;
        if (s_check_n < n) {
            free(s_check);
            s_check_n = n;
            s_check = (uint32_t *)malloc(n * 4);
            if (!s_check) {
                s_check_n = 0;
                return s_decode;
            }
        }
        s_check_tex++;
        if (nv2a_backend_decode_texture(t, s_check) && memcmp(s_check, s_decode, n * 4)) {
            for (i = 0; i < n && s_check[i] == s_decode[i]; i++)
                ;
            if (s_check_bad++ < 32)
                fprintf(stderr, "[GPUBE-TEXCHECK] MISMATCH %08X %ux%u fmt %02X pitch %u: "
                                "texel (%u,%u) fast %08X sampler %08X\n",
                        t->offset, t->width, t->height, t->color, t->pitch,
                        (unsigned)(i % t->width), (unsigned)(i / t->width),
                        s_decode[i], s_check[i]);
            memcpy(s_decode, s_check, n * 4);     /* draw what the sampler gives */
        }
    }
    return s_decode;
}

/* Whether [va, va + bytes) is guest memory: the 64 MB of RAM or its view in
 * the contiguous window at 0x80000000. A texture descriptor the executor
 * decoded from a desynchronised pushbuffer can name any address, and hashing
 * or decoding it then faulted the whole process (seen in the driving
 * missions); such a texture is skipped instead, as the executor's own reads
 * are bounds-checked. */
int nv2a_tex_guest_range_ok(uint32_t va, uint32_t bytes)
{
    const uint32_t ram = 64u * 1024u * 1024u;
    uint32_t base = va >= 0x80000000u ? 0x80000000u : 0u;
    uint32_t off = va - base;
    return bytes <= ram && off <= ram - bytes;
}

int nv2a_tex_range_ok(const Nv2aTexture *t)
{
    uint32_t bytes = nv2a_tex_bytes_all(t), faces = t->cube ? 6u : 1u;
    if (t->cube) {
        uint32_t stride = nv2a_backend_cube_face_stride(t);
        if (!nv2a_tex_guest_range_ok(t->offset, stride * 5u + bytes))
            return 0;
    } else if (!nv2a_tex_guest_range_ok(t->offset, bytes * faces)) {
        return 0;
    }
    return !t->palette || nv2a_tex_guest_range_ok(t->palette, 1024);
}

/* RECOMP_GPUBE_TEXCHECK's tally, if it has checked anything. */
void nv2a_tex_check_report(void)
{
    if (!s_check_tex)
        return;
    fprintf(stderr, "[GPUBE-TEXCHECK] %u textures checked, %u mismatches\n",
            s_check_tex, s_check_bad);
    fflush(stderr);
}
