/*
 * HLSL generators shared by the renderers: the fixed shaders, the
 * register-combiner pixel shaders, and the vertex-program and fixed-function
 * vertex shaders. Moved out of nv2a_d3d11_backend.c unchanged; the Vulkan
 * renderer compiles the same source with glslang's HLSL front end.
 */
#include "nv2a_hlsl.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Shaders ------------------------------------------------------------ */

const char nv2a_hlsl_fixed[] =
"cbuffer C : register(b0) {\n"
"  float4 vp;   /* 2/w, -2/h, 1/zscale, 0 */\n"
"  float4 tx;   /* 1/tex_w, 1/tex_h, alpha_ref (0..255), alpha_func (0..7) */\n"
"  float4 wd;   /* W-buffer: clip min, 1/(clip max - clip min) */\n"
"};\n"
"struct VI { float3 p : POSITION; float rhw : TEXCOORD1; float4 c : COLOR; float2 uv : TEXCOORD0; };\n"
"struct VO { float4 p : SV_Position; float4 c : COLOR; float2 uv : TEXCOORD0;\n"
"            noperspective float rw : TEXCOORD6; };\n"
"Texture2D t0 : register(t0); SamplerState s0 : register(s0);\n"
"VO vs(VI i) {\n"
"  VO o; float w = 1.0 / max(i.rhw, 1e-20);\n"
"  float x = i.p.x * vp.x - 1.0, y = 1.0 + i.p.y * vp.y, z = saturate(i.p.z * vp.z);\n"
"  o.p = float4(x * w, y * w, z * w, w); o.c = i.c; o.uv = i.uv * tx.xy; o.rw = i.rhw; return o;\n"
"}\n"
/* 1/w is linear across the screen, so interpolated without perspective it
 * gives each pixel its own w (wbuf_on). */
"float wdepth(float rw) { return saturate((1.0 / max(rw, 1e-30) - wd.x) * wd.y); }\n"
"void atest(float a) {\n"
"  int f = (int)tx.w; float v = round(saturate(a) * 255.0), r = tx.z; bool ok;\n"
"  if (f == 0) ok = false; else if (f == 1) ok = v < r; else if (f == 2) ok = v == r;\n"
"  else if (f == 3) ok = v <= r; else if (f == 4) ok = v > r; else if (f == 5) ok = v != r;\n"
"  else if (f == 6) ok = v >= r; else ok = true;\n"
"  if (!ok) discard;\n"
"}\n"
"float4 ps_tex(VO i) : SV_Target { float4 c = t0.Sample(s0, i.uv) * i.c; atest(c.a); return c; }\n"
"float4 ps_col(VO i) : SV_Target { atest(i.c.a); return i.c; }\n"
"float4 ps_tex_w(VO i, out float d : SV_Depth) : SV_Target { d = wdepth(i.rw); return ps_tex(i); }\n"
"float4 ps_col_w(VO i, out float d : SV_Depth) : SV_Target { d = wdepth(i.rw); return ps_col(i); }\n";

/* The full pixel pipeline: a line-for-line port of what the CPU rasteriser
 * does per pixel when the register combiners are in use -- xf_rows and
 * rc_stage_fetch in nv2a_pb_exec.c, nv2a_rc_eval in nv2a_combiner.c (which in
 * turn follow xemu's psh.c). Keep the two in step: when the C changes, this
 * changes the same way. */
static const char s_hlsl_full[] =
"cbuffer C : register(b0) { float4 vp; float4 tx; float4 wd; };\n"
"cbuffer F : register(b1) {\n"
"  uint4  cw[8];      /* color_icw, alpha_icw, color_ocw, alpha_ocw */\n"
"  float4 fac0[8];\n"
"  float4 fac1[8];\n"
"  uint4  fin;        /* final0, final1, control, stage_program */\n"
"  float4 fc0, fc1;   /* final_c0, final_c1 */\n"
"  float4 fogc;       /* fog colour rgb */\n"
"  uint4  stg;        /* clip_plane_mode, stage_valid, cube mask, alpha kill */\n"
"  float4 tsc[4];     /* per stage: u, v scale to [0,1] */\n"
"};\n"
"struct VI { float3 p : POSITION; float rhw : TEXCOORD8; float4 d0 : COLOR0; float4 d1 : COLOR1;\n"
"            float fog : TEXCOORD9; float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1;\n"
"            float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3; };\n"
"struct VO { float4 p : SV_Position; noperspective float4 d0 : COLOR0;\n"
"            noperspective float4 d1 : COLOR1; noperspective float fog : TEXCOORD9;\n"
"            float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3;\n"
"            noperspective float rw : TEXCOORD6; };\n"
"Texture2D tx2[4] : register(t0); TextureCube txc[4] : register(t4); SamplerState sm[4] : register(s0);\n"
"VO vs(VI i) {\n"
"  VO o; float w = 1.0 / max(i.rhw, 1e-20);\n"
"  float x = i.p.x * vp.x - 1.0, y = 1.0 + i.p.y * vp.y, z = saturate(i.p.z * vp.z);\n"
"  o.p = float4(x * w, y * w, z * w, w); o.d0 = i.d0; o.d1 = i.d1; o.fog = i.fog;\n"
"  o.t0 = i.t0; o.t1 = i.t1; o.t2 = i.t2; o.t3 = i.t3; o.rw = i.rhw; return o;\n"
"}\n"
/* rc_texel: a stage with no usable texture reads 1. */
"float4 texel2d(uint s, float2 uv) {\n"
"  if (!((stg.y >> s) & 1)) return float4(1, 1, 1, 1);\n"
"  return tx2[s].Sample(sm[s], uv * tsc[s].xy);\n"
"}\n"
/* rc_stage_fetch */
"float4 fetch(uint s, float4 c) {\n"
"  uint mode = (fin.w >> (s * 5)) & 0x1F;\n"
"  if (mode == 0) return float4(0, 0, 0, 1);\n"
"  if (mode == 1 || mode == 2) { float q = c.w != 0.0 ? c.w : 1.0; return texel2d(s, c.xy / q); }\n"
"  if (mode == 3) {\n"
"    if (!((stg.z >> s) & 1)) return texel2d(s, c.xy);\n"
"    if (!((stg.y >> s) & 1)) return float4(1, 1, 1, 1);\n"
"    return txc[s].Sample(sm[s], c.xyz);\n"
"  }\n"
"  if (mode == 4) return saturate(c);\n"
"  if (mode == 5) {\n"
"    [unroll] for (uint j = 0; j < 4; j++) {\n"
"      bool ge = ((stg.x >> (s * 4 + j)) & 1) != 0;\n"
"      if (ge ? c[j] >= 0.0 : c[j] < 0.0) discard;\n"
"    }\n"
"    return float4(0, 0, 0, 0);\n"
"  }\n"
"  return float4(0, 0, 0, 0);\n"
"}\n"
/* nv2a_rc_eval */
"float map_in(float x, uint b) {\n"
"  float p = max(x, 0.0); uint m = (b >> 5) & 7;\n"
"  if (m == 0) return p; if (m == 1) return 1.0 - saturate(x); if (m == 2) return 2.0 * p - 1.0;\n"
"  if (m == 3) return -2.0 * p + 1.0; if (m == 4) return p - 0.5; if (m == 5) return -p + 0.5;\n"
"  if (m == 6) return x; return -x;\n"
"}\n"
"float map_out(float x, uint m) {\n"
"  if (m == 0x08) return x - 0.5; if (m == 0x10) return x * 2.0; if (m == 0x18) return (x - 0.5) * 2.0;\n"
"  if (m == 0x20) return x * 4.0; if (m == 0x30) return x * 0.5; return x;\n"
"}\n"
"static float4 R[16];\n"
"float3 read_rgb(uint b) {\n"
"  float4 r = R[b & 0xF]; float3 v = (b & 0x10) ? r.aaa : r.rgb;\n"
"  return float3(map_in(v.x, b), map_in(v.y, b), map_in(v.z, b));\n"
"}\n"
"float read_alpha(uint b) { float4 r = R[b & 0xF]; return map_in((b & 0x10) ? r.a : r.b, b); }\n"
"float4 ps(VO i) : SV_Target {\n"
"  float4 t[4];\n"
"  t[0] = fetch(0, i.t0); t[1] = fetch(1, i.t1); t[2] = fetch(2, i.t2); t[3] = fetch(3, i.t3);\n"
"  [unroll] for (uint q = 0; q < 4; q++) if (((stg.w >> q) & 1) && t[q].a == 0.0) discard;\n"
"  uint n = min(fin.z & 0xFF, 8), flags = fin.z >> 8;\n"
"  [unroll] for (uint k = 0; k < 16; k++) R[k] = float4(0, 0, 0, 0);\n"
"  R[3] = float4(fogc.rgb, i.fog); R[4] = i.d0; R[5] = i.d1;\n"
"  R[8] = t[0]; R[9] = t[1]; R[10] = t[2]; R[11] = t[3];\n"
"  R[12].a = (fin.w & 0x1F) ? t[0].a : 1.0;\n"
"  for (uint s = 0; s < n; s++) {\n"
"    uint icw = cw[s].x, aicw = cw[s].y, ocw = cw[s].z, aocw = cw[s].w;\n"
"    uint fl = ocw >> 12, afl = aocw >> 12;\n"
"    R[1] = fac0[(flags & 0x010) ? s : 0]; R[2] = fac1[(flags & 0x100) ? s : 0];\n"
"    bool mux = (flags & 1) ? R[12].a >= 0.5 : (((int)(R[12].a * 255.0)) & 1) != 0;\n"
"    float3 A = read_rgb(icw >> 24), B = read_rgb(icw >> 16), C = read_rgb(icw >> 8), D = read_rgb(icw);\n"
"    float aA = read_alpha(aicw >> 24), aB = read_alpha(aicw >> 16), aC = read_alpha(aicw >> 8), aD = read_alpha(aicw);\n"
"    float dab = dot(A, B), dcd = dot(C, D);\n"
"    float3 pab = (fl & 2) ? dab.xxx : A * B, pcd = (fl & 1) ? dcd.xxx : C * D;\n"
"    float3 sum = (fl & 4) ? (mux ? pcd : pab) : pab + pcd;\n"
"    uint mo = fl & 0x38, amo = afl & 0x38;\n"
"    float3 ab = clamp(float3(map_out(pab.x, mo), map_out(pab.y, mo), map_out(pab.z, mo)), -1.0, 1.0);\n"
"    float3 cd = clamp(float3(map_out(pcd.x, mo), map_out(pcd.y, mo), map_out(pcd.z, mo)), -1.0, 1.0);\n"
"    float3 ms = clamp(float3(map_out(sum.x, mo), map_out(sum.y, mo), map_out(sum.z, mo)), -1.0, 1.0);\n"
"    float apab = aA * aB, apcd = aC * aD, asum = (afl & 4) ? (mux ? apcd : apab) : apab + apcd;\n"
"    float aab = clamp(map_out(apab, amo), -1.0, 1.0), acd = clamp(map_out(apcd, amo), -1.0, 1.0);\n"
"    float ams = clamp(map_out(asum, amo), -1.0, 1.0);\n"
"    uint d;\n"
"    d = (ocw >> 4) & 0xF; if (d) { R[d].rgb = ab; if (fl & 0x80) R[d].a = ab.z; }\n"
"    d = ocw & 0xF;        if (d) { R[d].rgb = cd; if (fl & 0x40) R[d].a = cd.z; }\n"
"    d = (ocw >> 8) & 0xF; if (d) R[d].rgb = ms;\n"
"    d = (aocw >> 4) & 0xF; if (d) R[d].a = aab;\n"
"    d = aocw & 0xF;        if (d) R[d].a = acd;\n"
"    d = (aocw >> 8) & 0xF; if (d) R[d].a = ams;\n"
"    R[0] = float4(0, 0, 0, 0);\n"
"  }\n"
"  float4 o;\n"
"  if (fin.x || fin.y) {\n"
"    uint f0 = fin.x, f1 = fin.y, ff = f1 & 0xFF;\n"
"    R[1] = fc0; R[2] = fc1;\n"
"    float3 a = (ff & 0x40) ? 1.0 - R[5].rgb : R[5].rgb;\n"
"    float3 b = (ff & 0x20) ? 1.0 - R[12].rgb : R[12].rgb;\n"
"    R[14] = float4((ff & 0x80) ? saturate(a + b) : a + b, 0.0);\n"
"    float3 E = read_rgb(f1 >> 24), F = read_rgb(f1 >> 16);\n"
"    R[15] = float4(E * F, 0.0);\n"
"    float3 A = read_rgb(f0 >> 24), B = read_rgb(f0 >> 16), C = read_rgb(f0 >> 8), D = read_rgb(f0);\n"
"    o = float4(D + C * (1.0 - A) + B * A, read_alpha(f1 >> 8));\n"
"  } else {\n"
"    o = R[12];\n"
"  }\n"
"  o = saturate(o);\n"
"  int af = (int)tx.w; float v = round(o.a * 255.0), r = tx.z; bool ok;\n"
"  if (af == 0) ok = false; else if (af == 1) ok = v < r; else if (af == 2) ok = v == r;\n"
"  else if (af == 3) ok = v <= r; else if (af == 4) ok = v > r; else if (af == 5) ok = v != r;\n"
"  else if (af == 6) ok = v >= r; else ok = true;\n"
"  if (!ok) discard;\n"
"  return o;\n"
"}\n"
"float4 ps_w(VO i, out float d : SV_Depth) : SV_Target {\n"
"  d = saturate((1.0 / max(i.rw, 1e-30) - wd.x) * wd.y); return ps(i);\n"
"}\n"
/* The same for a vertex program run here (draw_program): w itself, through
 * perspective-correct interpolation, which is exact at the vertices the GPU's
 * clipper makes as well -- where the CPU path recomputes 1/w after its clip. */
"float4 ps_wv(VO i, float wv : TEXCOORD7, out float d : SV_Depth) : SV_Target {\n"
"  d = saturate((wv - wd.x) * wd.y); return ps(i);\n"
"}\n";

/* Colours and fog between a triangle's corners. Kept linear on the screen, a
 * corner at the eye (w near 0, x in the tens of thousands of pixels, three
 * times that on a large surface) leaves them to the GPU's clipper and the
 * road's nearest triangle shows fog colour for a frame. Interpolated with the
 * perspective, as texture coordinates are, they are exact at the clipped
 * corners. RECOMP_GPUBE_PERSP_COLOR=0 keeps them linear. The modifiers decide
 * which values share a register, so prog_hlsl's VO has to carry the same. */
int nv2a_hlsl_persp_color(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_PERSP_COLOR");
        on = !(e && e[0] == '0');
    }
    return on;
}

const char *nv2a_hlsl_full(void)
{
    static char src[sizeof s_hlsl_full];
    static const char *const f[] = { "noperspective float4 d0", "noperspective float4 d1",
                                     "noperspective float fog" };
    int i;

    if (!nv2a_hlsl_persp_color())
        return s_hlsl_full;
    if (!src[0]) {
        memcpy(src, s_hlsl_full, sizeof src);
        for (i = 0; i < 3; i++) {
            char *q = strstr(src, f[i]);
            if (q)
                memset(q, ' ', 13);
        }
    }
    return src;
}

static uint32_t vfld(const uint32_t *w, int dw, int lo, int n)
{
    return (w[dw] >> lo) & ((1u << n) - 1u);
}

typedef struct { char *p; size_t cap, len; } Txt;

static void tx(Txt *t, const char *fmt, ...)
{
    va_list ap;
    int n;
    if (t->len >= t->cap)
        return;
    va_start(ap, fmt);
    n = vsnprintf(t->p + t->len, t->cap - t->len, fmt, ap);
    va_end(ap);
    t->len = n < 0 || (size_t)n >= t->cap - t->len ? t->cap : t->len + (size_t)n;
}

/* One source operand, as dec_src and dec_read take it. */
static void vsrc(Txt *t, const uint32_t *w, int which)
{
    static const char sw[] = "xyzw";
    uint32_t neg, swz, mux, reg, ci = vfld(w, 1, 13, 8);

    if (which == 0) {
        neg = vfld(w, 1, 8, 1); swz = vfld(w, 1, 0, 8);
        mux = vfld(w, 2, 26, 2); reg = vfld(w, 2, 28, 4);
    } else if (which == 1) {
        neg = vfld(w, 2, 25, 1); swz = vfld(w, 2, 17, 8);
        mux = vfld(w, 2, 11, 2); reg = vfld(w, 2, 13, 4);
    } else {
        neg = vfld(w, 2, 10, 1); swz = vfld(w, 2, 2, 8);
        mux = vfld(w, 3, 28, 2);
        reg = (vfld(w, 2, 0, 2) << 2) | vfld(w, 3, 30, 2);
    }
    tx(t, neg ? "(-(" : "((");
    if (mux == 1) {                             /* a temp; 12 is oPos, past it R0 */
        if (reg == 12) tx(t, "op");
        else           tx(t, "r%u", reg < 12 ? reg : 0u);
    } else if (mux == 2) {
        tx(t, "i.v%u", vfld(w, 1, 9, 4));
    } else if (vfld(w, 3, 1, 1)) {              /* c[ci + a0.x], out of range c[0] */
        tx(t, "cr(%u + a0)", ci);
    } else {
        tx(t, "c[%u]", ci < NV2A_VSH_CONSTANTS ? ci : 0u);
    }
    tx(t, ").%c%c%c%c)", sw[(swz >> 6) & 3], sw[(swz >> 4) & 3], sw[(swz >> 2) & 3], sw[swz & 3]);
}

static const char *vmask(uint32_t m, char out[6])
{
    int n = 0;
    out[n++] = '.';
    if (m & 8) out[n++] = 'x';
    if (m & 4) out[n++] = 'y';
    if (m & 2) out[n++] = 'z';
    if (m & 1) out[n++] = 'w';
    out[n] = 0;
    return out;
}

/* A temp register by number, as the interpreter writes it: 12 is oPos, past
 * it nothing. */
static const char *vtemp(uint32_t r, char out[8])
{
    if (r == 12) return "op";
    if (r < 12) { snprintf(out, 8, "r%u", r); return out; }
    return NULL;
}

/* The program as HLSL: prog() is vsh_run_dec, main the vertex shader, cs the
 * compute shader the check runs. 0 if it did not fit. */
size_t nv2a_hlsl_prog(const Nv2aProgramBatch *pb, char *buf, size_t cap)
{
    Txt t = { buf, cap, 0 };
    const char *np = nv2a_hlsl_persp_color() ? "" : "noperspective ";
    uint32_t k, a;

    { /* The NV2A's 1/16-pixel grid, as the CPU rasteriser applies it
         * (nv2a_pb_exec.c, subpixel_snap_on); RECOMP_SUBPIXEL_SNAP=0 off. */
        const char *e = getenv("RECOMP_SUBPIXEL_SNAP");
        tx(&t, "#define SNAP %d\n", !(e && e[0] == '0'));
    }
    { /* A vertex's depth as it is, for the clipper to cut the triangle at the
         near plane and interpolate it as the CPU rasteriser does
         (raster_xf_clipped: z * w, clipped, then divided); the rasteriser
         clamps each pixel's depth to the viewport's 0..1 (depth clip is off).
         Clamped per vertex before clipping, a triangle reaching behind the
         eye -- the river below the van in the driving missions' Paris --
         took 0 or 1 at that corner and wrong depths across, lost the depth
         test and vanished and came back as the view moved.
         RECOMP_GPUBE_Z_SATURATE=1 clamps per vertex, as before. */
        const char *e = getenv("RECOMP_GPUBE_Z_SATURATE");
        tx(&t, "#define ZSAT %d\n", e && e[0] == '1');
    }
    tx(&t,
       "cbuffer C : register(b0) { float4 vp; float4 tx; float4 wd; };\n"
       "cbuffer P : register(b2) { float4 c[%u]; float4 pa; float4 pf; float4 cf; };\n"
       "struct VI {\n", NV2A_VSH_CONSTANTS);
    for (a = 0; a < NV2A_VSH_INPUTS; a++)
        if ((pb->input_mask >> a) & 1)
            tx(&t, "  float4 v%u : ATTR%u;\n", a, a);
    if (!pb->input_mask)
        tx(&t, "  uint pad_ : PADDING;\n"); /* never read; VI cannot be empty */
    tx(&t,
       "};\n"
       "struct VX { float4 pos, d0, d1, fog, t0, t1, t2, t3; };\n"
       "struct VO { float4 p : SV_Position; %sfloat4 d0 : COLOR0;\n"
       "  %sfloat4 d1 : COLOR1; %sfloat fog : TEXCOORD9;\n"
       "  float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3;\n"
       "  noperspective float rw : TEXCOORD6; float wv : TEXCOORD7; float2 cd : CLIPDIST; };\n"
       "float4 cr(int i) { return c[(i < 0 || i >= %u) ? 0 : i]; }\n"
       "#define INF asfloat(0x7F800000u)\n"
       /* run_ilu, case by case */
       "float rcp_(float x) { precise float r = 1.0 / x; return x == 0.0 ? INF : r; }\n"
       "float rcc_(float x) {\n"
       "  precise float f = 1.0 / x;\n"
       "  if (abs(f) < 5.42101e-20) f = f < 0.0 ? -5.42101e-20 : 5.42101e-20;\n"
       "  if (abs(f) > 1.884467e19) f = f < 0.0 ? -1.884467e19 : 1.884467e19;\n"
       "  return f;\n"
       "}\n"
       "float4 vexp(float x) { precise float fl = floor(x); return float4(exp2(fl), x - fl, exp2(x), 1.0); }\n"
       "float4 vlog(float x) {\n"
       "  precise float ax = abs(x);\n"
       "  if (ax == 0.0) return float4(-INF, 1.0, -INF, 1.0);\n"
       "  precise float e = floor(log2(ax));\n"
       "  return float4(e, ax / exp2(e), log2(ax), 1.0);\n"
       "}\n"
       /* powf: x^0 is 1 for any x, 0^p is 0 above 0 and inf below; the
        * GPU's exp2(p * log2(x)) gives NaN for 0^0. */
       "float cpow(float x, float p) {\n"
       "  if (p == 0.0) return 1.0;\n"
       "  if (x == 0.0) return p < 0.0 ? INF : 0.0;\n"
       "  return pow(x, p);\n"
       "}\n"
       "float4 vlit(float4 c) {\n"
       "  float nl = c.x > 0.0 ? c.x : 0.0, nh = c.y > 0.0 ? c.y : 0.0;\n"
       "  float p = c.w < -127.9961 ? -127.9961 : (c.w > 127.9961 ? 127.9961 : c.w);\n"
       "  return float4(1.0, nl, c.x > 0.0 ? cpow(nh, p) : 0.0, 1.0);\n"
       "}\n"
       /* the colour clamp: NaN reads as 0 */
       "float4 c01(float4 v) { return v > 1.0 ? 1.0 : (v >= 0.0 ? v : 0.0); }\n"
       /* fog_factor */
       "float fogf(float d) {\n"
       "  if (pf.x == 0.0) return 1.0;\n"
       "  uint m = (uint)pf.y; precise float f;\n"
       "  if (m == 0x800 || m == 0x802) f = pf.z + exp2(d * pf.w * 16.0) - 1.5;\n"
       "  else if (m == 0x801 || m == 0x803) f = pf.z + exp2(-d * d * pf.w * pf.w * 32.0) - 1.5;\n"
       "  else f = pf.z + d * pf.w - 1.0;\n"
       "  if (m == 0x802 || m == 0x803 || m == 0x804) f = abs(f);\n"
       "  if ((asuint(f) & 0x7fffffffu) > 0x7f800000u) f = 1.0;   /* NaN */\n"
       "  return f < 0.0 ? 0.0 : (f > 1.0 ? 1.0 : f);\n"
       "}\n"
       "VX prog(VI i) {\n"
       "  precise float4 r0 = 0, r1 = 0, r2 = 0, r3 = 0, r4 = 0, r5 = 0;\n"
       "  precise float4 r6 = 0, r7 = 0, r8 = 0, r9 = 0, r10 = 0, r11 = 0, op = 0;\n"
       "  precise float4 o1 = 0, o2 = 0, o3 = float4(0, 0, 0, 1), o4 = float4(0, 0, 0, 1);\n"
       "  precise float4 o5 = cf, o6 = 0, o7 = 0, o8 = 0, o9 = float4(0, 0, 0, 1);\n"
       "  precise float4 o10 = float4(0, 0, 0, 1), o11 = float4(0, 0, 0, 1), o12 = float4(0, 0, 0, 1);\n"
       "  int a0 = 0;\n", np, np, np, NV2A_VSH_CONSTANTS);

    for (k = 0; k < pb->length; k++) {
        const uint32_t *w = pb->program[k];
        uint32_t mac = vfld(w, 1, 21, 4), ilu = vfld(w, 1, 25, 3);
        uint32_t mac_mask = vfld(w, 3, 24, 4), ilu_mask = vfld(w, 3, 16, 4);
        uint32_t tdst = vfld(w, 3, 20, 4), omask = vfld(w, 3, 12, 4);
        uint32_t oaddr = vfld(w, 3, 3, 8);
        char m[6], nb[8];
        const char *d;

        tx(&t, "  { /* %u: %08X %08X %08X */\n    precise float4 A = ", k, w[1], w[2], w[3]);
        vsrc(&t, w, 0);
        tx(&t, ", B = ");
        vsrc(&t, w, 1);
        tx(&t, ", C = ");
        vsrc(&t, w, 2);
        tx(&t, ";\n    precise float4 M = 0, I = 0;\n");
        switch (mac) {                             /* run_mac */
        case 0:  break;
        case 2:  tx(&t, "    M = A * B;\n"); break;
        case 3:  tx(&t, "    M = A + C;\n"); break;
        case 4:  tx(&t, "    M = A * B; M = M + C;\n"); break;
        case 5:  tx(&t, "    { precise float s = A.x * B.x + A.y * B.y + A.z * B.z; M = s.xxxx; }\n"); break;
        case 6:  tx(&t, "    { precise float s = A.x * B.x + A.y * B.y + A.z * B.z + B.w; M = s.xxxx; }\n"); break;
        case 7:  tx(&t, "    { precise float s = A.x * B.x + A.y * B.y + A.z * B.z + A.w * B.w; M = s.xxxx; }\n"); break;
        case 8:  tx(&t, "    M = float4(1.0, A.y * B.y, A.z, B.w);\n"); break;
        case 9:  tx(&t, "    M = A < B ? A : B;\n"); break;
        case 10: tx(&t, "    M = A >= B ? A : B;\n"); break;
        case 11: tx(&t, "    M = A < B ? 1.0 : 0.0;\n"); break;
        case 12: tx(&t, "    M = A >= B ? 1.0 : 0.0;\n"); break;
        case 13: tx(&t, "    M = A; a0 = (int)floor(A.x + 0.001);\n"); break;
        default: tx(&t, "    M = A;\n"); break;   /* mov, and 14/15 as the C leaves them */
        }
        switch (ilu) {                             /* run_ilu */
        case 0:  break;
        case 2:  tx(&t, "    I = rcp_(C.x).xxxx;\n"); break;
        case 3:  tx(&t, "    I = rcc_(C.x).xxxx;\n"); break;
        case 4:  tx(&t, "    { precise float s = sqrt(abs(C.x)); s = 1.0 / s; I = s.xxxx; }\n"); break;
        case 5:  tx(&t, "    I = vexp(C.x);\n"); break;
        case 6:  tx(&t, "    I = vlog(C.x);\n"); break;
        case 7:  tx(&t, "    I = vlit(C);\n"); break;
        default: tx(&t, "    I = C;\n"); break;   /* mov */
        }
        /* The writes, in the interpreter's order: MAC temp, ILU temp (R1 when
         * paired with any MAC op), then the output. */
        if (mac && mac != 13 && mac_mask && (d = vtemp(tdst, nb)) != NULL)
            tx(&t, "    %s%s = M%s;\n", d, vmask(mac_mask, m), m);
        if (ilu && ilu_mask && (d = vtemp(mac ? 1u : tdst, nb)) != NULL)
            tx(&t, "    %s%s = I%s;\n", d, vmask(ilu_mask, m), m);
        if (omask && vfld(w, 3, 11, 1) && oaddr < 13) {   /* to c[]: never sent here */
            const char *src = vfld(w, 3, 2, 1) ? "I" : "M";
            if (oaddr == 0) tx(&t, "    op%s = %s%s;\n", vmask(omask, m), src, m);
            else            tx(&t, "    o%u%s = %s%s;\n", oaddr, vmask(omask, m), src, m);
        }
        tx(&t, "  }\n");
    }
    tx(&t,
       "  VX x;\n"
       "  x.pos = op; x.d0 = c01(o3); x.d1 = c01(o4); x.fog = o5;\n"
       "  x.t0 = o9; x.t1 = o10; x.t2 = o11; x.t3 = o12;\n"
       "  return x;\n"
       "}\n"
       /* transform_vertex, backend_full_from_xf, the full vertex shader, and
        * the two near planes as clip distances (xf_clip_dist: w = 1e-3, and
        * screen z = near z). w > 0 takes the full shader's w exactly; a w at
        * or behind the eye stays as it is for the clipper. */
       "VO main(VI i) {\n"
       "  VX x = prog(i);\n"
       "  precise float4 pos = x.pos;\n"
       "  if (asuint(pos.w) == 0u) pos.w = 1.0;\n"
       "  pos.x = pos.x * pa.x; pos.y = pos.y * pa.y;\n"
       "  precise float w = pos.w, rhw = 1.0 / w;\n"
       "  precise float wc = w > 0.0 ? 1.0 / max(rhw, 1e-20) : w;\n"
       "  if (SNAP) pos.xy = trunc(pos.xy * 16.0) / 16.0;\n"
       "  precise float sx = pos.x * vp.x - 1.0, sy = 1.0 + pos.y * vp.y, sz = pos.z * vp.z;\n"
       "  if (ZSAT) sz = saturate(sz);\n"
       "  precise float zd = pos.z * w - pa.z * w;\n"
       "  VO o;\n"
       "  o.p = float4(sx * wc, sy * wc, sz * wc, wc);\n"
       "  o.d0 = x.d0; o.d1 = x.d1; o.fog = fogf(x.fog.x);\n"
       "  o.t0 = x.t0; o.t1 = x.t1; o.t2 = x.t2; o.t3 = x.t3;\n"
       "  o.rw = rhw; o.wv = w;\n"
       "  o.cd = float2(w - 1e-3, pa.w != 0.0 ? zd : 1.0);\n"
       "  if ((asuint(o.cd.x) & 0x7f800000u) == 0x7f800000u\n"
       "      || (asuint(zd) & 0x7f800000u) == 0x7f800000u) o.cd = -1.0;   /* no position at all */\n"
       "  return o;\n"
       "}\n"
       /* Only when cs is compiled (compile_cached defines ENTRY_<entry>): vkd3d,
        * Wine's compiler, gives up on the whole file at this buffer's store. */
       "#ifdef ENTRY_cs\n"
       "StructuredBuffer<float4> cin : register(t0);\n"
       "RWStructuredBuffer<VX> cout : register(u0);\n"
       "[numthreads(64, 1, 1)] void cs(uint3 id : SV_DispatchThreadID) {\n"
       "  VI i;\n");
    for (a = 0; a < NV2A_VSH_INPUTS; a++)
        if ((pb->input_mask >> a) & 1)
            tx(&t, "  i.v%u = cin[id.x * 16 + %u];\n", a, a);
    if (!pb->input_mask)
        tx(&t, "  i.pad_ = 0;\n");
    tx(&t, "  cout[id.x] = prog(i);\n}\n#endif\n");
    return t.len < t.cap ? t.len : 0;
}

static void psh_emit_in(Txt *t, uint32_t b, int is_rgb)
{
    static const char *const z3[] = {
        "float3(0,0,0)", "float3(1,1,1)", "float3(-1,-1,-1)", "float3(1,1,1)",
        "float3(-0.5,-0.5,-0.5)", "float3(0.5,0.5,0.5)", "float3(0,0,0)", "float3(0,0,0)"
    };
    static const char *const z1[] = { "0.0", "1.0", "-1.0", "1.0", "-0.5", "0.5", "0.0", "0.0" };
    uint32_t reg = b & 0xFu, is_a = (b >> 4) & 1u, m = (b >> 5) & 7u;
    char src[16];

    if (reg == 0) {
        tx(t, "%s", is_rgb ? z3[m] : z1[m]);
        return;
    }
    snprintf(src, sizeof src, "r%u.%s", reg, is_rgb ? (is_a ? "aaa" : "rgb") : (is_a ? "a" : "b"));
    switch (m) {
    case 0: tx(t, "max(%s,0.0)", src); break;
    case 1: tx(t, "(1.0-saturate(%s))", src); break;
    case 2: tx(t, "(2.0*max(%s,0.0)-1.0)", src); break;
    case 3: tx(t, "(-2.0*max(%s,0.0)+1.0)", src); break;
    case 4: tx(t, "(max(%s,0.0)-0.5)", src); break;
    case 5: tx(t, "(-max(%s,0.0)+0.5)", src); break;
    case 6: tx(t, "%s", src); break;
    default: tx(t, "(-%s)", src); break;
    }
}

static void psh_emit_out(Txt *t, const char *expr, uint32_t mo)
{
    switch (mo) {
    case 0x08: tx(t, "clamp((%s)-0.5,-1.0,1.0)", expr); break;
    case 0x10: tx(t, "clamp((%s)*2.0,-1.0,1.0)", expr); break;
    case 0x18: tx(t, "clamp(((%s)-0.5)*2.0,-1.0,1.0)", expr); break;
    case 0x20: tx(t, "clamp((%s)*4.0,-1.0,1.0)", expr); break;
    case 0x30: tx(t, "clamp((%s)*0.5,-1.0,1.0)", expr); break;
    default:   tx(t, "clamp(%s,-1.0,1.0)", expr); break;
    }
}

size_t nv2a_hlsl_psh(const PshKey *k, char *buf, size_t cap)
{
    static const char comp[] = "xyzw";
    Txt t = { buf, cap, 0 };
    const char *np = nv2a_hlsl_persp_color() ? "" : "noperspective ";
    uint32_t s, q, j;

    tx(&t,
       "cbuffer C : register(b0) { float4 vp; float4 tx; float4 wd; };\n"
       "cbuffer F : register(b1) {\n"
       "  uint4 cw[8]; float4 fac0[8]; float4 fac1[8];\n"
       "  uint4 fin; float4 fc0, fc1; float4 fogc; uint4 stg; float4 tsc[4];\n"
       "};\n"
       "struct VO { float4 p : SV_Position; %sfloat4 d0 : COLOR0;\n"
       "  %sfloat4 d1 : COLOR1; %sfloat fog : TEXCOORD9;\n"
       "  float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3;\n"
       "  noperspective float rw : TEXCOORD6; };\n"
       "Texture2D tx2[4] : register(t0); TextureCube txc[4] : register(t4); SamplerState sm[4] : register(s0);\n",
       np, np, np);

    tx(&t, "float4 ps(VO i%s%s%s) : SV_Target {\n",
       /* with cd too: SPIR-V links by order, and wv comes before it in the vertex shader */
       (k->wbuf_mode & 3u) == 2 || (k->wbuf_mode & PSH_CLIP) ? ", float wv : TEXCOORD7" : "",
       (k->wbuf_mode & PSH_CLIP) ? ", float2 cd : TEXCOORD8" : "",
       (k->wbuf_mode & 3u) ? ", out float d : SV_Depth" : "");
    if ((k->wbuf_mode & PSH_CLIP))
        tx(&t, "  clip(cd);\n");
    if ((k->wbuf_mode & 3u) == 1)
        tx(&t, "  d = saturate((1.0 / max(i.rw, 1e-30) - wd.x) * wd.y);\n");
    else if ((k->wbuf_mode & 3u) == 2)
        tx(&t, "  d = saturate((wv - wd.x) * wd.y);\n");

    for (s = 0; s < 4; s++) {
        uint32_t mode = (k->stage_program >> (s * 5)) & 0x1Fu;
        int valid = ((k->stage_valid >> s) & 1u) != 0;
        int is_cube = ((k->cube_mask >> s) & 1u) != 0;
        if (mode == 0) {
            tx(&t, "  float4 t%u = float4(0,0,0,1);\n", s);
        } else if (mode == 1 || mode == 2) {
            if (!valid)
                tx(&t, "  float4 t%u = float4(1,1,1,1);\n", s);
            else
                tx(&t, "  float q%u = i.t%u.w != 0.0 ? i.t%u.w : 1.0;\n"
                       "  float4 t%u = tx2[%u].Sample(sm[%u], (i.t%u.xy / q%u) * tsc[%u].xy);\n",
                   s, s, s, s, s, s, s, s, s);
        } else if (mode == 3) {
            if (!valid)
                tx(&t, "  float4 t%u = float4(1,1,1,1);\n", s);
            else if (is_cube)
                tx(&t, "  float4 t%u = txc[%u].Sample(sm[%u], i.t%u.xyz);\n", s, s, s, s);
            else
                tx(&t, "  float4 t%u = tx2[%u].Sample(sm[%u], i.t%u.xy * tsc[%u].xy);\n", s, s, s, s, s);
        } else if (mode == 4) {
            tx(&t, "  float4 t%u = saturate(i.t%u);\n", s, s);
        } else if (mode == 5) {
            for (j = 0; j < 4; j++) {
                int ge = ((k->clip_plane_mode >> (s * 4 + j)) & 1u) != 0;
                tx(&t, "  if (i.t%u.%c %s 0.0) discard;\n", s, comp[j], ge ? ">=" : "<");
            }
            tx(&t, "  float4 t%u = float4(0,0,0,0);\n", s);
        } else {
            tx(&t, "  float4 t%u = float4(0,0,0,0);\n", s);
        }
    }
    for (q = 0; q < 4; q++)
        if ((k->alpha_kill >> q) & 1u)
            tx(&t, "  if (t%u.a == 0.0) discard;\n", q);

    tx(&t,
       "  float4 r1 = 0, r2 = 0, r3 = float4(fogc.rgb, i.fog), r4 = i.d0, r5 = i.d1;\n"
       "  float4 r6 = 0, r7 = 0, r8 = t0, r9 = t1, r10 = t2, r11 = t3;\n"
       "  float4 r12 = float4(0, 0, 0, %s);\n"
       "  float4 r13 = 0, r14 = 0, r15 = 0;\n",
       (k->stage_program & 0x1Fu) ? "t0.a" : "1.0");

    for (s = 0; s < k->n_stages; s++) {
        uint32_t icw = k->cw[s][0], aicw = k->cw[s][1], ocw = k->cw[s][2], aocw = k->cw[s][3];
        uint32_t fl = ocw >> 12, afl = aocw >> 12;
        uint32_t d_ab = (ocw >> 4) & 0xFu, d_cd = ocw & 0xFu, d_ms = (ocw >> 8) & 0xFu;
        uint32_t d_aab = (aocw >> 4) & 0xFu, d_acd = aocw & 0xFu, d_ams = (aocw >> 8) & 0xFu;
        int need_rgb = d_ab || d_cd || d_ms;
        int need_alp = d_aab || d_acd || d_ams;
        int need_mux = (d_ms && (fl & 4u)) || (d_ams && (afl & 4u));

        tx(&t, "  {\n    r1 = fac0[%u]; r2 = fac1[%u];\n",
           (k->flags & 0x010u) ? s : 0u, (k->flags & 0x100u) ? s : 0u);
        if (need_mux) {
            if (k->flags & 1u)
                tx(&t, "    bool mux = r12.a >= 0.5;\n");
            else
                tx(&t, "    bool mux = (((int)(r12.a * 255.0)) & 1) != 0;\n");
        }
        if (need_rgb) {
            uint32_t mo = fl & 0x38u;
            if (d_ab || d_ms) {
                tx(&t, "    float3 A = "); psh_emit_in(&t, icw >> 24, 1);
                tx(&t, ", B = "); psh_emit_in(&t, icw >> 16, 1); tx(&t, ";\n");
                tx(&t, "    float3 pab = %s;\n", (fl & 2u) ? "dot(A,B).xxx" : "(A*B)");
            }
            if (d_cd || d_ms) {
                tx(&t, "    float3 C = "); psh_emit_in(&t, icw >> 8, 1);
                tx(&t, ", D = "); psh_emit_in(&t, icw, 1); tx(&t, ";\n");
                tx(&t, "    float3 pcd = %s;\n", (fl & 1u) ? "dot(C,D).xxx" : "(C*D)");
            }
            if (d_ab) { tx(&t, "    float3 ab = "); psh_emit_out(&t, "pab", mo); tx(&t, ";\n"); }
            if (d_cd) { tx(&t, "    float3 cd = "); psh_emit_out(&t, "pcd", mo); tx(&t, ";\n"); }
            if (d_ms) {
                tx(&t, "    float3 ms = ");
                psh_emit_out(&t, (fl & 4u) ? "(mux ? pcd : pab)" : "(pab + pcd)", mo);
                tx(&t, ";\n");
            }
        }
        if (need_alp) {
            uint32_t amo = afl & 0x38u;
            if (d_aab || d_ams) {
                tx(&t, "    float aA = "); psh_emit_in(&t, aicw >> 24, 0);
                tx(&t, ", aB = "); psh_emit_in(&t, aicw >> 16, 0); tx(&t, ";\n");
                tx(&t, "    float apab = aA * aB;\n");
            }
            if (d_acd || d_ams) {
                tx(&t, "    float aC = "); psh_emit_in(&t, aicw >> 8, 0);
                tx(&t, ", aD = "); psh_emit_in(&t, aicw, 0); tx(&t, ";\n");
                tx(&t, "    float apcd = aC * aD;\n");
            }
            if (d_aab) { tx(&t, "    float aab = "); psh_emit_out(&t, "apab", amo); tx(&t, ";\n"); }
            if (d_acd) { tx(&t, "    float acd = "); psh_emit_out(&t, "apcd", amo); tx(&t, ";\n"); }
            if (d_ams) {
                tx(&t, "    float ams = ");
                psh_emit_out(&t, (afl & 4u) ? "(mux ? apcd : apab)" : "(apab + apcd)", amo);
                tx(&t, ";\n");
            }
        }
        if (d_ab) {
            tx(&t, "    r%u.rgb = ab;\n", d_ab);
            if (fl & 0x80u) tx(&t, "    r%u.a = ab.z;\n", d_ab);
        }
        if (d_cd) {
            tx(&t, "    r%u.rgb = cd;\n", d_cd);
            if (fl & 0x40u) tx(&t, "    r%u.a = cd.z;\n", d_cd);
        }
        if (d_ms) tx(&t, "    r%u.rgb = ms;\n", d_ms);
        if (d_aab) tx(&t, "    r%u.a = aab;\n", d_aab);
        if (d_acd) tx(&t, "    r%u.a = acd;\n", d_acd);
        if (d_ams) tx(&t, "    r%u.a = ams;\n", d_ams);
        tx(&t, "  }\n");
    }

    if (k->final0 || k->final1) {
        uint32_t f0 = k->final0, f1 = k->final1, ff = f1 & 0xFFu;
        tx(&t, "  r1 = fc0; r2 = fc1;\n");
        tx(&t, "  {\n    float3 fa = %s, fb = %s;\n",
           (ff & 0x40u) ? "(1.0 - r5.rgb)" : "r5.rgb",
           (ff & 0x20u) ? "(1.0 - r12.rgb)" : "r12.rgb");
        tx(&t, "    r14 = float4(%s, 0.0);\n",
           (ff & 0x80u) ? "saturate(fa + fb)" : "(fa + fb)");
        tx(&t, "    float3 fE = "); psh_emit_in(&t, f1 >> 24, 1);
        tx(&t, ", fF = "); psh_emit_in(&t, f1 >> 16, 1); tx(&t, ";\n");
        tx(&t, "    r15 = float4(fE * fF, 0.0);\n");
        tx(&t, "    float3 fA = "); psh_emit_in(&t, f0 >> 24, 1);
        tx(&t, ", fB = "); psh_emit_in(&t, f0 >> 16, 1);
        tx(&t, ", fC = "); psh_emit_in(&t, f0 >> 8, 1);
        tx(&t, ", fD = "); psh_emit_in(&t, f0, 1); tx(&t, ";\n");
        tx(&t, "    float fAl = "); psh_emit_in(&t, f1 >> 8, 0); tx(&t, ";\n");
        tx(&t, "    float4 o = saturate(float4(fD + fC * (1.0 - fA) + fB * fA, fAl));\n");
    } else {
        tx(&t, "  {\n    float4 o = saturate(r12);\n");
    }

    if (k->alpha_func < 7u) {
        static const char *const ops[] = { NULL, "<", "==", "<=", ">", "!=", ">=" };
        if (k->alpha_func == 0u)
            tx(&t, "    discard;\n");
        else
            tx(&t, "    if (!(round(o.a * 255.0) %s tx.z)) discard;\n", ops[k->alpha_func]);
    }
    tx(&t, "    return o;\n  }\n}\n");
    return t.len < t.cap ? t.len : 0;
}

size_t nv2a_hlsl_ffp(char *buf, size_t cap)
{
    Txt t = { buf, cap, 0 };
    const char *np = nv2a_hlsl_persp_color() ? "" : "noperspective ";
    const char *e_snap, *e_zsat;

    /* Here, not above: this is called for every draw, and getenv is slow. */
    e_snap = getenv("RECOMP_SUBPIXEL_SNAP");
    e_zsat = getenv("RECOMP_GPUBE_Z_SATURATE");
    tx(&t, "#define SNAP %d\n#define ZSAT %d\n",
       !(e_snap && e_snap[0] == '0'), e_zsat && e_zsat[0] == '1');
    tx(&t,
       "cbuffer C : register(b0) { float4 vp; float4 tx; float4 wd; };\n"
       "cbuffer FFP : register(b2) {\n"
       "  float4 composite[4]; float4 mv[4]; float4 inv_mv[4];\n"
       "  float4 tex_mat[16]; float4 tg_plane[12];\n"
       "  float4 vp_off; float4 pa; float4 pf; float4 fog_plane;\n"
       "  float4 scene_amb; float4 mat_emiss;\n"
       "  uint4 flags; uint4 tg_mode[4];\n"
       "  float4 light_amb[8]; float4 light_dif[8]; float4 light_pos[8]; float4 light_att[8];\n"
       "};\n"
       "struct VI {\n"
       "  float4 pos : ATTR0; float4 nrm : ATTR1; float4 col : ATTR2; float4 spec : ATTR3;\n"
       "  float4 t0 : ATTR4; float4 t1 : ATTR5; float4 t2 : ATTR6; float4 t3 : ATTR7;\n"
       "};\n"
       "struct VO { float4 p : SV_Position; %sfloat4 d0 : COLOR0;\n"
       "  %sfloat4 d1 : COLOR1; %sfloat fog : TEXCOORD9;\n"
       "  float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3;\n"
       "  noperspective float rw : TEXCOORD6; float wv : TEXCOORD7; float2 cd : CLIPDIST; };\n"
       "float rcc_(float x) {\n"
       "  precise float f = 1.0 / x;\n"
       "  if (abs(f) < 5.42101e-20) f = f < 0.0 ? -5.42101e-20 : 5.42101e-20;\n"
       "  if (abs(f) > 1.884467e19) f = f < 0.0 ? -1.884467e19 : 1.884467e19;\n"
       "  return f;\n"
       "}\n"
       "float4 c01(float4 v) { return v > 1.0 ? 1.0 : (v >= 0.0 ? v : 0.0); }\n"
       "float fogf(float d) {\n"
       "  if (pf.x == 0.0) return 1.0;\n"
       "  uint m = (uint)pf.y;\n"
       "  if ((asuint(d) & 0x7fffffffu) == 0x7f800000u) return (m == 0x801u || m == 0x802u || m == 0x803u) ? 0.0 : 1.0;\n"
       "  precise float f;\n"
       "  if (m == 0x800u || m == 0x802u) f = pf.z + exp2(d * pf.w * 16.0) - 1.5;\n"
       "  else if (m == 0x801u || m == 0x803u) f = pf.z + exp2(-d * d * pf.w * pf.w * 32.0) - 1.5;\n"
       "  else f = pf.z + d * pf.w - 1.0;\n"
       "  if (m == 0x802u || m == 0x803u || m == 0x804u) f = abs(f);\n"
       "  if ((asuint(f) & 0x7fffffffu) > 0x7f800000u) f = 1.0;   /* NaN */\n"
       "  return f < 0.0 ? 0.0 : (f > 1.0 ? 1.0 : f);\n"
       "}\n"
       "void tg_axis(uint md, uint ax, float4 pl, float3 u_eye, float3 tn, float3 tr, float3 ts, inout float4 t) {\n"
       "  float v;\n"
       "  if (md == 0x2400u) v = pl.w + dot(pl.xyz, u_eye);\n"
       "  else if (md == 0x8511u) v = (ax == 0u) ? tn.x : ((ax == 1u) ? tn.y : tn.z);\n"
       "  else if (md == 0x8512u) v = (ax == 0u) ? tr.x : ((ax == 1u) ? tr.y : tr.z);\n"
       "  else if (md == 0x2402u && ax < 2u) v = (ax == 0u) ? ts.x : ts.y;\n"
       "  else return;\n"
       "  if (ax == 0u) t.x = v; else if (ax == 1u) t.y = v; else t.z = v;\n"
       "}\n",
       np, np, np);
    tx(&t,
       "VO main(VI i) {\n"
       "  precise float4 clip = float4(\n"
       "    dot(composite[0], i.pos), dot(composite[1], i.pos),\n"
       "    dot(composite[2], i.pos), dot(composite[3], i.pos));\n"
       "  precise float w = clip.w;\n"
       "  precise float rcw = rcc_(w);\n"
       "  precise float3 pos = clip.xyz * rcw + vp_off.xyz;\n"
       "  pos.x = pos.x * pa.x; pos.y = pos.y * pa.y;\n"
       "  precise float rhw = 1.0 / w;\n"
       "  precise float wc = w > 0.0 ? 1.0 / max(rhw, 1e-20) : w;\n"
       "  if (SNAP) pos.xy = trunc(pos.xy * 16.0) / 16.0;\n"
       "  precise float sx = pos.x * vp.x - 1.0, sy = 1.0 + pos.y * vp.y, sz = pos.z * vp.z;\n"
       "  if (ZSAT) sz = saturate(sz);\n"
       "  precise float zd = pos.z * w - pa.z * w;\n"
       "  float4 d0 = c01(i.col);\n"
       "  if ((flags.x & 3u) == 3u) {\n"
       "    float3 e = float3(\n"
       "      mv[0].x * i.pos.x + mv[0].y * i.pos.y + mv[0].z * i.pos.z + mv[0].w,\n"
       "      mv[1].x * i.pos.x + mv[1].y * i.pos.y + mv[1].z * i.pos.z + mv[1].w,\n"
       "      mv[2].x * i.pos.x + mv[2].y * i.pos.y + mv[2].z * i.pos.z + mv[2].w);\n"
       "    float3 n = float3(dot(mv[0].xyz, i.nrm.xyz), dot(mv[1].xyz, i.nrm.xyz), dot(mv[2].xyz, i.nrm.xyz));\n"
       "    float nlen = length(n);\n"
       "    if (nlen > 1e-8) n /= nlen;\n"
       "    if ((flags.x & 32u) != 0u && dot(n, e) > 0.0) n = -n;\n"
       "    float3 rgb = scene_amb.rgb;\n"
       "    uint cm = flags.z;\n"
       "    uint from = ((cm >> 2) & 3u) != 0u ? ((cm >> 2) & 3u) : (cm & 3u);\n"
       "    if (from == 1u) { if ((flags.x & 4u) != 0u) rgb += mat_emiss.rgb * i.col.rgb; }\n"
       "    else if (from != 0u) { if ((flags.x & 8u) != 0u) rgb += mat_emiss.rgb * i.spec.rgb; }\n"
       "    uint lm = flags.y;\n"
       "    bool vc_a = ((flags.x & 4u) != 0u) && (((cm >> 2) & 3u) == 1u);\n"
       "    bool vc_d = ((flags.x & 4u) != 0u) && (((cm >> 4) & 3u) == 1u);\n"
       "    for (uint li = 0u; li < 8u; li++) {\n"
       "      uint kind = (lm >> (2u * li)) & 3u;\n"
       "      if (kind == 0u) continue;\n"
       "      float3 l; float att = 1.0;\n"
       "      if (kind == 1u) { l = light_pos[li].xyz; }\n"
       "      else {\n"
       "        l = light_pos[li].xyz - e;\n"
       "        float d = length(l), rng = light_pos[li].w;\n"
       "        if (d > rng && rng > 0.0) continue;\n"
       "        if (d > 1e-8) l /= d;\n"
       "        att = light_att[li].x + light_att[li].y * d + light_att[li].z * d * d;\n"
       "        att = att > 1e-8 ? 1.0 / att : 1.0;\n"
       "      }\n"
       "      float ndl = max(dot(n, l), 0.0);\n"
       "      float3 amb = light_amb[li].rgb, dif = light_dif[li].rgb;\n"
       "      if (vc_a) amb *= i.col.rgb;\n"
       "      if (vc_d) dif *= i.col.rgb;\n"
       "      rgb += att * (amb + dif * ndl);\n"
       "    }\n"
       "    d0 = c01(float4(rgb, vc_d ? i.col.a : scene_amb.a));\n"
       "  }\n");
    tx(&t,
       "  float4 t0 = i.t0, t1 = i.t1, t2 = i.t2, t3 = i.t3;\n"
       "  if (flags.w != 0u) {\n"
       "    bool known = false, tg_abort = false;\n"
       "    float3 tn = 0, tr = 0, ts = 0;\n"
       "    float3 u_eye = float3(dot(mv[0], i.pos), dot(mv[1], i.pos), dot(mv[2], i.pos));\n"
       "    [unroll] for (uint st = 0u; st < 4u; st++) {\n"
       "      if (tg_abort) break;\n"
       "      uint m0 = tg_mode[st].x, m1 = tg_mode[st].y, m2 = tg_mode[st].z;\n"
       "      [unroll] for (uint ax = 0u; ax < 3u; ax++) {\n"
       "        uint md = (ax == 0u) ? m0 : ((ax == 1u) ? m1 : m2);\n"
       "        bool need_n = (md == 0x8511u || md == 0x8512u || (md == 0x2402u && ax < 2u));\n"
       "        if (need_n && !known) {\n"
       "          if ((flags.x & 2u) == 0u) { tg_abort = true; break; }\n"
       "          float3 u = u_eye; float ulen = length(u); if (ulen > 1e-8) u /= ulen;\n"
       "          tn = float3(dot(inv_mv[0].xyz, i.nrm.xyz), dot(inv_mv[1].xyz, i.nrm.xyz), dot(inv_mv[2].xyz, i.nrm.xyz));\n"
       "          float tnlen = length(tn); if ((flags.x & 16u) != 0u && tnlen > 1e-8) tn /= tnlen;\n"
       "          tr = u - 2.0 * dot(tn, u) * tn;\n"
       "          float rlen = 2.0 * sqrt(tr.x * tr.x + tr.y * tr.y + (tr.z + 1.0) * (tr.z + 1.0));\n"
       "          ts = float3(rlen > 1e-8 ? tr.x / rlen + 0.5 : 0.5, rlen > 1e-8 ? tr.y / rlen + 0.5 : 0.5, 0.0);\n"
       "          known = true;\n"
       "        }\n"
       "        float4 pl = tg_plane[st * 3u + ax];\n"
       "        if (st == 0u) tg_axis(md, ax, pl, u_eye, tn, tr, ts, t0);\n"
       "        else if (st == 1u) tg_axis(md, ax, pl, u_eye, tn, tr, ts, t1);\n"
       "        else if (st == 2u) tg_axis(md, ax, pl, u_eye, tn, tr, ts, t2);\n"
       "        else tg_axis(md, ax, pl, u_eye, tn, tr, ts, t3);\n"
       "      }\n"
       "    }\n"
       "  }\n"
       "  uint tmm = (flags.x >> 8) & 0xFu;\n"
       "  if (tmm != 0u) {\n"
       "    if (tmm & 1u) t0 = float4(dot(tex_mat[0], t0), dot(tex_mat[1], t0), dot(tex_mat[2], t0), dot(tex_mat[3], t0));\n"
       "    if (tmm & 2u) t1 = float4(dot(tex_mat[4], t1), dot(tex_mat[5], t1), dot(tex_mat[6], t1), dot(tex_mat[7], t1));\n"
       "    if (tmm & 4u) t2 = float4(dot(tex_mat[8], t2), dot(tex_mat[9], t2), dot(tex_mat[10], t2), dot(tex_mat[11], t2));\n"
       "    if (tmm & 8u) t3 = float4(dot(tex_mat[12], t3), dot(tex_mat[13], t3), dot(tex_mat[14], t3), dot(tex_mat[15], t3));\n"
       "  }\n"
       "  float fog_v = 1.0;\n"
       "  if (pf.x != 0.0) {\n"
       "    uint fgm = tg_mode[0].w; float fd;\n"
       "    if (fgm == 0u) fd = i.spec.a;\n"
       "    else if (fgm == 6u) fd = i.nrm.w;\n"
       "    else {\n"
       "      float3 fe = float3(dot(mv[0], i.pos), dot(mv[1], i.pos), dot(mv[2], i.pos));\n"
       "      if (fgm == 1u) fd = length(fe);\n"
       "      else { fd = dot(fog_plane.xyz, fe) + fog_plane.w; if (fgm == 3u) fd = abs(fd); }\n"
       "    }\n"
       "    fog_v = fogf(fd);\n"
       "  }\n"
       "  VO o;\n"
       "  o.p = float4(sx * wc, sy * wc, sz * wc, wc);\n"
       "  o.d0 = d0; o.d1 = float4(0.0, 0.0, 0.0, 0.0); o.fog = fog_v;\n"
       "  o.t0 = t0; o.t1 = t1; o.t2 = t2; o.t3 = t3;\n"
       "  o.rw = rhw; o.wv = w;\n"
       "  o.cd = float2(w - 1e-3, pa.w != 0.0 ? zd : 1.0);\n"
       "  if (abs(w) <= 1e-6 || (asuint(o.cd.x) & 0x7f800000u) == 0x7f800000u\n"
       "      || (asuint(zd) & 0x7f800000u) == 0x7f800000u) o.cd = -1.0;\n"
       "  return o;\n"
       "}\n");
    return t.len < t.cap ? t.len : 0;
}
