/*
 * Direct3D 11 render back end for the NV2A pushbuffer executor.
 *
 * The executor (xboxrecomp src/kernel/nv2a_pb_exec.c) decodes the title's GPU
 * work and, by default, rasterises it on the CPU. That is what holds 3D scenes
 * to a few frames per second. Registered with nv2a_backend_register(), this
 * file draws the same triangles on the host GPU instead; the executor still
 * transforms the vertices.
 *
 * Coherence with guest memory is kept at surface granularity rather than per
 * draw. A colour surface lives in a GPU render target while it is the one
 * being drawn; when the title moves to another surface, and at every flip, it
 * is copied back to guest memory. When a surface becomes current again it is
 * uploaded from guest memory first. So the window (which shows guest memory),
 * render-to-texture (textures are decoded from guest memory) and anything the
 * CPU writes into a surface all see what they would without this back end.
 *
 * RECOMP_GPUBE_SCALE=<n> draws at n times the title's resolution (rt_scale);
 * the frame is filtered down to 640x480 for guest memory, which is what the
 * window shows.
 *
 * Not done yet: occlusion counts (zpass).
 * Culling is off, as it is on the CPU rasteriser.
 *
 * Everything runs on the NV2A poll thread, one call at a time.
 *
 * Taken from Nightfire-Recomp, src/nv2a_d3d11_backend.c at ca8b34ac
 * (https://github.com/stefredcore/Nightfire-Recomp). Removed here: that game's
 * widescreen HUD and driving-mission code, and handing the window a frame
 * larger than 640x480, which needs that project's copy of the SDK window.
 *
 * MIT License
 *
 * Copyright (c) 2026 stefredcore
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <math.h>
#include <stdarg.h>
#include "nv2a_hlsl.h"
#include "nv2a_tex.h"
#include "hud_font.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv2a_backend.h"
#include "nv2a_vsh_interp.h"  /* the interpreter the GPU programs transcribe */
#include "d3d8_swizzle.h"     /* the executor's own swizzle, expand and DXT helpers */
#include "guest_frame.h"

/* A toolkit without swizzled-surface fields or the shadow mode: every surface
 * is linear and there is no comparison. */
#ifdef NV2A_BACKEND_SURFACE_SWIZZLE
#define SURF_SWZ(s)   ((s)->swizzled != 0)
#define SURF_SWZ_W(s) ((s)->swz_w)
#define SURF_SWZ_H(s) ((s)->swz_h)
#else
#define SURF_SWZ(s)   0
#define SURF_SWZ_W(s) 0u
#define SURF_SWZ_H(s) 0u
#endif
#ifndef NV2A_BACKEND_HAS_SHADOW
#define nv2a_backend_shadow() 0
#endif

extern ptrdiff_t g_xbox_mem_offset;
#define GUEST(va) ((uint8_t *)g_xbox_mem_offset + (uint32_t)(va))

static ID3D11Device        *s_dev;
static ID3D11DeviceContext *s_ctx;
static ID3D11VertexShader  *s_vs;
static ID3D11PixelShader   *s_ps_tex, *s_ps_col;
static ID3D11PixelShader   *s_ps_tex_w, *s_ps_col_w, *s_ps_full_w;  /* W-buffer variants */
static ID3D11PixelShader   *s_ps_full_wv;   /* ... from the perspective w (draw_program) */
static ID3D11InputLayout   *s_layout;
static ID3D11Buffer        *s_cb;
static ID3D11Buffer        *s_vb;
static UINT                 s_vb_bytes;
static UINT                 s_vb_pos;   /* next free byte (vb_put) */
static ID3D11RasterizerState *s_rs;
static int                  s_failed, s_ready;
static uint32_t             s_frame = 1;

/* Cached pipeline state & constant buffers to skip redundant driver calls. */
static SRWLOCK                  s_d3d_lock = SRWLOCK_INIT;
static ID3D11BlendState        *s_cur_bs;
static float                    s_cur_bf[4];
static ID3D11DepthStencilState *s_cur_dss;
static uint32_t                 s_cur_sref;
static ID3D11PixelShader       *s_cur_ps;
static ID3D11RasterizerState   *s_cur_rs;
static int                      s_cb_last_ok, s_cb_full_last_ok, s_ffp_last_ok, s_prog_last_ok;

/* Profiling (RECOMP_GPUBE_PROFILE=1). */
static int      s_prof_on = -1;
static double   s_prof_draw_ms, s_prof_tex_ms, s_prof_relayout_ms;
static double   s_prof_cpu_ms, s_prof_flip_ms, s_prof_present_ms;
static uint32_t s_prof_flips, s_prof_psh_hits, s_prof_psh_total, s_prof_ffp_draws;

/* RECOMP_INTERP_DIAG: how long the game's thread waited for s_d3d_lock. */
static int      s_interp_diag = -1;
static double   s_diag_wait_ms, s_diag_wait_max;
static int interp_diag_on(void);
static double qpc_ms(void);

static void game_lock(void)
{
    double t0;
    if (TryAcquireSRWLockExclusive(&s_d3d_lock))
        return;
    t0 = interp_diag_on() ? qpc_ms() : 0.0;
    AcquireSRWLockExclusive(&s_d3d_lock);
    if (t0) {
        double w = qpc_ms() - t0;
        s_diag_wait_ms += w;
        if (w > s_diag_wait_max) s_diag_wait_max = w;
    }
}

static int prof_on(void)
{
    if (s_prof_on < 0)
        s_prof_on = getenv("RECOMP_GPUBE_PROFILE") != NULL;
    return s_prof_on;
}

static double qpc_ms(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart)
        QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

/* ---- Shaders ------------------------------------------------------------ */

/* The HLSL itself is in nv2a_hlsl.c, shared with the Vulkan renderer. */

static ID3D11VertexShader *s_vs_full;
static ID3D11PixelShader  *s_ps_full;
static ID3D11InputLayout  *s_layout_full;
static ID3D11Buffer       *s_cb_full;

static ID3DBlob *compile_src(const char *src, const char *entry, const char *target)
{
    ID3DBlob *code = NULL, *err = NULL;
    HRESULT hr;
    FILE *fp;
    char path[MAX_PATH];

    /* RECOMP_GPUBE_HLSL_DUMP=1, as in compile_cached: src_<entry>.hlsl/.txt */
    if (getenv("RECOMP_GPUBE_HLSL_DUMP")) {
        CreateDirectoryA("shader_cache", NULL);
        snprintf(path, sizeof path, "shader_cache\\src_%s.hlsl", entry);
        if ((fp = fopen(path, "wb")) != NULL) {
            fputs(src, fp);
            fclose(fp);
        }
        snprintf(path, sizeof path, "shader_cache\\src_%s.txt", entry);
        if ((fp = fopen(path, "w")) != NULL) {
            fprintf(fp, "%s %s 0x%x\n", entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3);
            fclose(fp);
        }
    }
    hr = D3DCompile(src, strlen(src), "nv2a_backend", NULL, NULL,
                    entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                    &code, &err);
    if (FAILED(hr)) {
        fprintf(stderr, "[GPUBE] shader %s: %s\n", entry,
                err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "failed");
        if (err) ID3D10Blob_Release(err);
        return NULL;
    }
    if (err) ID3D10Blob_Release(err);
    return code;
}

static ID3DBlob *compile(const char *entry, const char *target)
{
    return compile_src(nv2a_hlsl_fixed, entry, target);
}

static int device_up(void)
{
    static const D3D_FEATURE_LEVEL want[] = { D3D_FEATURE_LEVEL_11_0 };
    ID3DBlob *vsb, *pstb, *pscb;
    IDXGIFactory1 *fac1 = NULL;
    IDXGIAdapter1 *best_ad = NULL;
    DXGI_ADAPTER_DESC1 best_desc;
    HRESULT hr = E_FAIL;
    D3D11_INPUT_ELEMENT_DESC il[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT,       0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR",    0, DXGI_FORMAT_B8G8R8A8_UNORM,  0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    D3D11_BUFFER_DESC bd;
    D3D11_RASTERIZER_DESC rd;

    if (s_ready)
        return 1;
    if (s_failed)
        return 0;
    s_failed = 1;               /* until everything below has worked */
    memset(&best_desc, 0, sizeof best_desc);
    if (SUCCEEDED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fac1))) {
        IDXGIAdapter1 *ad = NULL;
        UINT idx;
        for (idx = 0; IDXGIFactory1_EnumAdapters1(fac1, idx, &ad) != DXGI_ERROR_NOT_FOUND; idx++) {
            DXGI_ADAPTER_DESC1 d;
            if (SUCCEEDED(IDXGIAdapter1_GetDesc1(ad, &d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                if (!best_ad || d.DedicatedVideoMemory > best_desc.DedicatedVideoMemory) {
                    if (best_ad) IDXGIAdapter1_Release(best_ad);
                    best_ad = ad;
                    best_desc = d;
                    ad = NULL;
                }
            }
            if (ad) IDXGIAdapter1_Release(ad);
        }
        IDXGIFactory1_Release(fac1);
    }
    if (best_ad) {
        hr = D3D11CreateDevice((IDXGIAdapter *)best_ad, D3D_DRIVER_TYPE_UNKNOWN, NULL,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT, want, 1,
                               D3D11_SDK_VERSION, &s_dev, NULL, &s_ctx);
        if (SUCCEEDED(hr))
            fprintf(stderr, "[GPUBE] adapter: %ls (%llu MB)\n", best_desc.Description,
                    (unsigned long long)(best_desc.DedicatedVideoMemory >> 20));
        IDXGIAdapter1_Release(best_ad);
    }
    if (FAILED(hr) && FAILED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL,
                                              D3D11_CREATE_DEVICE_BGRA_SUPPORT, want, 1,
                                              D3D11_SDK_VERSION, &s_dev, NULL, &s_ctx))) {
        fprintf(stderr, "[GPUBE] no D3D11 device\n");
        return 0;
    }
    vsb = compile("vs", "vs_5_0");
    pstb = compile("ps_tex", "ps_5_0");
    pscb = compile("ps_col", "ps_5_0");
    if (!vsb || !pstb || !pscb)
        return 0;
    ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(vsb),
                                    ID3D10Blob_GetBufferSize(vsb), NULL, &s_vs);
    ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(pstb),
                                   ID3D10Blob_GetBufferSize(pstb), NULL, &s_ps_tex);
    ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(pscb),
                                   ID3D10Blob_GetBufferSize(pscb), NULL, &s_ps_col);
    ID3D11Device_CreateInputLayout(s_dev, il, 4, ID3D10Blob_GetBufferPointer(vsb),
                                   ID3D10Blob_GetBufferSize(vsb), &s_layout);
    ID3D10Blob_Release(vsb); ID3D10Blob_Release(pstb); ID3D10Blob_Release(pscb);

    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = sizeof(Consts);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_cb);

    memset(&rd, 0, sizeof rd);
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = FALSE;
    rd.ScissorEnable = TRUE;        /* the window clip (raster_clip) */
    ID3D11Device_CreateRasterizerState(s_dev, &rd, &s_rs);

    {
        D3D11_INPUT_ELEMENT_DESC fl[] = {
            { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT,    0, 0,   D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 8, DXGI_FORMAT_R32_FLOAT,          0, 12,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "COLOR",    1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 9, DXGI_FORMAT_R32_FLOAT,          0, 48,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 64,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 80,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 96,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 3, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 112, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        };
        ID3DBlob *fvs = compile_src(nv2a_hlsl_full(), "vs", "vs_5_0");
        ID3DBlob *fps = compile_src(nv2a_hlsl_full(), "ps", "ps_5_0");
        if (!fvs || !fps)
            return 0;
        ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(fvs),
                                        ID3D10Blob_GetBufferSize(fvs), NULL, &s_vs_full);
        ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(fps),
                                       ID3D10Blob_GetBufferSize(fps), NULL, &s_ps_full);
        ID3D11Device_CreateInputLayout(s_dev, fl, 9, ID3D10Blob_GetBufferPointer(fvs),
                                       ID3D10Blob_GetBufferSize(fvs), &s_layout_full);
        ID3D10Blob_Release(fvs); ID3D10Blob_Release(fps);
        bd.ByteWidth = (sizeof(FullConsts) + 15) & ~15u;
        ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_cb_full);
    }
    {
        /* The W-buffer variants (wbuf_on); without them depth stays z. */
        struct { const char *src, *entry; ID3D11PixelShader **ps; } w[] = {
            { nv2a_hlsl_fixed, "ps_tex_w", &s_ps_tex_w }, { nv2a_hlsl_fixed, "ps_col_w", &s_ps_col_w },
            { nv2a_hlsl_full(), "ps_w", &s_ps_full_w }, { nv2a_hlsl_full(), "ps_wv", &s_ps_full_wv },
        };
        int j;
        for (j = 0; j < 4; j++) {
            ID3DBlob *b = compile_src(w[j].src, w[j].entry, "ps_5_0");
            if (!b)
                continue;
            ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(b),
                                           ID3D10Blob_GetBufferSize(b), NULL, w[j].ps);
            ID3D10Blob_Release(b);
        }
    }

    if (!s_vs || !s_ps_tex || !s_ps_col || !s_layout || !s_cb || !s_rs
            || !s_vs_full || !s_ps_full || !s_layout_full || !s_cb_full)
        return 0;
    s_failed = 0;
    s_ready = 1;
    fprintf(stderr, "[GPUBE] D3D11 back end up\n");
    return 1;
}

/* ---- Colour surfaces ---------------------------------------------------- */

/* A copy of a surface for recorded frames (rec_stable_srv). */
typedef struct {
    ID3D11Texture2D *tex, *of;
    ID3D11ShaderResourceView *srv;
    uint32_t draws;
} RtKeep;
#define RT_KEEPS 6

typedef struct {
    uint32_t va, pitch, bpp, w, h;
    ID3D11Texture2D *tex, *staging;
    ID3D11RenderTargetView *rtv;
    ID3D11ShaderResourceView *srv;  /* sampling it in place (rt_samples_as) */
    int dirty;                  /* GPU holds drawing guest memory lacks */
    int pending;                /* ... copied to staging, not to guest memory yet */
    uint32_t frame;             /* s_frame it was last made current in */
    int drawn;                  /* drawn into since the last flip (shadow) */
    int fresh;                  /* created, not read in from guest memory yet */
    int swz;                    /* guest memory holds it swizzled (rt_swz_copy) */
    uint32_t last_use;
    ID3D11Texture2D *relay;     /* rt_relayout_gpu's target, same size and format */
    ID3D11RenderTargetView *relay_rtv;
    /* Drawn fx times as wide and fy times as high (rt_scale_xy), tw x th
     * pixels, big when that is not the title's size: tex is that large
     * surface, lo the title's size, which is what guest memory gets and
     * gives. mem is what was last written to guest memory, mem_ok while it is
     * valid. */
    float fx, fy;
    uint32_t tw, th;
    int big;
    int scalable;
    uint32_t ax, ay;            /* anti-aliasing samples left out (rt_drop_aa) */
    ID3D11Texture2D *lo;
    ID3D11RenderTargetView *lo_rtv;
    ID3D11ShaderResourceView *lo_srv;
    uint8_t *mem;
    int mem_ok;
    int kept;                   /* dirty, and left so on purpose (rt_keep) */
    uint8_t *was;               /* ... with guest memory as it was then */
    uint32_t checked_frame;     /* s_frame it was last compared in (rt_check) */
    ID3D11Texture2D *snap;      /* the surface as it was when bound (rt_snap) */
    ID3D11ShaderResourceView *snap_srv;
    RtKeep keep[RT_KEEPS];
    uint32_t draws;             /* goes up as it is drawn to */
} Rt;

typedef struct {
    uint32_t va, w, h;
    ID3D11Texture2D *tex;
    ID3D11DepthStencilView *dsv;
    uint32_t last_use;
} Ds;

#define MAX_RT 16
#define MAX_DS 8
static Rt  s_rt[MAX_RT];
static Ds  s_ds[MAX_DS];
static Rt *s_cur_rt;
static Ds *s_cur_ds;
static uint32_t s_use;
static ID3D11Texture2D *s_present_staging;
static uint32_t s_present_w, s_present_h, s_present_bpp;

typedef struct {
    ID3D11Texture2D *tex;
    IDXGIKeyedMutex *km;
    HANDLE           handle;
} SharedFrame;
static SharedFrame s_shared[3];
static uint32_t    s_shared_w, s_shared_h, s_shared_slot;
static uint64_t    s_shared_gen;
static int         s_shared_failed;

static void invalidate_state_cache(void)
{
    s_cur_bs = NULL;
    s_cur_dss = NULL;
    s_cur_ps = NULL;
    s_cur_rs = NULL;
    s_cb_last_ok = 0;
    s_cb_full_last_ok = 0;
    s_ffp_last_ok = 0;
    s_prog_last_ok = 0;
}

typedef struct {
    FullConsts                f;
    Consts                    k;
    ID3D11ShaderResourceView *srv2[4];
    ID3D11ShaderResourceView *srvc[4];
    ID3D11SamplerState       *smp[4];
    ID3D11PixelShader        *ps;
    ID3D11RasterizerState    *rstate;
    D3D11_RECT                scissor;
    ID3D11BlendState         *bs;
    float                     bf[4];
    ID3D11DepthStencilState  *dss;
    uint32_t                  sref;
} RecDrawSnap;

static int rec_should_record(const Nv2aSurface *s);
static void rec_record_clear(const Nv2aSurface *s, uint32_t flags, const float color[4],
                             float depth, uint8_t stencil);
static void rec_record_full(const Nv2aSurface *s, const Nv2aBatch *b, const RecDrawSnap *snap);
static void rec_record_simple(const Nv2aSurface *s, const Nv2aBatch *b, const Consts *k,
                              ID3D11ShaderResourceView *srv, ID3D11SamplerState *smp,
                              ID3D11PixelShader *ps, ID3D11RasterizerState *rstate,
                              const D3D11_RECT *scissor, ID3D11BlendState *bs, const float bf[4],
                              ID3D11DepthStencilState *dss, uint32_t sref);

static void tex_invalidate_range(uint32_t va, uint32_t bytes);

/* Shadow mode: after the first frame that differs, every clear and draw of the
 * next frame is logged with its inputs, so a difference can be traced to it. */
static int s_log_draws;
static uint32_t s_log_seq;

/* Bytes the surface covers in guest memory. */
static uint32_t rt_bytes(const Rt *r)
{
    return r->swz ? r->w * r->h * r->bpp : r->pitch * r->h;
}

/* A swizzled surface (Nv2aSurface.swizzled, render-to-texture) is drawn
 * row-major on the GPU and swizzled at the guest-memory boundary, with the
 * masks the rasteriser and the texture sampler use (d3d8_swizzle.h): pixel
 * (x, y) at element deposit(x, mask_x) | deposit(y, mask_y). Copies between
 * guest memory and a row-major image `lin` of lin_pitch bytes per row. */
static uint32_t s_rxo[4096], s_ryo[4096];

static void rt_swz_copy(const Rt *r, uint8_t *lin, uint32_t lin_pitch, int to_guest)
{
    uint8_t *g = GUEST(r->va);
    uint32_t mx, my, x, y;

    xbox_swizzle_masks(r->w, r->h, &mx, &my);
    for (x = 0; x < r->w; x++) s_rxo[x] = swizzle_deposit(x, mx);
    for (y = 0; y < r->h; y++) s_ryo[y] = swizzle_deposit(y, my);
    for (y = 0; y < r->h; y++) {
        uint8_t *row = lin + (size_t)y * lin_pitch;
        for (x = 0; x < r->w; x++) {
            uint8_t *gp = g + (size_t)(s_rxo[x] | s_ryo[y]) * r->bpp;
            if (to_guest)
                memcpy(gp, row + (size_t)x * r->bpp, r->bpp);
            else
                memcpy(row + (size_t)x * r->bpp, gp, r->bpp);
        }
    }
}

/* Reorder a row-major w x h image between swizzled and row-major order:
 * to_swz moves pixel (x, y) to element deposit(x) | deposit(y), else back. */
static void swz_permute(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h,
                        uint32_t bpp, int to_swz)
{
    uint32_t mx, my, x, y;

    xbox_swizzle_masks(w, h, &mx, &my);
    for (x = 0; x < w; x++) s_rxo[x] = swizzle_deposit(x, mx);
    for (y = 0; y < h; y++) s_ryo[y] = swizzle_deposit(y, my);
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            size_t lin = ((size_t)y * w + x) * bpp;
            size_t swz = (size_t)(s_rxo[x] | s_ryo[y]) * bpp;
            memcpy(dst + (to_swz ? swz : lin), src + (to_swz ? lin : swz), bpp);
        }
}

/* The same memory addressed in the other layout. Nightfire clears its 256x256
 * reflection maps while SURFACE_FORMAT still says linear and then draws them
 * swizzled; the CPU rasteriser writes both into the one memory, so this keeps
 * one surface per address and moves its pixels to where the new layout finds
 * them -- read as the old layout, written as the new. Only when a row is
 * w * bpp bytes in both, so the two cover the same bytes. */
static void rt_complete(Rt *r);

/* The same reordering on the GPU, swz_permute as a pixel shader: target pixel
 * (x, y) of the new layout reads the old image at the pixel that holds the
 * same bytes. Exact for either format (a UNORM value read and written back is
 * the value). The CPU way read the surface back and waited for the GPU each
 * time; Nightfire changes the layout of its reflection maps several times a
 * frame (cleared linear, drawn swizzled), and those waits were a fifth of the
 * GPU thread's time in the driving missions. RECOMP_GPUBE_GPU_RELAYOUT=0 keeps
 * the CPU way; RECOMP_GPUBE_RELAYOUT_CHECK=1 does both for the first 64 and
 * reports any pixel that differs. */
static const char s_relayout_hlsl[] =
    "cbuffer R : register(b0) { uint rw, rh, rmx, rmy, rswz, r0, r1, r2; };\n"
    "Texture2D<float4> rsrc : register(t0);\n"
    "float4 rvs(uint id : SV_VertexID) : SV_Position {\n"
    "    float2 p = float2((id << 1) & 2, id & 2);\n"
    "    return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "}\n"
    "uint pdep(uint v, uint m) {\n"
    "    uint r = 0, bit = 1;\n"
    "    [loop] while (m != 0) { uint low = m & (~m + 1); if (v & bit) r |= low;\n"
    "                            m &= m - 1; bit <<= 1; }\n"
    "    return r;\n"
    "}\n"
    "uint pext(uint e, uint m) {\n"
    "    uint r = 0, bit = 1;\n"
    "    [loop] while (m != 0) { uint low = m & (~m + 1); if (e & low) r |= bit;\n"
    "                            m &= m - 1; bit <<= 1; }\n"
    "    return r;\n"
    "}\n"
    "float4 rps(float4 pos : SV_Position) : SV_Target {\n"
    "    uint x = (uint)pos.x, y = (uint)pos.y;\n"
    "    uint2 s;\n"
    "    if (rswz != 0) { uint e = pdep(x, rmx) | pdep(y, rmy); s = uint2(e % rw, e / rw); }\n"
    "    else           { uint e = y * rw + x; s = uint2(pext(e, rmx), pext(e, rmy)); }\n"
    "    return rsrc.Load(int3(s, 0));\n"
    "}\n";

static ID3D11VertexShader    *s_relay_vs;
static ID3D11PixelShader     *s_relay_ps;
static ID3D11Buffer          *s_relay_cb;
static ID3D11RasterizerState *s_relay_rs;
static int                    s_relay_ok = -1;   /* -1 not tried, 0 off/failed, 1 ready */

static int relayout_gpu_ready(void)
{
    ID3DBlob *vsb, *psb;
    D3D11_BUFFER_DESC bd;
    D3D11_RASTERIZER_DESC rd;
    const char *e;

    if (s_relay_ok >= 0)
        return s_relay_ok;
    s_relay_ok = 0;
    e = getenv("RECOMP_GPUBE_GPU_RELAYOUT");
    if (e && e[0] == '0')
        return 0;
    vsb = compile_src(s_relayout_hlsl, "rvs", "vs_5_0");
    psb = compile_src(s_relayout_hlsl, "rps", "ps_5_0");
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = 32;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    memset(&rd, 0, sizeof rd);
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    if (vsb && psb
            && SUCCEEDED(ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(vsb),
                             ID3D10Blob_GetBufferSize(vsb), NULL, &s_relay_vs))
            && SUCCEEDED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(psb),
                             ID3D10Blob_GetBufferSize(psb), NULL, &s_relay_ps))
            && SUCCEEDED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_relay_cb))
            && SUCCEEDED(ID3D11Device_CreateRasterizerState(s_dev, &rd, &s_relay_rs)))
        s_relay_ok = 1;
    if (vsb) ID3D10Blob_Release(vsb);
    if (psb) ID3D10Blob_Release(psb);
    fprintf(stderr, "[GPUBE] surface relayout on the %s\n", s_relay_ok ? "GPU" : "CPU");
    return s_relay_ok;
}

/* rt_relayout without the round trip through the CPU; 0 if it cannot. */
static int rt_relayout_gpu(Rt *r, int swz)
{
    D3D11_TEXTURE2D_DESC td;
    D3D11_VIEWPORT vp, saved_vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ID3D11ShaderResourceView *none = NULL;
    uint32_t cb[8];

    if (!relayout_gpu_ready())
        return 0;
    if (!r->srv && FAILED(ID3D11Device_CreateShaderResourceView(
            s_dev, (ID3D11Resource *)r->tex, NULL, &r->srv)))
        return 0;
    if (!r->relay) {
        ID3D11Texture2D_GetDesc(r->tex, &td);
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &r->relay))
                || FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)r->relay,
                                                              NULL, &r->relay_rtv))) {
            if (r->relay) ID3D11Texture2D_Release(r->relay);
            r->relay = NULL;
            return 0;
        }
    }

    /* A copy queued for memory holds the old layout, which memory would now
     * read wrongly; the surface itself holds the same bytes in the new one,
     * so it is what goes to memory, later, like any drawing. Not when bind is
     * about to read the surface in from memory (first use this frame): then
     * memory has to hold it now, as on the CPU way. */
    if (r->pending && r->frame != s_frame)
        rt_complete(r);
    if (r->pending) {
        r->pending = 0;
        r->dirty = 1;
    }

    memset(cb, 0, sizeof cb);
    cb[0] = r->w;
    cb[1] = r->h;
    xbox_swizzle_masks(r->w, r->h, &cb[2], &cb[3]);
    cb[4] = (uint32_t)swz;
    ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)s_relay_cb, 0, NULL, cb, 0, 0);

    ID3D11DeviceContext_RSGetViewports(s_ctx, &nvp, saved_vp);
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &r->relay_rtv, NULL);
    vp.TopLeftX = 0; vp.TopLeftY = 0;
    vp.Width = (float)r->w; vp.Height = (float)r->h;
    vp.MinDepth = 0; vp.MaxDepth = 1;
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetState(s_ctx, s_relay_rs);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, NULL, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, NULL, 0);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_relay_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_relay_ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 0, 1, &s_relay_cb);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &r->srv);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &none);
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)r->tex, (ID3D11Resource *)r->relay);

    /* Every draw sets its own shaders and states; the target and viewport
     * are bind's, which may be under way, so they are put back. */
    if (s_cur_rt)
        ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &s_cur_rt->rtv,
                                               s_cur_ds ? s_cur_ds->dsv : NULL);
    else
        ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
    if (nvp)
        ID3D11DeviceContext_RSSetViewports(s_ctx, nvp, saved_vp);
    invalidate_state_cache();
    r->swz = swz;
    return 1;
}

/* Higher resolution. Every linear colour surface, and the depth buffer that
 * goes with it, is drawn fx times as wide and fy times as high: the viewport
 * is that much larger, so the title's surface pixels land on the large
 * surface unchanged, only finer. Guest memory keeps the title's size -- the
 * title reads its surfaces, copies them, samples them as textures -- so a
 * large surface goes to memory filtered down (rt_queue: each title pixel the
 * area-weighted mean of what covers it) and comes from memory blown up
 * (rt_upload), except when memory still holds what it last got from the
 * surface: then the large surface already has it.
 *
 * RECOMP_GPUBE_SIZE=<w>x<h> sets the size the shown 640x480 is drawn at -- a
 * monitor's resolution: 1920x1080 gives fx 3, fy 2.25. With widescreen the title
 * draws its world squeezed into 640x480 for 16:9, so a 16:9 size draws every
 * column the monitor shows. Else RECOMP_GPUBE_SCALE=<n> (2-8), the older
 * steps: n x n, and with widescreen the width n times 16:9 over 4:3, rounded
 * (2560x1440 at 3); n = 1 stays 640x480. RECOMP_GPUBE_SCALE_X=<n> sets the
 * width's step by hand.
 *
 * Swizzled surfaces (render to texture) stay at the title's size, and so does
 * everything in shadow mode, which compares against the CPU rasteriser. The
 * caller sets it only for the enhanced game (src/main.c). */
static int rt_drop_aa(void);

static void rt_scale_xy(float *out_x, float *out_y)
{
    static float env_fx = -1.0f, env_fy = -1.0f;
    static uint32_t last_tw, last_th;
    uint32_t tw = 0, th = 0;

    if (nv2a_backend_shadow()) {
        *out_x = *out_y = 1.0f;
        return;
    }
    if (guest_frame_get_target_size(&tw, &th)) {
        float fx = (float)tw / 640.0f;
        float fy = (float)th / 480.0f;
        if ((tw != last_tw || th != last_th)
                && (tw != 640 || th != 480 || last_tw != 0)) {
            fprintf(stderr, "[GPUBE] target %ux%u (%.3fx width, %.3fx height)\n",
                    tw, th, fx, fy);
        }
        last_tw = tw;
        last_th = th;
        *out_x = fx;
        *out_y = fy;
        return;
    }
    if (env_fy < 0.0f) {
        const char *e = getenv("RECOMP_GPUBE_SCALE"), *ex = getenv("RECOMP_GPUBE_SCALE_X");
        const char *sz = getenv("RECOMP_GPUBE_SIZE");
        unsigned sw = 0, sh = 0;
        int sy;

        if (sz && sscanf(sz, "%u x %u", &sw, &sh) == 2 && sw >= 320 && sh >= 240
                   && sw <= 7680 && sh <= 4320) {
            env_fx = (float)sw / 640.0f;
            env_fy = (float)sh / 480.0f;
        } else {
            float aspect = guest_frame_get_aspect();
            float ws = aspect / (4.0f / 3.0f);
            if (ws < 1.0f) ws = 1.0f;
            sy = e ? atoi(e) : 1;
            if (sy < 1 || sy > 8)
                sy = 1;
            env_fy = (float)sy;
            env_fx = (float)lrintf(640.0f * (float)sy * ws) / 640.0f;
            if (ex && atoi(ex) >= 1 && atoi(ex) <= 16 && sy > 1)
                env_fx = (float)atoi(ex);
        }
        if (env_fx != 1.0f || env_fy != 1.0f)
            fprintf(stderr, "[GPUBE] drawing at %.3fx the title's width and %.3fx its height\n",
                    env_fx, env_fy);
    }
    *out_x = env_fx;
    *out_y = env_fy;
}

/* RECOMP_GPUBE_NO_AA=1 (Nightfire's driving missions):
 * a surface the title draws anti-aliased -- the driving image's 1280x480,
 * two samples a pixel, which the window averages -- is drawn at the shown
 * size instead, its factors divided by the samples, and shown as it is. At
 * a monitor's size the samples smoothed little and cost half the GPU; the
 * driving missions draw native 4K that way at what 2560x1440 cost before.
 * The title still draws to its 1280x480: only fewer pixels make it up. */
static int rt_drop_aa(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_NO_AA");
        on = e && e[0] == '1' && !nv2a_backend_shadow();
        if (on)
            fprintf(stderr, "[GPUBE] anti-aliased surfaces drawn at the shown size\n");
    }
    return on;
}

/* sf: large pixels per title pixel; ssz: the source's size in pixels. */
static const char s_scale_hlsl[] =
    "cbuffer S : register(b0) { float2 sf; uint2 ssz; };\n"
    "Texture2D<float4> ssrc : register(t0);\n"
    "float4 svs(uint id : SV_VertexID) : SV_Position {\n"
    "    float2 p = float2((id << 1) & 2, id & 2);\n"
    "    return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "}\n"
    /* the title's pixel: the mean of what was drawn over it, each large pixel
     * weighted by how much of it lies inside (all 1 at a whole factor) */
    "float4 sdown(float4 pos : SV_Position) : SV_Target {\n"
    "    float2 p = floor(pos.xy), s0 = p * sf, s1 = (p + 1.0) * sf;\n"
    "    int2 i0 = (int2)floor(s0), i1 = min((int2)ceil(s1) - 1, (int2)ssz - 1);\n"
    "    float4 a = 0; float n = 0;\n"
    "    for (int y = i0.y; y <= i1.y; y++) {\n"
    "        float wy = min((float)y + 1.0, s1.y) - max((float)y, s0.y);\n"
    "        for (int x = i0.x; x <= i1.x; x++) {\n"
    "            float w = (min((float)x + 1.0, s1.x) - max((float)x, s0.x)) * wy;\n"
    "            a += ssrc.Load(int3(x, y, 0)) * w; n += w;\n"
    "        }\n"
    "    }\n"
    "    return a / max(n, 1e-6);\n"
    "}\n"
    /* ... and back: each large pixel gets the title pixel it lies in */
    "float4 sup(float4 pos : SV_Position) : SV_Target {\n"
    "    int2 q = min((int2)floor(pos.xy / sf), (int2)ssz - 1);\n"
    "    return ssrc.Load(int3(q, 0));\n"
    "}\n";

static ID3D11VertexShader    *s_scl_vs;
static ID3D11PixelShader     *s_scl_down, *s_scl_up;
static ID3D11Buffer          *s_scl_cb;
static ID3D11RasterizerState *s_scl_rs;
static int                    s_scl_ok = -1;   /* -1 not tried, 0 failed, 1 ready */

static int scale_ready(void)
{
    ID3DBlob *vsb, *dnb, *upb;
    D3D11_BUFFER_DESC bd;
    D3D11_RASTERIZER_DESC rd;

    if (s_scl_ok >= 0)
        return s_scl_ok;
    s_scl_ok = 0;
    vsb = compile_src(s_scale_hlsl, "svs", "vs_5_0");
    dnb = compile_src(s_scale_hlsl, "sdown", "ps_5_0");
    upb = compile_src(s_scale_hlsl, "sup", "ps_5_0");
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    memset(&rd, 0, sizeof rd);
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    if (vsb && dnb && upb
            && SUCCEEDED(ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(vsb),
                             ID3D10Blob_GetBufferSize(vsb), NULL, &s_scl_vs))
            && SUCCEEDED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(dnb),
                             ID3D10Blob_GetBufferSize(dnb), NULL, &s_scl_down))
            && SUCCEEDED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(upb),
                             ID3D10Blob_GetBufferSize(upb), NULL, &s_scl_up))
            && SUCCEEDED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_scl_cb))
            && SUCCEEDED(ID3D11Device_CreateRasterizerState(s_dev, &rd, &s_scl_rs)))
        s_scl_ok = 1;
    if (vsb) ID3D10Blob_Release(vsb);
    if (dnb) ID3D10Blob_Release(dnb);
    if (upb) ID3D10Blob_Release(upb);
    if (!s_scl_ok)
        fprintf(stderr, "[GPUBE] scaling shaders failed: drawing at the title's resolution\n");
    return s_scl_ok;
}

/* ps over all of dst (w x h) reading src (sw x sh, f large pixels per title
 * pixel), then bind's target and viewport
 * back, as rt_relayout_gpu does. */
static void scale_pass(ID3D11PixelShader *ps, ID3D11ShaderResourceView *src,
                       ID3D11RenderTargetView *dst, uint32_t w, uint32_t h,
                       float fx, float fy, uint32_t sw, uint32_t sh)
{
    D3D11_VIEWPORT vp, saved_vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ID3D11ShaderResourceView *none = NULL;
    uint32_t cb[4];

    memcpy(&cb[0], &fx, 4);
    memcpy(&cb[1], &fy, 4);
    cb[2] = sw;
    cb[3] = sh;

    ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)s_scl_cb, 0, NULL, cb, 0, 0);
    ID3D11DeviceContext_RSGetViewports(s_ctx, &nvp, saved_vp);
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &dst, NULL);
    vp.TopLeftX = 0; vp.TopLeftY = 0;
    vp.Width = (float)w; vp.Height = (float)h;
    vp.MinDepth = 0; vp.MaxDepth = 1;
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetState(s_ctx, s_scl_rs);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, NULL, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, NULL, 0);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_scl_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 0, 1, &s_scl_cb);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &src);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &none);
    if (s_cur_rt)
        ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &s_cur_rt->rtv,
                                               s_cur_ds ? s_cur_ds->dsv : NULL);
    else
        ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
    if (nvp)
        ID3D11DeviceContext_RSSetViewports(s_ctx, nvp, saved_vp);
    invalidate_state_cache();
}

/* The surface's pixels, row-major, read back from the GPU (blocking). */
static int rt_read(Rt *r, uint8_t *out)
{
    D3D11_TEXTURE2D_DESC td;
    D3D11_MAPPED_SUBRESOURCE m;
    uint32_t y, row = r->w * r->bpp;

    if (!r->staging) {
        ID3D11Texture2D_GetDesc(r->tex, &td);
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &r->staging)))
            return 0;
    }
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)r->staging,
                                     (ID3D11Resource *)r->tex);
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)r->staging, 0,
                                       D3D11_MAP_READ, 0, &m)))
        return 0;
    for (y = 0; y < r->h; y++)
        memcpy(out + (size_t)y * row, (const uint8_t *)m.pData + (size_t)y * m.RowPitch, row);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)r->staging, 0);
    return 1;
}

static void rt_relayout(Rt *r, int swz)
{
    D3D11_TEXTURE2D_DESC td;
    D3D11_MAPPED_SUBRESOURCE m;
    size_t n = (size_t)r->w * r->h * r->bpp;
    uint8_t *cur, *nxt;
    uint32_t y, row = r->w * r->bpp;
    double pt0 = prof_on() ? qpc_ms() : 0.0;

    r->draws++;
    {
        static int check = -1, checked, bad;
        if (check < 0) {
            const char *e = getenv("RECOMP_GPUBE_RELAYOUT_CHECK");
            check = e && e[0] && e[0] != '0';
        }
        if (check && checked < 64 && relayout_gpu_ready()) {
            /* Both ways on the same pixels; a staging copy queued for memory
             * is in the way of rt_read, so it is completed first. */
            uint8_t *before = (uint8_t *)malloc(n), *want = (uint8_t *)malloc(n),
                    *got = (uint8_t *)malloc(n);
            size_t i, diff = 0;
            rt_complete(r);
            if (before && want && got && rt_read(r, before)) {
                swz_permute(before, want, r->w, r->h, r->bpp, !swz);
                if (rt_relayout_gpu(r, swz) && rt_read(r, got)) {
                    for (i = 0; i < n; i += r->bpp)
                        if (memcmp(want + i, got + i, r->bpp))
                            diff++;
                    checked++;
                    if (diff)
                        bad++;
                    fprintf(stderr, "[GPUBE-RELAYOUT] %08X %ux%u %ubpp -> %s: %zu pixels "
                                    "differ (%d of %d checks bad)\n", r->va, r->w, r->h,
                            r->bpp * 8, swz ? "swizzled" : "linear", diff, bad, checked);
                    free(before); free(want); free(got);
                    return;
                }
            }
            free(before); free(want); free(got);
        }
    }
    if (rt_relayout_gpu(r, swz)) {
        if (pt0) s_prof_relayout_ms += qpc_ms() - pt0;
        return;
    }

    cur = (uint8_t *)malloc(n);
    nxt = (uint8_t *)malloc(n);
    rt_complete(r);             /* lands in memory in the old layout */
    r->swz = swz;
    if (!cur || !nxt) {
        free(cur); free(nxt);
        return;
    }
    if (!r->staging) {
        ID3D11Texture2D_GetDesc(r->tex, &td);
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &r->staging))) {
            free(cur); free(nxt);
            return;
        }
    }
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)r->staging,
                                     (ID3D11Resource *)r->tex);
    if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)r->staging, 0,
                                          D3D11_MAP_READ, 0, &m))) {
        for (y = 0; y < r->h; y++)
            memcpy(cur + (size_t)y * row, (const uint8_t *)m.pData + (size_t)y * m.RowPitch, row);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)r->staging, 0);
        /* What memory holds under the old layout, then read under the new:
         * old swizzled -> memory is swz(cur) -> new linear reads it as is;
         * old linear -> memory is cur -> new swizzled reads unswz(cur). */
        swz_permute(cur, nxt, r->w, r->h, r->bpp, !swz);
        ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)r->tex, 0, NULL,
                                              nxt, row, 0);
    }
    free(cur);
    free(nxt);
    if (pt0) s_prof_relayout_ms += qpc_ms() - pt0;
}

/* Writing a surface back to guest memory is two steps: a copy into its staging
 * texture, which the GPU makes in its own time, and reading that copy out,
 * which waits for the GPU to get there. Leaving a surface used to do both at
 * once -- eight times a frame in the driving missions, which render to
 * texture -- and each wait held this thread until the GPU had caught up,
 * ~3.5 ms a frame. Leaving a surface now only queues the copy (rt_queue); the
 * copies are read out (rt_complete) where guest memory has to hold them: at
 * the flip, before a semaphore release (be_sync), and when a texture reads the
 * surface's memory and cannot sample the surface itself (tex_get). */
/* A scaled surface goes to memory only when something asks for it there: a
 * texture that cannot sample the surface, or the surface being replaced. Its
 * averaging pass, copy and read-out every frame cost ~3 fps in the driving
 * missions at 4x, for memory nothing read: the window takes the frame from
 * the surface, and drawing goes on from the surface too (rt_upload).
 * RECOMP_GPUBE_LAZY_WB=0 writes it back as a 1x surface is. */
static int s_wb_force;
static int lazy_wb(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_LAZY_WB");
        on = !(e && e[0] == '0');
    }
    return on;
}

/* A render-to-texture surface (swizzled) stays off memory the same way, from
 * frame to frame. PSO draws a 1024x1024 one every frame on Pioneer 2 and only
 * ever samples it, which tex_from_surface does from the surface; writing it
 * back cost 5.5 ms a frame. But the game can free such a surface and put
 * something else there, which a late write-back would destroy, so memory is
 * copied when the surface is first left off it (rt_keep) and compared before
 * the surface is used as the newer of the two (rt_check): all of it before a
 * write-back, otherwise words spread over it, once a frame as for textures. */
static int rt_keep(Rt *r)
{
    if (r->kept)
        return 1;
    if (!r->was)
        r->was = (uint8_t *)malloc(rt_bytes(r));
    if (!r->was)
        return 0;
    memcpy(r->was, GUEST(r->va), rt_bytes(r));
    r->kept = 1;
    return 1;
}

static void rt_check(Rt *r, int all)
{
    uint32_t n = rt_bytes(r), i;
    const uint8_t *now = GUEST(r->va);
    int same = 1;

    if (!r->kept || (!all && r->checked_frame == s_frame))
        return;
    r->checked_frame = s_frame;
    if (all)
        same = !memcmp(now, r->was, n);
    else
        for (i = 0; same && i + 4 <= n; i += (n / 4096 + 1) * 4)
            same = !memcmp(now + i, r->was + i, 4);
    if (!same) {
        r->dirty = 0;               /* the game wrote there since */
        r->frame = s_frame - 1;
        r->kept = 0;
    }
}

/* PSO draws into its 1024x1024 surface with the surface itself still set as
 * the texture. Those draws read what it held before this frame's drawing: from
 * memory once, now from this copy, which stays on the GPU. */
static void rt_snap(Rt *r)
{
    D3D11_TEXTURE2D_DESC td;

    if (!r->swz || !lazy_wb() || nv2a_backend_shadow())
        return;
    if (!r->snap) {
        ID3D11Texture2D_GetDesc(r->tex, &td);
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &r->snap)))
            return;
        if (FAILED(ID3D11Device_CreateShaderResourceView(
                s_dev, (ID3D11Resource *)r->snap, NULL, &r->snap_srv)))
            return;
    }
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)r->snap,
                                     (ID3D11Resource *)r->tex);
}

static void rt_queue(Rt *r)
{
    if (!r->dirty)
        return;
    if (lazy_wb() && !s_wb_force && !nv2a_backend_shadow()) {
        if (r->big)
            return;
        if (r->swz && rt_keep(r))
            return;
    }
    rt_check(r, 1);
    if (!r->dirty)
        return;
    r->kept = 0;
    /* Shadow mode: guest memory holds the CPU rasteriser's frame, the one
     * being compared against. Never write over it. */
    if (nv2a_backend_shadow()) {
        r->dirty = 0;
        return;
    }
    if (!r->staging) {
        D3D11_TEXTURE2D_DESC td;
        ID3D11Texture2D_GetDesc(r->big ? r->lo : r->tex, &td);
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &r->staging)))
            return;
    }
    if (r->big) {
        if (!r->srv && FAILED(ID3D11Device_CreateShaderResourceView(
                s_dev, (ID3D11Resource *)r->tex, NULL, &r->srv)))
            return;
        scale_pass(s_scl_down, r->srv, r->lo_rtv, r->w, r->h, r->fx, r->fy, r->tw, r->th);
    }
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)r->staging,
                                     (ID3D11Resource *)(r->big ? r->lo : r->tex));
    r->dirty = 0;
    r->pending = 1;
}

static void rt_complete(Rt *r)
{
    D3D11_MAPPED_SUBRESOURCE m;
    uint32_t y, row = r->w * r->bpp;

    if (!r->pending)
        return;
    r->pending = 0;
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)r->staging, 0,
                                       D3D11_MAP_READ, 0, &m)))
        return;
    if (r->swz)
        rt_swz_copy(r, (uint8_t *)m.pData, m.RowPitch, 1);
    else
        for (y = 0; y < r->h; y++)
            memcpy(GUEST(r->va + y * r->pitch), (const uint8_t *)m.pData + y * m.RowPitch, row);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)r->staging, 0);
    tex_invalidate_range(r->va, rt_bytes(r));
    if (r->mem) {
        memcpy(r->mem, GUEST(r->va), (size_t)r->pitch * r->h);
        r->mem_ok = 1;
    }
}

static void rt_download(Rt *r)
{
    s_wb_force = 1;
    rt_queue(r);
    s_wb_force = 0;
    rt_complete(r);
}

/* Every queued copy, out to guest memory. */
static void rt_complete_all(void)
{
    uint32_t i;
    for (i = 0; i < MAX_RT; i++)
        if (s_rt[i].tex)
            rt_complete(&s_rt[i]);
}

static void rt_upload(Rt *r)
{
    r->draws++;
    if (r->big) {
        /* Memory still holds what the surface last wrote there: the large
         * surface has the same picture, sharper. */
        if (r->mem_ok && !memcmp(GUEST(r->va), r->mem, (size_t)r->pitch * r->h))
            return;
        ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)r->lo, 0, NULL,
                                              GUEST(r->va), r->pitch, 0);
        scale_pass(s_scl_up, r->lo_srv, r->rtv, r->tw, r->th, r->fx, r->fy, r->w, r->h);
        memcpy(r->mem, GUEST(r->va), (size_t)r->pitch * r->h);
        r->mem_ok = 1;
        return;
    }
    if (r->swz) {
        uint8_t *lin = (uint8_t *)malloc((size_t)r->w * r->h * r->bpp);
        if (!lin)
            return;
        rt_swz_copy(r, lin, r->w * r->bpp, 0);
        ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)r->tex, 0, NULL,
                                              lin, r->w * r->bpp, 0);
        free(lin);
        return;
    }
    ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)r->tex, 0, NULL,
                                          GUEST(r->va), r->pitch, 0);
}

static void rt_free(Rt *r)
{
    uint32_t k;
    for (k = 0; k < RT_KEEPS; k++) {
        if (r->keep[k].srv) ID3D11ShaderResourceView_Release(r->keep[k].srv);
        if (r->keep[k].tex) ID3D11Texture2D_Release(r->keep[k].tex);
    }
    if (r->srv) ID3D11ShaderResourceView_Release(r->srv);
    if (r->relay_rtv) ID3D11RenderTargetView_Release(r->relay_rtv);
    if (r->relay) ID3D11Texture2D_Release(r->relay);
    if (r->rtv) ID3D11RenderTargetView_Release(r->rtv);
    if (r->tex) ID3D11Texture2D_Release(r->tex);
    if (r->staging) ID3D11Texture2D_Release(r->staging);
    if (r->snap_srv) ID3D11ShaderResourceView_Release(r->snap_srv);
    if (r->snap) ID3D11Texture2D_Release(r->snap);
    if (r->lo_srv) ID3D11ShaderResourceView_Release(r->lo_srv);
    if (r->lo_rtv) ID3D11RenderTargetView_Release(r->lo_rtv);
    if (r->lo) ID3D11Texture2D_Release(r->lo);
    free(r->mem);
    free(r->was);
    memset(r, 0, sizeof *r);
}

static Rt *rt_get(const Nv2aSurface *s)
{
    Rt *r, *victim = &s_rt[0];
    D3D11_TEXTURE2D_DESC td;
    uint32_t w, h, pitch, i, tw, th, ax, ay;
    float fx, fy;
    int swz = SURF_SWZ(s);

    if (s->bytes_per_pixel != 4 && s->bytes_per_pixel != 2)
        return NULL;
    /* A swizzled surface's size is the format's power-of-two square, not
     * pitch / bpp. */
    w = swz ? SURF_SWZ_W(s) : s->pitch / s->bytes_per_pixel;
    h = swz ? SURF_SWZ_H(s) : s->height;
    pitch = swz ? w * s->bytes_per_pixel : s->pitch;
    if (!w || w > 4096 || !h || h > 4096)
        return NULL;
    if (!nv2a_tex_guest_range_ok(s->color_va, pitch * h))     /* see nv2a_tex_guest_range_ok */
        return NULL;
    for (i = 0; i < MAX_RT; i++) {
        r = &s_rt[i];
        if (r->tex && r->va == s->color_va && r->pitch == pitch
                && r->bpp == s->bytes_per_pixel && r->h == h && r->swz == swz)
            return r;
        /* The same bytes in the other layout (rt_relayout). A large surface
         * goes through guest memory instead: written back, and the new one
         * reads it in. */
        if (r->tex && r->va == s->color_va && r->bpp == s->bytes_per_pixel
                && r->w == w && r->h == h && r->swz != swz
                && r->pitch == w * r->bpp && pitch == w * r->bpp) {
            if (r->big) {
                victim = r;
                break;
            }
            /* PSO does this to its 1024x1024 surface every frame. It stays off
             * memory unless the new layout covers a different range. */
            if (r->kept && r->pitch != r->w * r->bpp)
                rt_download(r);
            rt_relayout(r, swz);
            return r;
        }
        if (!r->tex || r->last_use < victim->last_use)
            victim = r;
    }
    r = victim;
    if (r->tex) {
        if (r == s_cur_rt)
            s_cur_rt = NULL;
        rt_download(r);
        rt_free(r);
    }
    {
        uint32_t sx = s->aa_sx > 1 ? s->aa_sx : 1;
        uint32_t sy = s->aa_sy > 1 ? s->aa_sy : 1;
        /* Only framebuffer-sized linear surfaces scale; render-to-texture targets
         * (such as PSO's 1024x1024 Pioneer 2 texture) stay at title size. */
        int is_fb = !swz && w == 640u * sx && h == 480u * sy;
        ax = ay = 1;
        if (!is_fb) {
            fx = fy = 1.0f;
        } else {
            rt_scale_xy(&fx, &fy);
            if (rt_drop_aa() && (s->aa_sx > 1 || s->aa_sy > 1)) {
                ax = sx;
                ay = sy;
                fx /= (float)ax;
                fy /= (float)ay;
            }
        }
        r->scalable = is_fb;
    }
    tw = (uint32_t)lrintf((float)w * fx);
    th = (uint32_t)lrintf((float)h * fy);
    if (tw < 1) tw = 1;
    if (th < 1) th = 1;
    if ((tw != w || th != h) && (tw > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION
                                 || th > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION
                                 || !scale_ready())) {
        fx = fy = 1.0f;
        tw = w;
        th = h;
        ax = ay = 1;
    }
    memset(&td, 0, sizeof td);
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = s->bytes_per_pixel == 4 ? DXGI_FORMAT_B8G8R8A8_UNORM
                                        : DXGI_FORMAT_B5G6R5_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if ((tw != w || th != h)
            && (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &r->lo))
                || FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)r->lo,
                                                              NULL, &r->lo_rtv))
                || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)r->lo,
                                                                NULL, &r->lo_srv))
                || !(r->mem = (uint8_t *)malloc((size_t)pitch * h)))) {
        rt_free(r);
        return NULL;
    }
    td.Width = tw;
    td.Height = th;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &r->tex))
            || FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)r->tex,
                                                          NULL, &r->rtv))) {
        rt_free(r);
        return NULL;
    }
    r->fx = fx;
    r->fy = fy;
    r->tw = tw;
    r->th = th;
    r->big = tw != w || th != h;
    r->ax = ax;
    r->ay = ay;
    r->va = s->color_va;
    r->pitch = pitch;
    r->bpp = s->bytes_per_pixel;
    r->w = w;
    r->h = h;
    r->swz = swz;
    r->fresh = 1;
    r->frame = s_frame - 1;     /* not current this frame */
    fprintf(stderr, "[GPUBE] surface %08X..%08X %ux%u %ubpp%s", r->va,
            r->va + rt_bytes(r), r->w, r->h, r->bpp * 8, swz ? " swizzled" : "");
    if (r->big)
        fprintf(stderr, ", drawn at %ux%u", tw, th);
    fprintf(stderr, "\n");
    return r;
}

static Ds *ds_get(uint32_t va, uint32_t w, uint32_t h)
{
    Ds *d, *victim = &s_ds[0];
    D3D11_TEXTURE2D_DESC td;
    uint32_t i;

    for (i = 0; i < MAX_DS; i++) {
        d = &s_ds[i];
        if (d->tex && d->va == va && d->w == w && d->h == h)
            return d;
        if (!d->tex || d->last_use < victim->last_use)
            victim = d;
    }
    d = victim;
    if (d->dsv) ID3D11DepthStencilView_Release(d->dsv);
    if (d->tex) ID3D11Texture2D_Release(d->tex);
    memset(d, 0, sizeof *d);
    if (d == s_cur_ds)
        s_cur_ds = NULL;
    memset(&td, 0, sizeof td);
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &d->tex))
            || FAILED(ID3D11Device_CreateDepthStencilView(s_dev, (ID3D11Resource *)d->tex,
                                                          NULL, &d->dsv))) {
        if (d->tex) ID3D11Texture2D_Release(d->tex);
        memset(d, 0, sizeof *d);
        return NULL;
    }
    d->va = va;
    d->w = w;
    d->h = h;
    /* A fresh depth buffer reads as far, like a cleared one. */
    ID3D11DeviceContext_ClearDepthStencilView(s_ctx, d->dsv,
            D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
    return d;
}

/* Make s (and its depth surface) the current target. Leaving a surface writes
 * it back (queued, rt_queue); arriving at one reads it in, the first time in a
 * frame. Coming back to it later in the frame, the surface already holds what
 * memory would -- its own drawing, whose copy may not have reached memory. */
static int bind(const Nv2aSurface *s, const Nv2aRenderState *rs)
{
    Rt *r = rt_get(s);
    Ds *d = NULL;
    D3D11_VIEWPORT vp;

    if (!r)
        return 0;
    if (rs && rs->zeta_va)
        d = ds_get(rs->zeta_va, r->tw, r->th);
    if (r != s_cur_rt) {
        /* Its copy waits for the flip, or for something that reads memory:
         * queued here, the next semaphore release would wait for the GPU. */
        if (s_cur_rt && (!lazy_wb() || s_cur_rt->swz))
            rt_queue(s_cur_rt);
        rt_check(r, 0);
        /* Shadow mode keeps the surface's own drawing from frame to frame
         * instead of reading the rasteriser's back in, so the comparison sees
         * this back end's frame and nothing of the other one. */
        if (nv2a_backend_shadow() ? r->fresh
                                  : r->frame != s_frame && !(r->dirty && r->kept)) {
            rt_complete(r);     /* memory first, should a copy be queued */
            rt_upload(r);
        }
        rt_snap(r);
        r->fresh = 0;
        r->frame = s_frame;
        s_cur_rt = r;
        s_cur_ds = NULL;            /* force the views to be set below */
    }
    r->last_use = ++s_use;
    if (d)
        d->last_use = s_use;
    if (d != s_cur_ds || !d) {
        ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &r->rtv, d ? d->dsv : NULL);
        s_cur_ds = d;
    }
    vp.TopLeftX = 0; vp.TopLeftY = 0;
    vp.Width = (float)r->tw; vp.Height = (float)r->th;
    vp.MinDepth = 0; vp.MaxDepth = 1;
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    return 1;
}

/* ---- Textures ----------------------------------------------------------- */

typedef struct {
    uint32_t off, w, h, pitch, color, palette, cube, levels;
    uint64_t hash;
    uint32_t checked_frame, last_use;
    uint32_t font;              /* hud_font_scale: drawn anew at this many times its size, or 0 */
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
} TexE;

/* More than one frame uses: past that, evicting the oldest throws out each texture
 * just before it is needed, and all of them are decoded again every frame. Two
 * players on Pioneer 2 with the main menu open need over 512 (10 fps). */
#define MAX_TEX 2048
#define TEX_HT_SIZE 4096
static TexE s_tex[MAX_TEX];
static uint16_t s_tex_ht[TEX_HT_SIZE];

/* RECOMP_GPUBE_TEXSTATS=1: every 100 flips, which textures were decoded again
 * and why -- new to the cache, or changed in guest memory -- and what the
 * decoding cost. For finding what keeps the NV2A thread in the texture
 * decoder; changes nothing that is drawn. */
typedef struct { uint32_t off, w, h, color, levels, fresh, changed; double ms; } TexStat;
#define MAX_TEXSTAT 128
static TexStat s_texstat[MAX_TEXSTAT];
static int s_texstat_n, s_texstat_on = -1;
static uint32_t s_texstat_lookups, s_texstat_hashes, s_texstat_flips;
static double s_texstat_hash_ms;

static int texstat_on(void)
{
    if (s_texstat_on < 0)
        s_texstat_on = getenv("RECOMP_GPUBE_TEXSTATS") != NULL;
    return s_texstat_on;
}

static double texstat_now_ms(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart)
        QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

static void texstat_note(const Nv2aTexture *t, int fresh, double ms)
{
    int i;
    for (i = 0; i < s_texstat_n; i++)
        if (s_texstat[i].off == t->offset && s_texstat[i].w == t->width
                && s_texstat[i].h == t->height && s_texstat[i].color == t->color)
            break;
    if (i == s_texstat_n) {
        if (s_texstat_n == MAX_TEXSTAT)
            return;
        memset(&s_texstat[i], 0, sizeof s_texstat[i]);
        s_texstat[i].off = t->offset; s_texstat[i].w = t->width;
        s_texstat[i].h = t->height; s_texstat[i].color = t->color;
        s_texstat[i].levels = nv2a_tex_levels(t);
        s_texstat_n++;
    }
    if (fresh) s_texstat[i].fresh++; else s_texstat[i].changed++;
    s_texstat[i].ms += ms;
}

static int texstat_by_ms(const void *a, const void *b)
{
    double d = ((const TexStat *)b)->ms - ((const TexStat *)a)->ms;
    return d > 0 ? 1 : d < 0 ? -1 : 0;
}

static void texstat_report(void)
{
    double total = 0;
    uint32_t n = 0, mipped = 0;
    int i;

    if (++s_texstat_flips < 100)
        return;
    for (i = 0; i < s_texstat_n; i++) {
        total += s_texstat[i].ms;
        n += s_texstat[i].fresh + s_texstat[i].changed;
        mipped += s_texstat[i].levels > 1;
    }
    qsort(s_texstat, s_texstat_n, sizeof s_texstat[0], texstat_by_ms);
    fprintf(stderr, "[GPUBE-TEX] %u flips: %u lookups, %u hashed (%.1f ms), %u decoded "
                    "(%.1f ms, %.2f ms/flip), %d distinct, %u with mip levels\n",
            s_texstat_flips, s_texstat_lookups, s_texstat_hashes, s_texstat_hash_ms,
            n, total, total / s_texstat_flips, s_texstat_n, mipped);
    for (i = 0; i < s_texstat_n && i < 12; i++)
        fprintf(stderr, "[GPUBE-TEX]   %08X %4ux%-4u fmt %02X  mips %2u  new %3u  changed %3u"
                        "  %7.1f ms\n",
                s_texstat[i].off, s_texstat[i].w, s_texstat[i].h, s_texstat[i].color,
                s_texstat[i].levels, s_texstat[i].fresh, s_texstat[i].changed, s_texstat[i].ms);
    fflush(stderr);
    s_texstat_n = 0;
    s_texstat_flips = s_texstat_lookups = s_texstat_hashes = 0;
    s_texstat_hash_ms = 0;
}

static void tex_invalidate_range(uint32_t va, uint32_t bytes)
{
    uint32_t i;
    for (i = 0; i < MAX_TEX; i++)
        if (s_tex[i].tex && s_tex[i].off >= va && s_tex[i].off < va + bytes)
            s_tex[i].hash = 0, s_tex[i].checked_frame = 0;
}


/* Whether texture t reads surface r exactly as it is: the same bytes, layout
 * and size, in A8R8G8B8, whose decode (fast_decode) copies texels unchanged
 * into the same B8G8R8A8 a surface is drawn in. Not the current target (D3D11
 * cannot sample what it draws into), and only a surface made current this
 * frame, or kept off memory (rt_keep), which therefore holds memory's contents
 * plus its own drawing. Any
 * other view of a surface's memory -- Nightfire samples a linear 16-bit one as
 * a swizzled texture -- reads guest memory, as before. */
static int rt_reads_as(const Rt *r, const Nv2aTexture *t)
{
    if (t->cube || t->offset != r->va || t->width != r->w || t->height != r->h
            || r->bpp != 4)
        return 0;
    return (t->color == 0x06 && r->swz)                         /* swizzled */
        || (t->color == 0x12 && !r->swz && t->pitch == r->pitch); /* linear */
}

static int rt_samples_as(const Rt *r, const Nv2aTexture *t)
{
    if (r == s_cur_rt || (r->frame != s_frame && !(r->dirty && r->kept))
            || nv2a_backend_shadow())
        return 0;
    return rt_reads_as(r, t);
}

/* A texture over a surface's memory: the surface itself when that reads the
 * same (rt_samples_as), else NULL after its queued copy, if any, has reached
 * memory for the texture to read. */
static ID3D11ShaderResourceView *tex_from_surface(const Nv2aTexture *t)
{
    uint32_t i, lo = t->offset, hi;

    hi = lo + (t->cube ? 6u * nv2a_backend_cube_face_stride(t) : nv2a_tex_bytes_all(t));
    for (i = 0; i < MAX_RT; i++) {
        Rt *r = &s_rt[i];
        if (!r->tex || r->va >= hi || r->va + rt_bytes(r) <= lo)
            continue;
        if (r == s_cur_rt && r->swz && r->snap_srv && rt_reads_as(r, t))
            return r->snap_srv;
        if (r != s_cur_rt)
            rt_check(r, 0);
        if (rt_samples_as(r, t)) {
            if (!r->srv && FAILED(ID3D11Device_CreateShaderResourceView(
                    s_dev, (ID3D11Resource *)r->tex, NULL, &r->srv)))
                return NULL;
            return r->srv;
        }
        if (r->big || (lazy_wb() && r != s_cur_rt))
            rt_download(r);
        else
            rt_complete(r);
    }
    return NULL;
}

static uint32_t tex_ht_hash(uint32_t off, uint32_t w, uint32_t h, uint32_t pitch,
                            uint32_t color, uint32_t palette, uint32_t cube, uint32_t levels)
{
    uint32_t v = off ^ (w * 0x9E3779B1u) ^ (h * 0x85EBCA77u) ^ (pitch * 0xC2B2AE3Du)
               ^ (color * 0x27D4EB2Fu) ^ palette ^ (cube << 16) ^ (levels << 20);
    v ^= v >> 16;
    v *= 0x85EBCA6Bu;
    v ^= v >> 13;
    return v & (TEX_HT_SIZE - 1);
}

static void tex_ht_insert(uint32_t idx)
{
    const TexE *c = &s_tex[idx];
    uint32_t slot = tex_ht_hash(c->off, c->w, c->h, c->pitch, c->color, c->palette, c->cube, c->levels);
    while (s_tex_ht[slot])
        slot = (slot + 1) & (TEX_HT_SIZE - 1);
    s_tex_ht[slot] = (uint16_t)(idx + 1);
}

static void tex_ht_rebuild(void)
{
    uint32_t i;
    memset(s_tex_ht, 0, sizeof s_tex_ht);
    for (i = 0; i < MAX_TEX; i++)
        if (s_tex[i].tex)
            tex_ht_insert(i);
}

static ID3D11ShaderResourceView *tex_get(const Nv2aTexture *t)
{
    TexE *e = NULL, *victim = &s_tex[0];
    uint32_t i, stride = 0, cube = t->cube ? 1 : 0, levels = nv2a_tex_levels(t), pitch;
    uint32_t slot, font;
    uint64_t h;
    float fx, fy;
    int fresh;
    double t0 = 0, pt0 = prof_on() ? qpc_ms() : 0.0;

    if (!t->width || !t->height || t->width > 4096 || t->height > 4096)
        return NULL;
    if (!nv2a_tex_range_ok(t))
        return NULL;
    {
        ID3D11ShaderResourceView *v = tex_from_surface(t);
        if (v) {
            if (pt0) s_prof_tex_ms += qpc_ms() - pt0;
            return v;
        }
    }
    if (texstat_on())
        s_texstat_lookups++;
    if (cube && t->width != t->height)
        cube = 0;
    pitch = nv2a_tex_pitch(t);
    slot = tex_ht_hash(t->offset, t->width, t->height, pitch, t->color, t->palette, cube, levels);
    while (s_tex_ht[slot]) {
        TexE *c = &s_tex[s_tex_ht[slot] - 1u];
        if (c->tex && c->off == t->offset && c->w == t->width && c->h == t->height
                && c->pitch == pitch && c->color == t->color
                && c->palette == t->palette && c->cube == cube && c->levels == levels) {
            e = c;
            break;
        }
        slot = (slot + 1) & (TEX_HT_SIZE - 1);
    }
    if (e && e->checked_frame == s_frame) {
        e->last_use = ++s_use;
        if (pt0) s_prof_tex_ms += qpc_ms() - pt0;
        return e->srv;
    }
    if (!e) {
        for (i = 0; i < MAX_TEX; i++) {
            TexE *c = &s_tex[i];
            if (!c->tex || c->last_use < victim->last_use) {
                victim = c;
                if (!c->tex)
                    break;
            }
        }
    }
    if (cube)
        stride = nv2a_backend_cube_face_stride(t);
    if (texstat_on())
        t0 = texstat_now_ms();
    {
        Nv2aTexture k = *t;
        k.cube = cube;
        h = nv2a_tex_hash(&k, stride);
    }
    rt_scale_xy(&fx, &fy);
    font = hud_font_scale(t, fy);
    if (texstat_on()) {
        s_texstat_hashes++;
        s_texstat_hash_ms += texstat_now_ms() - t0;
    }
    if (e && e->hash == h && e->font == font) {
        e->checked_frame = s_frame;
        e->last_use = ++s_use;
        if (pt0) s_prof_tex_ms += qpc_ms() - pt0;
        return e->srv;
    }
    fresh = !e;
    if (texstat_on())
        t0 = texstat_now_ms();
    /* Changed in guest memory. Recorded frames may still be drawing with the old
     * one: leave it to them and make a new one in its place. So too when its
     * size changes. */
    if (e && (guest_frame_get_interp() || e->font != font)) {
        victim = e;
        e = NULL;
    }
    if (!e) {
        D3D11_TEXTURE2D_DESC td;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd;
        int evicted = victim->tex != NULL;
        e = victim;
        if (e->srv) ID3D11ShaderResourceView_Release(e->srv);
        if (e->tex) ID3D11Texture2D_Release(e->tex);
        memset(e, 0, sizeof *e);
        memset(&td, 0, sizeof td);
        td.Width = t->width * (font ? font : 1);
        td.Height = t->height * (font ? font : 1);
        td.MipLevels = levels;
        td.ArraySize = cube ? 6 : 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = cube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0;
        memset(&sd, 0, sizeof sd);
        sd.Format = td.Format;
        if (cube) {
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
            sd.TextureCube.MipLevels = levels;
        } else {
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = levels;
        }
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &e->tex))
                || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)e->tex,
                                                                &sd, &e->srv))) {
            if (e->tex) ID3D11Texture2D_Release(e->tex);
            memset(e, 0, sizeof *e);
            if (evicted) tex_ht_rebuild();
            if (pt0) s_prof_tex_ms += qpc_ms() - pt0;
            return NULL;
        }
        e->off = t->offset; e->w = t->width; e->h = t->height;
        e->pitch = pitch; e->color = t->color;
        e->palette = t->palette; e->cube = cube; e->levels = levels;
        e->font = font;
        if (evicted)
            tex_ht_rebuild();
        else
            tex_ht_insert((uint32_t)(e - s_tex));
    }
    if (font) {
        const uint32_t *px = hud_font_draw(t, font);
        if (!px) {
            if (pt0) s_prof_tex_ms += qpc_ms() - pt0;
            return NULL;
        }
        ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)e->tex, 0, NULL, px,
                                              t->width * font * 4, 0);
    } else {
        /* Each face, then each level after the one before it; subresource
         * level + face * levels (D3D11CalcSubresource). */
        uint32_t f, l;
        for (f = 0; f < (cube ? 6u : 1u); f++) {
            Nv2aTexture lv = *t;
            lv.offset = t->offset + f * stride;
            lv.cube = 0;
            for (l = 0; l < levels; l++) {
                lv.width = nv2a_tex_mip_dim(t->width, l);
                lv.height = nv2a_tex_mip_dim(t->height, l);
                const uint32_t *px = nv2a_tex_decode(&lv);
                if (!px) {
                    if (pt0) s_prof_tex_ms += qpc_ms() - pt0;
                    return NULL;
                }
                ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)e->tex,
                                                      l + f * levels, NULL, px,
                                                      lv.width * 4, 0);
                lv.offset += nv2a_tex_level_bytes(t->color, lv.width, lv.height);
            }
        }
    }
    e->hash = h;
    e->checked_frame = s_frame;
    e->last_use = ++s_use;
    if (texstat_on())
        texstat_note(t, fresh, texstat_now_ms() - t0);
    if (pt0) s_prof_tex_ms += qpc_ms() - pt0;
    return e->srv;
}

/* ---- State objects ------------------------------------------------------ */

static D3D11_BLEND blend_factor(uint32_t gl)
{
    switch (gl) {
    case 0:      return D3D11_BLEND_ZERO;
    case 1:      return D3D11_BLEND_ONE;
    case 0x300:  return D3D11_BLEND_SRC_COLOR;
    case 0x301:  return D3D11_BLEND_INV_SRC_COLOR;
    case 0x302:  return D3D11_BLEND_SRC_ALPHA;
    case 0x303:  return D3D11_BLEND_INV_SRC_ALPHA;
    case 0x304:  return D3D11_BLEND_DEST_ALPHA;
    case 0x305:  return D3D11_BLEND_INV_DEST_ALPHA;
    case 0x306:  return D3D11_BLEND_DEST_COLOR;
    case 0x307:  return D3D11_BLEND_INV_DEST_COLOR;
    case 0x308:  return D3D11_BLEND_SRC_ALPHA_SAT;
    case 0x8001: case 0x8003: return D3D11_BLEND_BLEND_FACTOR;
    case 0x8002: case 0x8004: return D3D11_BLEND_INV_BLEND_FACTOR;
    default:     return D3D11_BLEND_ONE;
    }
}

/* The alpha half of the blend may not name a colour factor. */
static D3D11_BLEND alpha_factor(D3D11_BLEND b)
{
    switch (b) {
    case D3D11_BLEND_SRC_COLOR:      return D3D11_BLEND_SRC_ALPHA;
    case D3D11_BLEND_INV_SRC_COLOR:  return D3D11_BLEND_INV_SRC_ALPHA;
    case D3D11_BLEND_DEST_COLOR:     return D3D11_BLEND_DEST_ALPHA;
    case D3D11_BLEND_INV_DEST_COLOR: return D3D11_BLEND_INV_DEST_ALPHA;
    default:                         return b;
    }
}

static D3D11_BLEND_OP blend_op(uint32_t gl)
{
    switch (gl) {
    case 0x800A: return D3D11_BLEND_OP_SUBTRACT;
    case 0x800B: return D3D11_BLEND_OP_REV_SUBTRACT;
    case 0x8007: return D3D11_BLEND_OP_MIN;
    case 0x8008: return D3D11_BLEND_OP_MAX;
    default:     return D3D11_BLEND_OP_ADD;
    }
}

static D3D11_COMPARISON_FUNC cmp_func(uint32_t gl)
{
    return (gl >= 0x200 && gl <= 0x207) ? (D3D11_COMPARISON_FUNC)(gl - 0x200 + 1)
                                        : D3D11_COMPARISON_ALWAYS;
}

static D3D11_STENCIL_OP stencil_op(uint32_t gl)
{
    switch (gl) {
    case 0:      return D3D11_STENCIL_OP_ZERO;
    case 0x1E01: return D3D11_STENCIL_OP_REPLACE;
    case 0x1E02: return D3D11_STENCIL_OP_INCR_SAT;
    case 0x1E03: return D3D11_STENCIL_OP_DECR_SAT;
    case 0x150A: return D3D11_STENCIL_OP_INVERT;
    case 0x8507: return D3D11_STENCIL_OP_INCR;
    case 0x8508: return D3D11_STENCIL_OP_DECR;
    default:     return D3D11_STENCIL_OP_KEEP;
    }
}

static UINT8 write_mask(uint32_t m)
{
    return (UINT8)(((m & 0x00010000u) ? D3D11_COLOR_WRITE_ENABLE_RED : 0)
                 | ((m & 0x00000100u) ? D3D11_COLOR_WRITE_ENABLE_GREEN : 0)
                 | ((m & 0x00000001u) ? D3D11_COLOR_WRITE_ENABLE_BLUE : 0)
                 | ((m & 0x01000000u) ? D3D11_COLOR_WRITE_ENABLE_ALPHA : 0));
}

/* Small caches keyed by the descriptor bytes: a frame uses a handful of
 * distinct states, and creating one per draw would dominate. */
#define STATE_CACHE 256
typedef struct { D3D11_BLEND_DESC d; ID3D11BlendState *s; } BlendE;
typedef struct { D3D11_DEPTH_STENCIL_DESC d; ID3D11DepthStencilState *s; } DepthE;
typedef struct { D3D11_SAMPLER_DESC d; ID3D11SamplerState *s; } SampE;
static BlendE s_blend[STATE_CACHE]; static int s_nblend;
static DepthE s_depth[STATE_CACHE]; static int s_ndepth;
static SampE  s_samp[STATE_CACHE];  static int s_nsamp;

static ID3D11BlendState *blend_state(const Nv2aRenderState *rs)
{
    D3D11_BLEND_DESC d;
    D3D11_RENDER_TARGET_BLEND_DESC *t = &d.RenderTarget[0];
    int i;

    memset(&d, 0, sizeof d);
    t->BlendEnable = rs->blend_enable ? TRUE : FALSE;
    t->SrcBlend = blend_factor(rs->blend_src);
    t->DestBlend = blend_factor(rs->blend_dst);
    t->BlendOp = blend_op(rs->blend_eq);
    t->SrcBlendAlpha = alpha_factor(t->SrcBlend);
    t->DestBlendAlpha = alpha_factor(t->DestBlend);
    t->BlendOpAlpha = t->BlendOp;
    t->RenderTargetWriteMask = write_mask(rs->color_mask);
    if (!t->BlendEnable) {
        t->SrcBlend = t->SrcBlendAlpha = D3D11_BLEND_ONE;
        t->DestBlend = t->DestBlendAlpha = D3D11_BLEND_ZERO;
        t->BlendOp = t->BlendOpAlpha = D3D11_BLEND_OP_ADD;
    }
    for (i = 0; i < s_nblend; i++)
        if (!memcmp(&s_blend[i].d, &d, sizeof d))
            return s_blend[i].s;
    if (s_nblend == STATE_CACHE)
        return s_blend[0].s;
    s_blend[s_nblend].d = d;
    if (FAILED(ID3D11Device_CreateBlendState(s_dev, &d, &s_blend[s_nblend].s)))
        return NULL;
    return s_blend[s_nblend++].s;
}

static ID3D11DepthStencilState *depth_state(const Nv2aRenderState *rs, int have_ds)
{
    D3D11_DEPTH_STENCIL_DESC d;
    int i;

    memset(&d, 0, sizeof d);
    d.DepthEnable = (have_ds && rs->depth_test_enable) ? TRUE : FALSE;
    d.DepthWriteMask = rs->depth_write ? D3D11_DEPTH_WRITE_MASK_ALL
                                       : D3D11_DEPTH_WRITE_MASK_ZERO;
    d.DepthFunc = cmp_func(rs->depth_func);
    d.StencilEnable = (have_ds && rs->stencil_enable) ? TRUE : FALSE;
    d.StencilReadMask = (UINT8)rs->stencil_func_mask;
    d.StencilWriteMask = (UINT8)rs->stencil_write_mask;
    d.FrontFace.StencilFunc = cmp_func(rs->stencil_func);
    d.FrontFace.StencilFailOp = stencil_op(rs->stencil_fail);
    d.FrontFace.StencilDepthFailOp = stencil_op(rs->stencil_zfail);
    d.FrontFace.StencilPassOp = stencil_op(rs->stencil_zpass);
    d.BackFace = d.FrontFace;
    if (!d.DepthEnable)
        d.DepthFunc = D3D11_COMPARISON_ALWAYS;
    for (i = 0; i < s_ndepth; i++)
        if (!memcmp(&s_depth[i].d, &d, sizeof d))
            return s_depth[i].s;
    if (s_ndepth == STATE_CACHE)
        return s_depth[0].s;
    s_depth[s_ndepth].d = d;
    if (FAILED(ID3D11Device_CreateDepthStencilState(s_dev, &d, &s_depth[s_ndepth].s)))
        return NULL;
    return s_depth[s_ndepth++].s;
}

static D3D11_TEXTURE_ADDRESS_MODE addr_mode(uint32_t nv)
{
    switch (nv) {
    case 1:  return D3D11_TEXTURE_ADDRESS_WRAP;
    case 2:  return D3D11_TEXTURE_ADDRESS_MIRROR;
    case 4:  return D3D11_TEXTURE_ADDRESS_BORDER;
    default: return D3D11_TEXTURE_ADDRESS_CLAMP;
    }
}

/* RECOMP_GPUBE_ANISO=n (2..16): anisotropic filtering for what the title
 * filters with tent and mip levels, so a floor seen at a flat angle stays
 * sharp into the distance. The console has none here. The caller sets it only
 * for the enhanced game (src/main.c). */
static uint32_t aniso(void)
{
    static int n = -1;
    if (n < 0) {
        const char *e = getenv("RECOMP_GPUBE_ANISO");
        n = e ? atoi(e) : 1;
        if (n < 2 || nv2a_backend_shadow())
            n = 1;
        if (n > 16)
            n = 16;
        if (n > 1)
            fprintf(stderr, "[GPUBE] anisotropic filtering %dx\n", n);
    }
    return (uint32_t)n;
}

static ID3D11SamplerState *sampler(const Nv2aTexture *t)
{
    D3D11_SAMPLER_DESC d;
    /* Without the mip chain (RECOMP_GPUBE_MIPMAPS=0) as rc_texel does it:
     * tent (bilinear) for MAG 2, or MIN 2/4/6; nearest otherwise. */
    uint32_t mag = (t->filter >> 24) & 0xF, min = (t->filter >> 16) & 0xFF;
    int i;

    memset(&d, 0, sizeof d);
    if (nv2a_tex_mips_on()) {
        /* As the title set them. MIN: 1 box and 2 tent at LOD 0; 3/4 box/tent
         * from the nearest level, 5/6 between the two nearest; 7 convolution
         * at LOD 0, taken as tent. MAG: 1 box, 2 tent, 4 convolution (tent).
         * The bias is MIPMAP_LOD_BIAS, signed 5.8 fixed point in bits 0-12. */
        int min_lin = min == 2 || min == 4 || min == 6 || min == 7;
        int mag_lin = mag == 2 || mag == 4;
        int mip_lin = min == 5 || min == 6;
        d.Filter = (D3D11_FILTER)((min_lin ? 0x10 : 0) | (mag_lin ? 0x4 : 0)
                                  | (mip_lin ? 0x1 : 0));
        d.MipLODBias = (float)((int32_t)(t->filter << 19) >> 19) / 256.0f;
        d.MaxLOD = (min >= 3 && min <= 6) ? D3D11_FLOAT32_MAX : 0.0f;
        if (aniso() > 1 && (min == 4 || min == 6) && mag_lin) {
            d.Filter = D3D11_FILTER_ANISOTROPIC;
            d.MaxAnisotropy = aniso();
        }
    } else {
        d.Filter = (mag == 2 || min == 2 || min == 4 || min == 6)
                 ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_POINT;
        d.MaxLOD = D3D11_FLOAT32_MAX;
    }
    d.AddressU = addr_mode(t->addr_u);
    d.AddressV = addr_mode(t->addr_v);
    d.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    d.ComparisonFunc = D3D11_COMPARISON_NEVER;
    for (i = 0; i < s_nsamp; i++)
        if (!memcmp(&s_samp[i].d, &d, sizeof d))
            return s_samp[i].s;
    if (s_nsamp == STATE_CACHE)
        return s_samp[0].s;
    s_samp[s_nsamp].d = d;
    if (FAILED(ID3D11Device_CreateSamplerState(s_dev, &d, &s_samp[s_nsamp].s)))
        return NULL;
    return s_samp[s_nsamp++].s;
}

/* ---- Back end calls ----------------------------------------------------- */

static float zscale(const Nv2aRenderState *rs)
{
    /* SET_CLIP_MAX holds the depth buffer's full scale: 0xFFFFFF for Z24,
     * 0xFFFF for Z16. */
    return (rs && rs->depth_max > 1.0f) ? rs->depth_max : 16777215.0f;
}

/* The rasteriser state for the title's polygon offset (SET_POLY_OFFSET_FILL_
 * ENABLE, SET_POLYGON_OFFSET_SCALE_FACTOR/_BIAS), with glPolygonOffset's
 * meaning: factor times the depth slope plus units of the depth buffer's
 * smallest step. Ours is D24 whatever the title's, so a unit is 2^-24 as on
 * the console's Z24, and 256 of them for a Z16 surface. Without it a decal on
 * a wall -- the shadow behind the barrels in The Exchange's courtyard -- sat
 * at the wall's own depth and the two took turns winning the depth test.
 * RECOMP_GPUBE_POLY_OFFSET=0 leaves it out, as before. */
static ID3D11RasterizerState *raster_state(const Nv2aRenderState *rs)
{
    static struct { INT bias; float slope; ID3D11RasterizerState *s; } c[16];
    static int n, on = -1, shown;
    D3D11_RASTERIZER_DESC rd;
    INT bias;
    float slope;
    int i;

    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_POLY_OFFSET");
        on = !(e && e[0] == '0');
    }
    if (!on || !rs || !rs->poly_offset_fill)
        return s_rs;
    bias = (INT)lrintf(rs->poly_offset_units * (zscale(rs) > 70000.0f ? 1.0f : 256.0f));
    /* Per pixel of the drawn surface: a large one's pixel spans 1/sc of the
     * title's, and so 1/sc of the depth change the factor is applied to --
     * the larger of the two factors, so the offset never comes out short. */
    slope = rs->poly_offset_factor
          * (s_cur_rt ? (s_cur_rt->fx > s_cur_rt->fy ? s_cur_rt->fx : s_cur_rt->fy) : 1.0f);
    if (!bias && slope == 0.0f)
        return s_rs;
    for (i = 0; i < n; i++)
        if (c[i].bias == bias && c[i].slope == slope)
            return c[i].s;
    if (n == 16)
        return s_rs;
    memset(&rd, 0, sizeof rd);
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = FALSE;
    rd.ScissorEnable = TRUE;        /* the window clip (raster_clip) */
    rd.DepthBias = bias;
    rd.SlopeScaledDepthBias = slope;
    if (FAILED(ID3D11Device_CreateRasterizerState(s_dev, &rd, &c[n].s)))
        return s_rs;
    if (shown++ < 4)
        fprintf(stderr, "[GPUBE] polygon offset: factor %g units %g (depth bias %d)\n",
                slope, rs->poly_offset_units, bias);
    c[n].bias = bias;
    c[n].slope = slope;
    return c[n++].s;
}

/* The rasterizer state for a draw, with the scissor set to the title's window
 * clip (SET_WINDOW_CLIP, Nv2aRenderState.window_*), else to the whole surface.
 * Split-screen sets it to one player's half before each of that player's
 * passes; without it their triangles reached into the other half. In the
 * surface's pixels times its scale. RECOMP_GPUBE_WINDOW_CLIP=0 leaves it out
 * (the whole surface always). */
static ID3D11RasterizerState *raster_clip_rect(const Nv2aRenderState *rs, D3D11_RECT *out_sr)
{
    static int on = -1;
    D3D11_RECT sr;
    float fx = s_cur_rt ? s_cur_rt->fx : 1.0f, fy = s_cur_rt ? s_cur_rt->fy : 1.0f;
    LONG w = s_cur_rt ? (LONG)s_cur_rt->tw : 16384;
    LONG h = s_cur_rt ? (LONG)s_cur_rt->th : 16384;

    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_WINDOW_CLIP");
        on = !(e && e[0] == '0');
    }
    sr.left = 0; sr.top = 0; sr.right = w; sr.bottom = h;
    if (on && rs && rs->window_clip) {
        sr.left = (LONG)lrintf((float)rs->window_x0 * fx);
        sr.top = (LONG)lrintf((float)rs->window_y0 * fy);
        sr.right = (LONG)lrintf((float)rs->window_x1 * fx);
        sr.bottom = (LONG)lrintf((float)rs->window_y1 * fy);
        if (sr.right > w) sr.right = w;
        if (sr.bottom > h) sr.bottom = h;
    }
    ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &sr);
    if (out_sr)
        *out_sr = sr;
    return raster_state(rs);
}

static ID3D11RasterizerState *raster_clip(const Nv2aRenderState *rs)
{
    return raster_clip_rect(rs, NULL);
}

static void be_clear_locked(const Nv2aSurface *s, const Nv2aRenderState *rs,
                            uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    float c[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    float depth = 1.0f;
    UINT8 st = 0;

    if (s_log_draws)
        fprintf(stderr, "[GPUBE-DRAW] #%u -> %08X pitch %u clip %ux%u %s  clear %X argb %08X\n",
                s_log_seq++, s->color_va, s->pitch, s->width, s->height,
                SURF_SWZ(s) ? "swizzled" : "linear", flags, argb);
    if (!device_up() || !bind(s, rs))
        return;
    if (flags & 0xF0) {
        c[0] = ((argb >> 16) & 0xFF) / 255.0f;
        c[1] = ((argb >> 8) & 0xFF) / 255.0f;
        c[2] = (argb & 0xFF) / 255.0f;
        c[3] = ((argb >> 24) & 0xFF) / 255.0f;
        ID3D11DeviceContext_ClearRenderTargetView(s_ctx, s_cur_rt->rtv, c);
        s_cur_rt->dirty = s_cur_rt->drawn = 1;
    s_cur_rt->draws++;
    }
    if ((flags & 0x3) && s_cur_ds) {
        UINT f = ((flags & 1) ? D3D11_CLEAR_DEPTH : 0) | ((flags & 2) ? D3D11_CLEAR_STENCIL : 0);
        if (zscale(rs) > 70000.0f) {
            depth = (float)(zstencil >> 8) / 16777215.0f;
            st = (UINT8)(zstencil & 0xFF);
        } else {
            depth = (float)(zstencil & 0xFFFF) / 65535.0f;
            st = 0;
        }
        ID3D11DeviceContext_ClearDepthStencilView(s_ctx, s_cur_ds->dsv, f, depth, st);
    }
    if (rec_should_record(s))
        rec_record_clear(s, flags, c, depth, st);
}

static void be_clear(const Nv2aSurface *s, const Nv2aRenderState *rs,
                     uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    game_lock();
    be_clear_locked(s, rs, flags, argb, zstencil);
    ReleaseSRWLockExclusive(&s_d3d_lock);
}

static void set_output_state_vals(ID3D11BlendState *bs, const float bf[4],
                                  ID3D11DepthStencilState *dss, uint32_t sref)
{
    if (bs != s_cur_bs || memcmp(bf, s_cur_bf, 16) != 0) {
        ID3D11DeviceContext_OMSetBlendState(s_ctx, bs, bf, 0xFFFFFFFFu);
        s_cur_bs = bs;
        memcpy(s_cur_bf, bf, 16);
    }
    if (dss != s_cur_dss || sref != s_cur_sref) {
        ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, dss, sref);
        s_cur_dss = dss;
        s_cur_sref = sref;
    }
}

static void set_output_state_out(const Nv2aRenderState *rs, ID3D11BlendState **out_bs,
                                 float out_bf[4], ID3D11DepthStencilState **out_dss,
                                 uint32_t *out_sref)
{
    ID3D11BlendState *bs = blend_state(rs);
    ID3D11DepthStencilState *dss = depth_state(rs, s_cur_ds != NULL);
    uint32_t sref = rs->stencil_ref & 0xFF;
    float bf[4];

    bf[0] = ((rs->blend_color >> 16) & 0xFF) / 255.0f;
    bf[1] = ((rs->blend_color >> 8) & 0xFF) / 255.0f;
    bf[2] = (rs->blend_color & 0xFF) / 255.0f;
    bf[3] = ((rs->blend_color >> 24) & 0xFF) / 255.0f;
    set_output_state_vals(bs, bf, dss, sref);
    if (out_bs) *out_bs = bs;
    if (out_bf) memcpy(out_bf, bf, 16);
    if (out_dss) *out_dss = dss;
    if (out_sref) *out_sref = sref;
}

static void set_output_state(const Nv2aRenderState *rs)
{
    set_output_state_out(rs, NULL, NULL, NULL, NULL);
}

static void set_ps_cached(ID3D11PixelShader *ps)
{
    if (ps != s_cur_ps) {
        ID3D11DeviceContext_PSSetShader(s_ctx, ps, NULL, 0);
        s_cur_ps = ps;
    }
}

static void set_rs_cached(ID3D11RasterizerState *rs_state)
{
    if (rs_state != s_cur_rs) {
        ID3D11DeviceContext_RSSetState(s_ctx, rs_state);
        s_cur_rs = rs_state;
    }
}

/* The title's W-buffer (Nv2aRenderState.z_perspective): depth from each
 * pixel's w, mapped from [SET_CLIP_MIN, SET_CLIP_MAX], as the NV2A stores it,
 * instead of the z the vertex carries. Nightfire's main game sets it
 * (SET_CONTROL0 0x00110001). Taking z made distant surfaces that nearly
 * coincide -- the snow-crusted wall behind the barrels in The Exchange's
 * courtyard and what lies on it -- trade places as the camera moved, where
 * the console's depth, linear in distance, still told them apart. Writing
 * depth from the pixel shader costs the early depth test for these draws.
 * RECOMP_GPUBE_WBUFFER=0 keeps z, as before. */
static int wbuf_on(const Nv2aRenderState *rs)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_WBUFFER");
        on = !(e && e[0] == '0');
    }
    return on && rs && rs->z_perspective && rs->depth_max > 0.0f
        && s_ps_tex_w && s_ps_col_w && s_ps_full_w;
}

/* wd for wbuf_on. The main game sets SET_CLIP_MIN = SET_CLIP_MAX = 16777215
 * (see the near plane in nv2a_pb_exec.c), a range with nothing in it; w is
 * then mapped from [0, clip max]. The first batches' w and z ranges go to the
 * log, to see what units the title's w comes in. */
static void wbuf_fill(Consts *k, const Nv2aRenderState *rs, const Nv2aBatch *b)
{
    static int shown;
    float lo_clip;
    memset(k->wd, 0, sizeof k->wd);
    if (!wbuf_on(rs))
        return;
    lo_clip = rs->depth_max > rs->depth_min ? rs->depth_min : 0.0f;
    k->wd[0] = lo_clip;
    k->wd[1] = 1.0f / (rs->depth_max - lo_clip);
    if (shown < 8 && b->count >= 30) {
        float wlo = 1e30f, whi = 0.0f, zlo = 1e30f, zhi = -1e30f;
        uint32_t i;
        for (i = 0; i < b->count; i++) {
            float r = b->full ? b->full[i].rhw : b->vertices[i].rhw;
            float z = b->full ? b->full[i].z : b->vertices[i].z;
            float w = r > 0.0f ? 1.0f / r : 0.0f;
            if (w < wlo) wlo = w;
            if (w > whi) whi = w;
            if (z < zlo) zlo = z;
            if (z > zhi) zhi = z;
        }
        fprintf(stderr, "[GPUBE] W-buffer: clip %g..%g (mapped from %g), batch of %u: "
                        "w %g..%g  z %g..%g\n", rs->depth_min, rs->depth_max, lo_clip,
                b->count, wlo, whi, zlo, zhi);
        shown++;
    }
}

static void fill_vp_alpha(Consts *k, const Nv2aRenderState *rs)
{
    k->vp[0] = 2.0f / (float)s_cur_rt->w;
    k->vp[1] = -2.0f / (float)s_cur_rt->h;
    k->vp[2] = 1.0f / zscale(rs);
    k->vp[3] = 0.0f;
    k->tx[0] = k->tx[1] = 0.0f;
    k->tx[2] = (float)(rs->alpha_ref & 0xFF);
    k->tx[3] = rs->alpha_test_enable && rs->alpha_func >= 0x200 && rs->alpha_func <= 0x207
             ? (float)(rs->alpha_func - 0x200) : 7.0f;
}

static void upload_cb(ID3D11Buffer *cb, const void *data, size_t n)
{
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)cb, 0,
                                          D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, data, n);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)cb, 0);
    }
}

static void upload_cb_cached(ID3D11Buffer *cb, const void *data, size_t n,
                             void *last, int *last_ok)
{
    if (*last_ok && memcmp(last, data, n) == 0)
        return;
    upload_cb(cb, data, n);
    memcpy(last, data, n);
    *last_ok = 1;
}

static Consts     s_cb_last;
static FullConsts s_cb_full_last;

/* Draws by path since the last shadow report: 0 stage 0 textured, 1 untextured,
 * 2 register combiners, 3 a texture the simple path could not get, 4 a
 * combiner stage texture it could not get. */
static uint32_t s_path[5];

static void log_draw(const char *path, const Nv2aSurface *s, const Nv2aBatch *b)
{
    const Nv2aRenderState *rs = b->state;
    uint32_t st;

    fprintf(stderr, "[GPUBE-DRAW] #%u -> %08X pitch %u clip %ux%u %s  ", s_log_seq, s->color_va,
            s->pitch, s->width, s->height,
            SURF_SWZ(s) ? "swizzled" : "linear");
    fprintf(stderr, "%s %u verts  alpha %u/%X/%u  blend %u %X %X eq %X  "
                    "depth %u/%X/%u  mask %08X  stencil %u",
            path, b->count, rs->alpha_test_enable, rs->alpha_func, rs->alpha_ref,
            rs->blend_enable, rs->blend_src, rs->blend_dst, rs->blend_eq,
            rs->depth_test_enable, rs->depth_func, rs->depth_write, rs->color_mask,
            rs->stencil_enable);
    if (b->full) {
        const Nv2aVertexFull *v = b->full;
        fprintf(stderr, "\n[GPUBE-DRAW]     rc: stages %u final %08X %08X program %08X  "
                        "v0 pos %.1f %.1f %.4f rhw %.4f d0 %.2f %.2f %.2f %.2f",
                b->combiner->control & 0xFF, b->combiner->final0, b->combiner->final1,
                b->combiner->stage_program, v->x, v->y, v->z, v->rhw,
                v->d0[0], v->d0[1], v->d0[2], v->d0[3]);
        for (st = 0; st < 4; st++) {
            const Nv2aTexture *t = &b->stage[st];
            if (!((b->stage_valid >> st) & 1))
                continue;
            fprintf(stderr, "\n[GPUBE-DRAW]     stage %u: %08X %ux%u fmt %02X pitch %u addr %u/%u "
                            "filter %08X  v0 tc %.4f %.4f %.4f %.4f  v1 tc %.4f %.4f",
                    st, t->offset, t->width, t->height, t->color, t->pitch, t->addr_u,
                    t->addr_v, t->filter, v[0].tc[st][0], v[0].tc[st][1], v[0].tc[st][2],
                    v[0].tc[st][3], v[1].tc[st][0], v[1].tc[st][1]);
        }
    } else if (b->texture) {
        const Nv2aTexture *t = b->texture;
        fprintf(stderr, "\n[GPUBE-DRAW]     tex %08X %ux%u fmt %02X pitch %u  v0 uv %.2f %.2f",
                t->offset, t->width, t->height, t->color, t->pitch,
                b->vertices[0].u, b->vertices[0].v);
    }
    fputc('\n', stderr);
    s_log_seq++;
}

/* The register-combiner path (Nv2aBatch.full). */
/* Append a draw's vertices to the vertex buffer and say where they start.
 * Each draw used to map the whole buffer with DISCARD, hundreds of times a
 * frame; the driver keeps only so many renamed copies of a buffer, and past
 * that it waits for the GPU -- that wait was a fifth of this thread's time in
 * the driving missions. Appending with NO_OVERWRITE never touches what a
 * queued draw still reads, and DISCARD comes only when the buffer is full. */
static int vb_put(const void *src, UINT bytes, UINT *off)
{
    D3D11_MAPPED_SUBRESOURCE m;
    D3D11_MAP mode = D3D11_MAP_WRITE_NO_OVERWRITE;

    if (s_vb_pos + bytes > s_vb_bytes) {
        mode = D3D11_MAP_WRITE_DISCARD;
        s_vb_pos = 0;
    }
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_vb, 0, mode, 0, &m)))
        return 0;
    memcpy((uint8_t *)m.pData + s_vb_pos, src, bytes);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_vb, 0);
    *off = s_vb_pos;
    s_vb_pos = (s_vb_pos + bytes + 15u) & ~15u;
    return 1;
}

/* The combiner setup and stage textures of a combiner batch, for the full
 * pixel shader (draw_full, draw_program). */
static void full_consts(const Nv2aBatch *b, FullConsts *pf, ID3D11ShaderResourceView *srv2[4],
                        ID3D11ShaderResourceView *srvc[4], ID3D11SamplerState *smp[4])
{
    const Nv2aCombiner *rc = b->combiner;
    FullConsts f;
    uint32_t st, i, n;

    memset(&f, 0, sizeof f);
    n = rc->control & 0xFFu;
    if (n > 8u) n = 8u;
    for (i = 0; i < n; i++) {
        f.cw[i][0] = rc->color_icw[i];
        f.cw[i][1] = rc->alpha_icw[i];
        f.cw[i][2] = rc->color_ocw[i];
        f.cw[i][3] = rc->alpha_ocw[i];
        nv2a_rc_unpack(rc->factor0[i], f.fac0[i]);
        nv2a_rc_unpack(rc->factor1[i], f.fac1[i]);
    }
    f.fin[0] = rc->final0;
    f.fin[1] = rc->final1;
    f.fin[2] = rc->control;
    f.fin[3] = rc->stage_program;
    if (rc->final0 || rc->final1) {
        nv2a_rc_unpack(rc->final_c0, f.fc0);
        nv2a_rc_unpack(rc->final_c1, f.fc1);
    }
    memcpy(f.fogc, b->fog_color, sizeof f.fogc);
    f.stg[0] = b->clip_plane_mode;
    f.stg[3] = b->alpha_kill;
    for (st = 0; st < 4; st++) {
        const Nv2aTexture *t = &b->stage[st];
        ID3D11ShaderResourceView *v;
        if (!((b->stage_valid >> st) & 1))
            continue;
        v = tex_get(t);
        if (!v) {
            s_path[4]++;
            continue;
        }
        f.stg[1] |= 1u << st;
        if (t->cube && t->width == t->height) {
            f.stg[2] |= 1u << st;
            srvc[st] = v;
        } else {
            srv2[st] = v;
        }
        /* rc_texel: a swizzled or compressed texture is addressed in [0,1],
         * a linear one in texels (nv2a_tex_normalized). */
        f.tsc[st][0] = nv2a_tex_normalized(t) ? 1.0f : 1.0f / (float)t->width;
        f.tsc[st][1] = nv2a_tex_normalized(t) ? 1.0f : 1.0f / (float)t->height;
        smp[st] = sampler(t);
    }
    *pf = f;
}

static ID3D11PixelShader *psh_get(const Nv2aRenderState *rs, const FullConsts *f, uint32_t wbuf_mode);

static void draw_full(const Nv2aSurface *s, const Nv2aBatch *b)
{
    const Nv2aRenderState *rs = b->state;
    RecDrawSnap snap;
    UINT stride = sizeof(Nv2aVertexFull), off = 0;

    if (!vb_put(b->full, b->count * (UINT)sizeof(Nv2aVertexFull), &off))
        return;
    memset(snap.srv2, 0, sizeof snap.srv2);
    memset(snap.srvc, 0, sizeof snap.srvc);
    memset(snap.smp, 0, sizeof snap.smp);
    full_consts(b, &snap.f, snap.srv2, snap.srvc, snap.smp);
    fill_vp_alpha(&snap.k, rs);
    wbuf_fill(&snap.k, rs, b);
    upload_cb_cached(s_cb, &snap.k, sizeof snap.k, &s_cb_last, &s_cb_last_ok);
    upload_cb_cached(s_cb_full, &snap.f, sizeof snap.f, &s_cb_full_last, &s_cb_full_last_ok);
    snap.ps = psh_get(rs, &snap.f, wbuf_on(rs) ? 1u : 0u);
    snap.rstate = raster_clip_rect(rs, &snap.scissor);

    ID3D11DeviceContext_IASetInputLayout(s_ctx, s_layout_full);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_IASetVertexBuffers(s_ctx, 0, 1, &s_vb, &stride, &off);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_vs_full, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 0, 1, &s_cb);
    {
        ID3D11Buffer *cbs[2] = { s_cb, s_cb_full };
        ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 0, 2, cbs);
    }
    set_rs_cached(snap.rstate);
    set_ps_cached(snap.ps);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 4, snap.srv2);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 4, 4, snap.srvc);
    ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 4, snap.smp);
    set_output_state_out(rs, &snap.bs, snap.bf, &snap.dss, &snap.sref);
    ID3D11DeviceContext_Draw(s_ctx, b->count, 0);
    s_cur_rt->dirty = s_cur_rt->drawn = 1;
    s_cur_rt->draws++;
    if (rec_should_record(s))
        rec_record_full(s, b, &snap);
}

/* The vertex buffer, large enough for `bytes` more (vb_put). */
static int vb_reserve(UINT bytes)
{
    D3D11_BUFFER_DESC bd;

    if (bytes <= s_vb_bytes && s_vb)
        return 1;
    if (s_vb) ID3D11Buffer_Release(s_vb);
    s_vb = NULL;
    s_vb_bytes = bytes < (4u << 20) ? (4u << 20) : bytes * 2;
    s_vb_pos = s_vb_bytes;              /* first use maps with DISCARD */
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = s_vb_bytes;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_vb))) {
        s_vb_bytes = 0;
        return 0;
    }
    return 1;
}

/* ---- Vertex programs on the GPU (Nv2aProgramBatch) ---------------------
 *
 * The NV2A runs a title's vertex programs in its vertex unit; the executor
 * ran them on the CPU in nv2a_vsh_interp.c. Here each program becomes a
 * vertex shader: a transcription of that interpreter's vsh_run_dec, operation
 * for operation, so the GPU computes what the CPU path computed and the two
 * can be compared value for value (RECOMP_GPUBE_VSH_CHECK). What happens after
 * the program is transform_vertex, backend_full_from_xf and the near-plane
 * clip of nv2a_pb_exec.c, then this file's full vertex shader. Every value is
 * `precise`: the compiler may neither fuse a multiply and an add nor reorder a
 * sum, as the C does neither. Programs compile once, synchronously -- a draw
 * is never skipped -- and are kept in shader_cache\ (RECOMP_GPUBE_SHADER_CACHE=0
 * keeps nothing on disk), so a program is compiled once per PC. */

typedef struct {
    uint64_t key;
    ID3D11VertexShader *vs;
    ID3D11InputLayout *il;
    ID3D11ComputeShader *cs;    /* RECOMP_GPUBE_VSH_CHECK only */
    uint32_t checks;            /* batches of it checked */
    UINT stride;
    int failed;
} Prog;

#define PROG_CACHE 1024         /* power of two */
static Prog s_prog[PROG_CACHE];
static ID3D11Buffer *s_cb_prog, *s_ib;
static ProgConsts s_prog_last;
static UINT s_ib_bytes, s_ib_pos;
static char s_vsrc[256 * 1024];


static uint64_t fnv64(const void *p, size_t n, uint64_t h)
{
    const uint8_t *b = (const uint8_t *)p;
    while (n--)
        h = (h ^ *b++) * 1099511628211ull;
    return h;
}

/* Set once the shader compiler has refused SV_ClipDistance (compile_cached).
 * GPU-transformed draws then clip in their pixel shaders instead (PSH_CLIP). */
static int s_no_clipdist;

static ID3DBlob *read_cso(const char *path)
{
    ID3DBlob *code = NULL;
    FILE *fp = fopen(path, "rb");
    long n;

    if (!fp)
        return NULL;
    fseek(fp, 0, SEEK_END);
    n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (n <= 0 || FAILED(D3DCreateBlob((SIZE_T)n, &code))
            || fread(ID3D10Blob_GetBufferPointer(code), 1, (size_t)n, fp) != (size_t)n) {
        if (code) ID3D10Blob_Release(code);
        code = NULL;
    }
    fclose(fp);
    return code;
}

/* Compiled bytecode for one entry of src: from shader_cache\ if it is there,
 * else compiled and stored there. ENTRY_<entry> is defined, and CLIPDIST is
 * SV_ClipDistance0, or TEXCOORD8 where the compiler lacks clip distances
 * (vkd3d, Wine's compiler under Proton, pass 42). */
static ID3DBlob *compile_cached(const char *prefix, UINT flags, const char *src,
                                size_t len, const char *entry, const char *target,
                                uint64_t *ms)
{
    static int disk = -1, dump_hlsl = -1;
    char path[MAX_PATH], tmp[MAX_PATH], entry_def[32];
    D3D_SHADER_MACRO defs[3] = { { "CLIPDIST", "SV_ClipDistance0" }, { entry_def, "1" }, { NULL, NULL } };
    uint64_t h = fnv64(src, len, 1469598103934665603ull);
    ID3DBlob *code = NULL, *err = NULL;
    LARGE_INTEGER f, t0, t1;
    FILE *fp;

    if (disk < 0 && getenv("RECOMP_GPUBE_NO_CLIPDIST"))
        s_no_clipdist = 1;                      /* test the fallback with any compiler */
    snprintf(entry_def, sizeof entry_def, "ENTRY_%s", entry);
    h = fnv64(entry, strlen(entry), h);
    h = fnv64(target, strlen(target), h);
    h = fnv64(&flags, sizeof flags, h);
    if (s_no_clipdist && strstr(src, "CLIPDIST")) {
        defs[0].Definition = "TEXCOORD8";
        h = fnv64("noclip", 6, h);              /* cached apart from the clipping kind */
    }
    if (disk < 0) {
        const char *e = getenv("RECOMP_GPUBE_SHADER_CACHE");
        disk = !(e && e[0] == '0');
        if (disk)
            CreateDirectoryA("shader_cache", NULL);
    }
    snprintf(path, sizeof path, "shader_cache\\%s_%016llx.cso", prefix, (unsigned long long)h);
    *ms = 0;
    if (disk && (code = read_cso(path)) != NULL)
        return code;
    /* RECOMP_GPUBE_HLSL_DUMP=1: keep the source beside where its bytecode goes
     * (<name>.hlsl, and <name>.txt with entry, target and flags), so another
     * compiler's output can be put in its place (notes/recomp-report.md,
     * pass 42: Wine's compiler under Proton). */
    if (disk && (dump_hlsl < 0 ? (dump_hlsl = getenv("RECOMP_GPUBE_HLSL_DUMP") != NULL) : dump_hlsl)) {
        snprintf(tmp, sizeof tmp, "%.*s.hlsl", (int)strlen(path) - 4, path);
        if ((fp = fopen(tmp, "wb")) != NULL) {
            fprintf(fp, "#define CLIPDIST %s\n#define %s 1\n", defs[0].Definition, entry_def);
            fwrite(src, 1, len, fp);
            fclose(fp);
        }
        snprintf(tmp, sizeof tmp, "%.*s.txt", (int)strlen(path) - 4, path);
        if ((fp = fopen(tmp, "w")) != NULL) {
            fprintf(fp, "%s %s 0x%x\n", entry, target, flags);
            fclose(fp);
        }
    }
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    if (FAILED(D3DCompile(src, len, prefix, defs, NULL, entry, target, flags, 0,
                          &code, &err))
            && !s_no_clipdist && strstr(src, "CLIPDIST")) {
        if (err) ID3D10Blob_Release(err);
        err = NULL;
        defs[0].Definition = "TEXCOORD8";
        h = fnv64("noclip", 6, h);
        snprintf(path, sizeof path, "shader_cache\\%s_%016llx.cso", prefix, (unsigned long long)h);
        /* Each launch starts with s_no_clipdist clear, so the first such shader
         * misses under its plain name: its noclip build may be on disk. */
        ID3DBlob *cached = disk ? read_cso(path) : NULL;
        if (cached)
            code = cached;
        else
            D3DCompile(src, len, prefix, defs, NULL, entry, target, flags, 0, &code, &err);
        if (code) {
            s_no_clipdist = 1;
            fprintf(stderr, "[GPUBE] the shader compiler lacks SV_ClipDistance: clipping in pixel shaders\n");
            if (cached)
                return code;
        }
    }
    if (!code) {
        static int shown;
        if (shown++ < 8)
            fprintf(stderr, "[GPUBE] %s %s: %s\n", prefix, entry,
                    err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "failed");
        if (err) ID3D10Blob_Release(err);
        return NULL;
    }
    if (err) ID3D10Blob_Release(err);
    QueryPerformanceCounter(&t1);
    *ms = (uint64_t)((t1.QuadPart - t0.QuadPart) * 1000 / f.QuadPart) + 1;
    snprintf(tmp, sizeof tmp, "%s.%lu", path, GetCurrentThreadId());
    if (disk && (fp = fopen(tmp, "wb")) != NULL) {
        size_t n = ID3D10Blob_GetBufferSize(code);
        int ok = fwrite(ID3D10Blob_GetBufferPointer(code), 1, n, fp) == n;
        fclose(fp);
        if (!ok || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING))
            DeleteFileA(tmp);
    }
    return code;
}

static ID3DBlob *prog_compile(const char *src, size_t len, const char *entry,
                              const char *target, uint64_t *ms)
{
    return compile_cached("vsh", D3DCOMPILE_OPTIMIZATION_LEVEL1 | D3DCOMPILE_IEEE_STRICTNESS,
                          src, len, entry, target, ms);
}

/* ---- Specialized register-combiner pixel shaders ------------------------ */


typedef struct {
    uint64_t           hash;
    PshKey             key;
    ID3D11PixelShader *ps;
    int                failed;
} PshE;

#define PSH_CACHE 512
static PshE     s_psh[PSH_CACHE];
static uint32_t s_psh_count;


/* ponytail: no PSH_CLIP variants of these, so with RECOMP_GPUBE_SPEC_PS=0 or
 * a full cache a compiler without SV_ClipDistance draws unclipped. */
static ID3D11PixelShader *psh_fallback(uint32_t wbuf_mode)
{
    wbuf_mode &= 3u;
    if (!wbuf_mode)
        return s_ps_full;
    return (wbuf_mode == 2u && s_ps_full_wv) ? s_ps_full_wv : s_ps_full_w;
}

static ID3D11PixelShader *psh_get(const Nv2aRenderState *rs, const FullConsts *f, uint32_t wbuf_mode)
{
    static int spec_on = -1;
    static PshKey last_key;
    static ID3D11PixelShader *last_ps;
    PshKey key;
    uint64_t h, ms = 0;
    uint32_t i, slot, s, n;

    if (spec_on < 0) {
        const char *e = getenv("RECOMP_GPUBE_SPEC_PS");
        spec_on = !(e && e[0] == '0');
    }
    if (!spec_on)
        return psh_fallback(wbuf_mode);

    memset(&key, 0, sizeof key);
    n = f->fin[2] & 0xFFu;
    if (n > 8u) n = 8u;
    key.n_stages = n;
    key.flags = f->fin[2] >> 8;
    for (i = 0; i < n; i++)
        memcpy(key.cw[i], f->cw[i], sizeof key.cw[i]);
    key.final0 = f->fin[0];
    key.final1 = f->fin[1];
    key.stage_program = f->fin[3];
    key.stage_valid = f->stg[1];
    key.cube_mask = f->stg[2];
    key.alpha_kill = f->stg[3];
    for (s = 0; s < 4; s++)
        if (((key.stage_program >> (s * 5)) & 0x1Fu) == 5u)
            key.clip_plane_mode |= f->stg[0] & (0xFu << (s * 4));
    key.alpha_func = rs->alpha_test_enable && rs->alpha_func >= 0x200 && rs->alpha_func <= 0x207
                   ? (rs->alpha_func - 0x200) : 7u;
    key.wbuf_mode = wbuf_mode;

    if (prof_on())
        s_prof_psh_total++;

    if (last_ps && memcmp(&key, &last_key, sizeof key) == 0) {
        if (prof_on()) s_prof_psh_hits++;
        return last_ps;
    }

    h = fnv64(&key, sizeof key, 1469598103934665603ull) | 1ull;
    slot = (uint32_t)(h ^ (h >> 32)) & (PSH_CACHE - 1);
    for (i = 0; i < PSH_CACHE; i++) {
        PshE *e = &s_psh[(slot + i) & (PSH_CACHE - 1)];
        if (!e->hash) {
            size_t len = nv2a_hlsl_psh(&key, s_vsrc, sizeof s_vsrc);
            ID3DBlob *code = len ? compile_cached("psh", D3DCOMPILE_OPTIMIZATION_LEVEL3,
                                                  s_vsrc, len, "ps", "ps_5_0", &ms) : NULL;
            e->hash = h;
            e->key = key;
            if (!code || FAILED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(code),
                                                               ID3D10Blob_GetBufferSize(code), NULL, &e->ps)))
                e->failed = 1;
            if (code) ID3D10Blob_Release(code);
            s_psh_count++;
            if (e->failed)
                return psh_fallback(wbuf_mode);
            last_key = key;
            last_ps = e->ps;
            return e->ps;
        }
        if (e->hash == h && memcmp(&e->key, &key, sizeof key) == 0) {
            if (e->failed)
                return psh_fallback(wbuf_mode);
            if (prof_on()) s_prof_psh_hits++;
            last_key = key;
            last_ps = e->ps;
            return e->ps;
        }
    }
    return psh_fallback(wbuf_mode);
}

/* The shader for this batch's program and inputs. NULL if it cannot be built
 * (logged once per program). */
static Prog *prog_get(const Nv2aProgramBatch *pb)
{
    static uint32_t last_words[NV2A_VSH_SLOTS][4], last_len, last_mask;
    static Prog *last;
    static unsigned shown;
    D3D11_INPUT_ELEMENT_DESC el[NV2A_VSH_INPUTS];
    uint64_t key, ms = 0;
    uint32_t i, slot, n = 0;
    size_t len;
    ID3DBlob *code;
    Prog *p;

    if (last && pb->length == last_len && pb->input_mask == last_mask
            && !memcmp(last_words, pb->program, pb->length * 16))
        return last;
    key = fnv64(pb->program, pb->length * 16, 1469598103934665603ull);
    key = fnv64(&pb->input_mask, sizeof pb->input_mask, key) | 1;
    slot = (uint32_t)(key ^ (key >> 32)) & (PROG_CACHE - 1);
    for (i = 0; i < PROG_CACHE; i++) {
        p = &s_prog[(slot + i) & (PROG_CACHE - 1)];
        if (!p->key || p->key == key)
            break;
    }
    if (i == PROG_CACHE)
        return NULL;                            /* full: a thousand programs */
    if (!p->key) {
        p->key = key;
        len = nv2a_hlsl_prog(pb, s_vsrc, sizeof s_vsrc);
        code = len ? prog_compile(s_vsrc, len, "main", "vs_5_0", &ms) : NULL;
        if (code) {
            for (i = 0; i < NV2A_VSH_INPUTS; i++) {
                if (!((pb->input_mask >> i) & 1))
                    continue;
                el[n].SemanticName = "ATTR";
                el[n].SemanticIndex = i;
                el[n].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
                el[n].InputSlot = 0;
                el[n].AlignedByteOffset = 16 * n;
                el[n].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
                el[n].InstanceDataStepRate = 0;
                n++;
            }
            /* A program with no inputs: PADDING, declared and never read,
             * from a slot nothing is bound to (which reads 0). */
            p->stride = 16 * n;
            if (!n) {
                el[0].SemanticName = "PADDING";
                el[0].SemanticIndex = 0;
                el[0].Format = DXGI_FORMAT_R32_UINT;
                el[0].InputSlot = 1;
                el[0].AlignedByteOffset = 0;
                el[0].InputSlotClass = D3D11_INPUT_PER_INSTANCE_DATA;
                el[0].InstanceDataStepRate = 0;
                n = 1;
            }
            if (FAILED(ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(code),
                           ID3D10Blob_GetBufferSize(code), NULL, &p->vs))
                    || FAILED(ID3D11Device_CreateInputLayout(s_dev, el, n,
                           ID3D10Blob_GetBufferPointer(code), ID3D10Blob_GetBufferSize(code),
                           &p->il)))
                p->failed = 1;
            ID3D10Blob_Release(code);
        } else {
            p->failed = 1;
        }
        if (shown++ < 64)
            fprintf(stderr, "[GPUBE] vertex program %016llX: %u instructions, inputs %04X, %s\n",
                    (unsigned long long)key, pb->length, pb->input_mask,
                    p->failed ? "FAILED" : ms ? "compiled" : "from shader_cache");
        if (ms > 50 && shown < 64)
            fprintf(stderr, "[GPUBE]   compile took %llu ms\n", (unsigned long long)ms);
    }
    if (p->failed)
        return NULL;
    memcpy(last_words, pb->program, pb->length * 16);
    last_len = pb->length;
    last_mask = pb->input_mask;
    last = p;
    return p;
}

static int ib_put(const void *src, UINT bytes, UINT *off)
{
    D3D11_MAPPED_SUBRESOURCE m;
    D3D11_MAP mode = D3D11_MAP_WRITE_NO_OVERWRITE;

    if (!s_ib || bytes > s_ib_bytes) {
        D3D11_BUFFER_DESC bd;
        if (s_ib) ID3D11Buffer_Release(s_ib);
        s_ib = NULL;
        s_ib_bytes = bytes < (4u << 20) ? (4u << 20) : bytes * 2;
        memset(&bd, 0, sizeof bd);
        bd.ByteWidth = s_ib_bytes;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_ib))) {
            s_ib_bytes = 0;
            return 0;
        }
        s_ib_pos = s_ib_bytes;
    }
    if (s_ib_pos + bytes > s_ib_bytes) {
        mode = D3D11_MAP_WRITE_DISCARD;
        s_ib_pos = 0;
    }
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_ib, 0, mode, 0, &m)))
        return 0;
    memcpy((uint8_t *)m.pData + s_ib_pos, src, bytes);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_ib, 0);
    *off = s_ib_pos;
    s_ib_pos += (bytes + 15u) & ~15u;
    return 1;
}

/* RECOMP_GPUBE_VSH_CHECK=<n>: the first n batches of every program (default
 * 4) have up to 64 vertices run through the program twice -- by this shader on
 * the GPU (its compute twin, same prog()) and by the CPU interpreter
 * (nv2a_vsh_run) -- and every output value is compared. "Differ" counts
 * values more than 1e-6 apart relative to their size; the largest relative
 * difference is reported with them. */
static void prog_check(Prog *p, const Nv2aProgramBatch *pb)
{
    static int left = -1;
    static ID3D11Buffer *in_buf, *out_buf, *stage;
    static ID3D11ShaderResourceView *in_srv;
    static ID3D11UnorderedAccessView *out_uav;
    static float in16[64][NV2A_VSH_INPUTS][4];
    static uint64_t vals, differ, nan_mismatch;
    static double worst;
    D3D11_MAPPED_SUBRESOURCE m;
    ID3D11ShaderResourceView *no_srv = NULL;
    ID3D11UnorderedAccessView *no_uav = NULL;
    uint32_t n = pb->vertex_count < 64 ? pb->vertex_count : 64, v, a, j, stride = p->stride / 16;
    uint32_t bdiff = 0;
    double bworst = 0.0;

    if (left < 0) {
        const char *e = getenv("RECOMP_GPUBE_VSH_CHECK");
        left = e ? (atoi(e) > 0 ? atoi(e) : 4) : 0;
    }
    if (!left || !n || p->checks >= (uint32_t)left)
        return;
    p->checks++;
    if (!in_buf) {
        D3D11_BUFFER_DESC bd;
        memset(&bd, 0, sizeof bd);
        bd.ByteWidth = sizeof in16;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = 16;
        ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &in_buf);
        bd.ByteWidth = 64 * sizeof(Nv2aVshOutput);
        bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        bd.StructureByteStride = sizeof(Nv2aVshOutput);
        ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &out_buf);
        bd.Usage = D3D11_USAGE_STAGING;
        bd.BindFlags = 0;
        bd.MiscFlags = 0;
        bd.StructureByteStride = 0;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &stage);
        if (in_buf) ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)in_buf, NULL, &in_srv);
        if (out_buf) ID3D11Device_CreateUnorderedAccessView(s_dev, (ID3D11Resource *)out_buf, NULL, &out_uav);
    }
    if (!in_srv || !out_uav || !stage)
        return;
    if (!p->cs) {
        uint64_t ms;
        size_t len = nv2a_hlsl_prog(pb, s_vsrc, sizeof s_vsrc);
        ID3DBlob *code = len ? prog_compile(s_vsrc, len, "cs", "cs_5_0", &ms) : NULL;
        if (!code)
            return;
        ID3D11Device_CreateComputeShader(s_dev, ID3D10Blob_GetBufferPointer(code),
                                         ID3D10Blob_GetBufferSize(code), NULL, &p->cs);
        ID3D10Blob_Release(code);
        if (!p->cs)
            return;
    }
    memset(in16, 0, sizeof in16);
    for (v = 0; v < n; v++) {
        const float *src = pb->inputs + (size_t)v * stride * 4;
        for (a = 0, j = 0; a < NV2A_VSH_INPUTS; a++)
            if ((pb->input_mask >> a) & 1)
                memcpy(in16[v][a], src + 4 * j++, 16);
    }
    ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)in_buf, 0, NULL, in16, 0, 0);
    ID3D11DeviceContext_CSSetShader(s_ctx, p->cs, NULL, 0);
    ID3D11DeviceContext_CSSetConstantBuffers(s_ctx, 2, 1, &s_cb_prog);
    ID3D11DeviceContext_CSSetShaderResources(s_ctx, 0, 1, &in_srv);
    ID3D11DeviceContext_CSSetUnorderedAccessViews(s_ctx, 0, 1, &out_uav, NULL);
    ID3D11DeviceContext_Dispatch(s_ctx, 1, 1, 1);
    ID3D11DeviceContext_CSSetShaderResources(s_ctx, 0, 1, &no_srv);
    ID3D11DeviceContext_CSSetUnorderedAccessViews(s_ctx, 0, 1, &no_uav, NULL);
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)stage, (ID3D11Resource *)out_buf);
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)stage, 0, D3D11_MAP_READ, 0, &m)))
        return;
    for (v = 0; v < n; v++) {
        Nv2aVshOutput ref;
        const float *g = (const float *)((const Nv2aVshOutput *)m.pData + v), *c = (const float *)&ref;
        if (!nv2a_vsh_run((const float (*)[4])in16[v], &ref))
            continue;
        for (j = 0; j < sizeof ref / sizeof(float); j++) {
            double x = c[j], y = g[j], d, mag;
            vals++;
            if (x != x || y != y) {
                if ((x != x) != (y != y)) { nan_mismatch++; bdiff++; }
                continue;
            }
            if (x == y)
                continue;
            mag = fabs(x) > fabs(y) ? fabs(x) : fabs(y);
            d = isinf(x) || isinf(y) ? 1.0 : fabs(x - y) / (mag > 1e-30 ? mag : 1e-30);
            if (d > bworst) bworst = d;
            if (d > 1e-6) bdiff++;
        }
    }
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)stage, 0);
    differ += bdiff;
    if (bworst > worst) worst = bworst;
    if (bdiff || p->checks == 1)
        fprintf(stderr, "[GPUBE-VSHCHECK] program %016llX, %u vertices: %u values differ "
                        "(largest %.3g); all checks: %llu of %llu values, %llu NaN mismatches, "
                        "largest %.3g\n", (unsigned long long)p->key, n, bdiff, bworst,
                (unsigned long long)differ, (unsigned long long)vals,
                (unsigned long long)nan_mismatch, worst);
}

static void draw_indexed_combiner(const Nv2aRenderState *rs, const Nv2aBatch *b,
                                  ID3D11InputLayout *il, ID3D11VertexShader *vs,
                                  UINT stride, UINT vbytes, UINT voff, UINT ioff,
                                  ID3D11Buffer *vs_cb2, UINT index_count,
                                  RecDrawSnap *rec_out)
{
    RecDrawSnap snap;
    ID3D11Buffer *vcb[3];
    ID3D11Buffer *pcb[2];

    memset(snap.srv2, 0, sizeof snap.srv2);
    memset(snap.srvc, 0, sizeof snap.srvc);
    memset(snap.smp, 0, sizeof snap.smp);
    full_consts(b, &snap.f, snap.srv2, snap.srvc, snap.smp);
    fill_vp_alpha(&snap.k, rs);
    wbuf_fill(&snap.k, rs, b);
    upload_cb_cached(s_cb, &snap.k, sizeof snap.k, &s_cb_last, &s_cb_last_ok);
    upload_cb_cached(s_cb_full, &snap.f, sizeof snap.f, &s_cb_full_last, &s_cb_full_last_ok);

    ID3D11DeviceContext_IASetInputLayout(s_ctx, il);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    if (vbytes)
        ID3D11DeviceContext_IASetVertexBuffers(s_ctx, 0, 1, &s_vb, &stride, &voff);
    ID3D11DeviceContext_IASetIndexBuffer(s_ctx, s_ib, DXGI_FORMAT_R32_UINT, ioff);
    ID3D11DeviceContext_VSSetShader(s_ctx, vs, NULL, 0);
    vcb[0] = s_cb; vcb[1] = NULL; vcb[2] = vs_cb2;
    ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 0, 3, vcb);
    pcb[0] = s_cb; pcb[1] = s_cb_full;
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 0, 2, pcb);
    snap.rstate = raster_clip_rect(rs, &snap.scissor);
    snap.ps = psh_get(rs, &snap.f, (wbuf_on(rs) ? 2u : 0u) | (s_no_clipdist ? PSH_CLIP : 0u));
    set_rs_cached(snap.rstate);
    set_ps_cached(snap.ps);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 4, snap.srv2);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 4, 4, snap.srvc);
    ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 4, snap.smp);
    set_output_state_out(rs, &snap.bs, snap.bf, &snap.dss, &snap.sref);
    ID3D11DeviceContext_DrawIndexed(s_ctx, index_count, 0, 0);
    s_cur_rt->dirty = s_cur_rt->drawn = 1;
    s_cur_rt->draws++;
    if (rec_out)
        *rec_out = snap;
}

static void rec_record_prog(const Nv2aSurface *s, const Nv2aBatch *b, const ProgConsts *pc,
                            ID3D11VertexShader *vs, ID3D11InputLayout *il, UINT stride,
                            const RecDrawSnap *snap);

static void draw_program(const Nv2aSurface *s, const Nv2aBatch *b)
{
    const Nv2aProgramBatch *pb = b->program;
    const Nv2aRenderState *rs = b->state;
    ProgConsts pc;
    RecDrawSnap snap;
    UINT voff = 0, ioff = 0, vbytes;
    Prog *p;
    int rec_on;

    if (!pb->index_count || !device_up() || !bind(s, rs))
        return;
    if (!(p = prog_get(pb)))
        return;
    vbytes = pb->vertex_count * p->stride;
    if (vbytes && (!vb_reserve(vbytes) || !vb_put(pb->inputs, vbytes, &voff)))
        return;
    if (!ib_put(pb->indices, pb->index_count * 4u, &ioff))
        return;
    if (!s_cb_prog) {
        D3D11_BUFFER_DESC bd;
        memset(&bd, 0, sizeof bd);
        bd.ByteWidth = sizeof(ProgConsts);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_cb_prog)))
            return;
    }
    memcpy(pc.c, pb->constants, sizeof pc.c);
    pc.pa[0] = pb->aa_sx;
    pc.pa[1] = pb->aa_sy;
    pc.pa[2] = pb->near_z;
    pc.pa[3] = pb->clip_near_z ? 1.0f : 0.0f;
    pc.pf[0] = pb->fog_enable ? 1.0f : 0.0f;
    pc.pf[1] = (float)pb->fog_mode;
    pc.pf[2] = pb->fog_param[0];
    pc.pf[3] = pb->fog_param[1];
#ifdef NV2A_BACKEND_HAS_CARRY_FOG
    memcpy(pc.cf, pb->carry_fog, sizeof pc.cf);
#else
    pc.cf[0] = pc.cf[1] = pc.cf[2] = 0.0f;
    pc.cf[3] = 1.0f;
#endif
    upload_cb_cached(s_cb_prog, &pc, sizeof pc, &s_prog_last, &s_prog_last_ok);
    prog_check(p, pb);
    rec_on = rec_should_record(s);
    draw_indexed_combiner(rs, b, p->il, p->vs, p->stride, vbytes, voff, ioff,
                          s_cb_prog, pb->index_count, rec_on ? &snap : NULL);
    if (rec_on)
        rec_record_prog(s, b, &pc, p->vs, p->il, p->stride, &snap);
}

/* ---- Fixed-function T&L on the GPU (Nv2aFfpBatch) ---------------------- */


static ID3D11VertexShader *s_vs_ffp;
static ID3D11InputLayout  *s_il_ffp;
static ID3D11Buffer       *s_cb_ffp;
static FfpConsts           s_ffp_last;
static int                 s_ffp_failed;

static int ffp_ensure(void)
{
    static const D3D11_INPUT_ELEMENT_DESC il[] = {
        { "ATTR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0,   0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "ATTR", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0,  16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "ATTR", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 0,  32, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "ATTR", 3, DXGI_FORMAT_R32G32B32A32_FLOAT, 0,  48, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "ATTR", 4, DXGI_FORMAT_R32G32B32A32_FLOAT, 0,  64, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "ATTR", 5, DXGI_FORMAT_R32G32B32A32_FLOAT, 0,  80, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "ATTR", 6, DXGI_FORMAT_R32G32B32A32_FLOAT, 0,  96, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "ATTR", 7, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 112, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    size_t len;
    uint64_t ms = 0;
    ID3DBlob *code;
    D3D11_BUFFER_DESC bd;

    if (s_vs_ffp && s_il_ffp && s_cb_ffp)
        return 1;
    if (s_ffp_failed)
        return 0;

    len = nv2a_hlsl_ffp(s_vsrc, sizeof s_vsrc);

    if (!len) {
        s_ffp_failed = 1;
        return 0;
    }
    code = compile_cached("ffp", D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS,
                          s_vsrc, len, "main", "vs_5_0", &ms);
    if (!code || FAILED(ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(code),
                                                        ID3D10Blob_GetBufferSize(code), NULL, &s_vs_ffp))
            || FAILED(ID3D11Device_CreateInputLayout(s_dev, il, (UINT)(sizeof il / sizeof il[0]),
                                                     ID3D10Blob_GetBufferPointer(code),
                                                     ID3D10Blob_GetBufferSize(code), &s_il_ffp))) {
        if (code) ID3D10Blob_Release(code);
        s_ffp_failed = 1;
        fprintf(stderr, "[GPUBE] ffp vertex shader FAILED\n");
        return 0;
    }
    ID3D10Blob_Release(code);
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = sizeof(FfpConsts);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_cb_ffp))) {
        s_ffp_failed = 1;
        return 0;
    }
    fprintf(stderr, "[GPUBE] ffp vertex shader %s\n", ms ? "compiled" : "from shader_cache");
    return 1;
}

static void rec_record_ffp(const Nv2aSurface *s, const Nv2aBatch *b, const FfpConsts *fc,
                           const RecDrawSnap *snap);

static void draw_ffp(const Nv2aSurface *s, const Nv2aBatch *b)
{
    const Nv2aFfpBatch *fb = b->ffp;
    const Nv2aRenderState *rs = b->state;
    FfpConsts fc;
    UINT voff = 0, ioff = 0, vbytes, stride = (UINT)sizeof(Nv2aFfpVertex);
    uint32_t i, st, tg_any = 0, tm_mask = 0;

    if (!fb->index_count || !device_up() || !bind(s, rs) || !ffp_ensure())
        return;
    vbytes = fb->vertex_count * stride;
    if (vbytes && (!vb_reserve(vbytes) || !vb_put(fb->vertices, vbytes, &voff)))
        return;
    if (!ib_put(fb->indices, fb->index_count * 4u, &ioff))
        return;

    memset(&fc, 0, sizeof fc);
    memcpy(fc.composite, fb->composite, sizeof fc.composite);
    memcpy(fc.mv, fb->model_view, sizeof fc.mv);
    memcpy(fc.inv_mv, fb->inv_mv, sizeof fc.inv_mv);
    for (st = 0; st < 4; st++) {
        if (fb->texmat_enable[st]) {
            tm_mask |= 1u << st;
            memcpy(fc.tex_mat[st * 4u], fb->texmat[st], 64);
        }
        for (i = 0; i < 3; i++) {
            uint32_t md = fb->texgen_mode[st][i];
            fc.tg_mode[st][i] = md;
            if (md == 0x2400u)
                memcpy(fc.tg_plane[st * 3u + i], fb->texgen_plane[st][i], 16);
            if (md == 0x2400u || md == 0x8511u || md == 0x8512u || (md == 0x2402u && i < 2u))
                tg_any |= 1u << (st * 3u + i);
        }
    }
    fc.tg_mode[0][3] = fb->fog_gen_mode;
    memcpy(fc.vp_off, fb->vp_off, sizeof fc.vp_off);
    fc.pa[0] = fb->aa_sx;
    fc.pa[1] = fb->aa_sy;
    fc.pa[2] = fb->near_z;
    fc.pa[3] = fb->clip_near_z ? 1.0f : 0.0f;
    fc.pf[0] = fb->fog_enable ? 1.0f : 0.0f;
    fc.pf[1] = (float)fb->fog_mode;
    fc.pf[2] = fb->fog_param[0];
    fc.pf[3] = fb->fog_param[1];
    memcpy(fc.fog_plane, fb->fog_plane, sizeof fc.fog_plane);
    memcpy(fc.scene_amb, fb->scene_ambient, sizeof fc.scene_amb);
    memcpy(fc.mat_emiss, fb->mat_emission, sizeof fc.mat_emiss);
    fc.flags[0] = (fb->lighting_enable ? 1u : 0u)
                | ((fb->attr_flags & NV2A_FFP_ATTR_NORMAL) ? 2u : 0u)
                | ((fb->attr_flags & NV2A_FFP_ATTR_COLOR) ? 4u : 0u)
                | ((fb->attr_flags & NV2A_FFP_ATTR_SPECULAR) ? 8u : 0u)
                | (fb->normalize_enable ? 16u : 0u)
                | (fb->flip_normals ? 32u : 0u)
                | (tm_mask << 8);
    fc.flags[1] = fb->light_mask;
    fc.flags[2] = fb->colmat;
    fc.flags[3] = tg_any;
    for (i = 0; i < 8; i++) {
        if (!fb->lights[i].kind)
            continue;
        memcpy(fc.light_amb[i], fb->lights[i].ambient, 16);
        memcpy(fc.light_dif[i], fb->lights[i].diffuse, 16);
        memcpy(fc.light_pos[i], fb->lights[i].dir_or_pos, 16);
        memcpy(fc.light_att[i], fb->lights[i].atten, 16);
    }

    upload_cb_cached(s_cb_ffp, &fc, sizeof fc, &s_ffp_last, &s_ffp_last_ok);
    {
        RecDrawSnap snap;
        int rec_on = rec_should_record(s);
        draw_indexed_combiner(rs, b, s_il_ffp, s_vs_ffp, stride, vbytes, voff, ioff,
                              s_cb_ffp, fb->index_count, rec_on ? &snap : NULL);
        if (rec_on)
            rec_record_ffp(s, b, &fc, &snap);
    }
    if (prof_on())
        s_prof_ffp_draws++;
}

static void cmp_write_bmp(const char *path, uint32_t w, uint32_t h,
                          const uint8_t *base, uint32_t pitch, uint32_t bpp,
                          const uint8_t *base2, uint32_t pitch2);

/* ---- Frame recording & 3D interpolation (>30 FPS presentation) ---------- */

enum {
    REC_CLEAR  = 1,
    REC_FFP    = 2,
    REC_PROG   = 3,
    REC_FULL   = 4,
    REC_SIMPLE = 5
};

typedef struct {
    int kind;
    uint32_t color_va, pitch;
    int has_zeta;

    /* REC_CLEAR */
    uint32_t clear_flags;
    float clear_color[4];
    float clear_depth;
    uint8_t clear_stencil;

    /* Draw buffers inside parent RecFrame */
    size_t vb_off, vb_bytes;
    UINT vtx_count, vtx_stride;
    size_t ib_off;
    UINT ib_count;
    size_t ffp_idx;
    size_t prog_idx;

    /* Pipeline & shaders */
    ID3D11VertexShader       *prog_vs;
    ID3D11InputLayout        *prog_il;
    FullConsts                f;
    Consts                    k;
    ID3D11ShaderResourceView *srv2[4];
    ID3D11ShaderResourceView *srvc[4];
    ID3D11SamplerState       *smp[4];
    ID3D11PixelShader        *ps;
    ID3D11RasterizerState    *rstate;
    D3D11_RECT                scissor;
    ID3D11BlendState         *bs;
    float                     bf[4];
    ID3D11DepthStencilState  *dss;
    uint32_t                  sref;

    /* Matching & decomposed 3D transform metadata (REC_FFP) */
    uint64_t exact_key;
    uint64_t topo_key;
    int      is_3d;
    int      mv_ok;
    int      proj_ok;
    int      mv_from_composite;
    int      mv_is_identity;
    int      lighting_on;
    float    mv_eff[4][4];
    float    mv_T[3], mv_q[4], mv_S[3];
    float    proj_vp[4][4];
    float    centroid_local[3];
    float    centroid_eye[3];
    int      inv_mv_transposed;
    int      match_idx;
    int      match_vlerp;
    uint8_t  blend, zwrite, ztest;
    uint64_t mat_key;           /* hash of textures and state, part of topo_key */
    int      particle, grouped; /* rec_analyze_particle */
    float    size;              /* ... half its diagonal */
    int      has_vel;
    float    vel[3];            /* its own motion since the last frame, in eye space */
    int      match_eye;         /* rec_match_shapes: corners moved in eye space */
    int      view[4];           /* the part of the picture it draws in: left, top, right, bottom */
    int      loop_from;         /* rec_match_loops: the draw it was matched with before, or -1 */
    int      own_view;          /* a picture within the picture (minimap), not the world's camera */
} RecCmd;

typedef struct {
    RecCmd     *cmds;
    size_t      cmd_count, cmd_cap;
    uint8_t    *vb_data;
    size_t      vb_used, vb_cap;
    uint32_t   *ib_data;
    size_t      ib_used, ib_cap;
    FfpConsts  *ffp_data;
    size_t      ffp_used, ffp_cap;
    ProgConsts *prog_data;
    size_t      prog_used, prog_cap;

    int         pins;           /* in use by the window thread */
    int         analyzed, matched;
    LONGLONG    show_qpc, show_ticks;   /* when to move to this frame, and for how long */
    uint32_t    seq;            /* counts recorded frames */
    uint32_t    fb_va, pitch, tw, th, w, h;
    float       fx, fy;
    int         has_clear;
    uint32_t    ffp_3d_count;
    int         scene_cut;
    int         has_proj_vp;
    float       proj_vp[4][4];
    float       proj_vp_inv[4][4];
    int         cam_ok;
    float       cam_dv[4][4];
    float       cam_dv_inv[4][4];
    float       cam_T[3], cam_q[4];
    uint32_t    cam_inliers;
    uint32_t    stat_exact, stat_vlerp, stat_unmatched, stat_2d, stat_cuts, stat_stale_mv;
    uint32_t    stat_part, stat_part_new;
} RecFrame;

/* Recorded frames: the one being recorded, the last three shown or to be shown
 * (newest first), and two the window thread may hold on to. */
#define REC_POOL 6
static RecFrame         s_rec[REC_POOL];
static int              s_rec_build = 0;        /* -1: none free */
static int              s_rec_hist[3] = { -1, -1, -1 };
static uint32_t         s_rec_seq;
static int              s_interp_busy;          /* window thread is drawing to s_interp_rt */
static int              s_interp_drop;          /* ... which is to be freed after */
static int              s_rec_committed = 0;
static GuestSharedFrame s_latest_shared;

static ID3D11Texture2D          *s_interp_rt, *s_interp_ds;
static ID3D11RenderTargetView   *s_interp_rtv;
static ID3D11DepthStencilView   *s_interp_dsv;
static uint32_t                  s_interp_w, s_interp_h;

static int      *s_match_head, *s_match_next;
static uint8_t  *s_match_used;
static size_t    s_match_ht_cap, s_match_item_cap;

static LONGLONG  s_interp_qpc_freq;
static LONGLONG  s_interp_flip_qpc;
static LONGLONG  s_interp_dt_ticks;
static int       s_last_proj_ok;
static uint32_t  s_last_proj_w, s_last_proj_h;
static float     s_last_proj_vp[4][4];

static int interp_diag_on(void)
{
    if (s_interp_diag < 0) {
        const char *e = getenv("RECOMP_INTERP_DIAG");
        s_interp_diag = (e && e[0] != '0') ? 1 : 0;
    }
    return s_interp_diag;
}

static uint64_t fnv1a_bytes(uint64_t h, const void *data, size_t bytes)
{
    const uint8_t *p = (const uint8_t *)data;
    size_t i;
    for (i = 0; i < bytes; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static uint64_t fnv1a_u32(uint64_t h, uint32_t v)
{
    return fnv1a_bytes(h, &v, sizeof v);
}

static void mat4_mul(const float A[4][4], const float B[4][4], float C[4][4])
{
    int i, j, k;
    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            float s = 0.0f;
            for (k = 0; k < 4; k++)
                s += A[i][k] * B[k][j];
            C[i][j] = s;
        }
    }
}

static void mat4_transpose(const float A[4][4], float T[4][4])
{
    int i, j;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            T[i][j] = A[j][i];
}

static int mat4_invert(const float m_in[4][4], float inv_out[4][4])
{
    const float *m = &m_in[0][0];
    float inv[16], det;
    int i;

    inv[0] = m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15]
           + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    inv[4] = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15]
           - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    inv[8] = m[4]*m[9]*m[15] - m[4]*m[11]*m[13] - m[8]*m[5]*m[15]
           + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14] + m[4]*m[10]*m[13] + m[8]*m[5]*m[14]
            - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];

    inv[1] = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15]
           - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    inv[5] = m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15]
           + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    inv[9] = -m[0]*m[9]*m[15] + m[0]*m[11]*m[13] + m[8]*m[1]*m[15]
           - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    inv[13] = m[0]*m[9]*m[14] - m[0]*m[10]*m[13] - m[8]*m[1]*m[14]
            + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];

    inv[2] = m[1]*m[6]*m[15] - m[1]*m[7]*m[14] - m[5]*m[2]*m[15]
           + m[5]*m[3]*m[14] + m[13]*m[2]*m[7] - m[13]*m[3]*m[6];
    inv[6] = -m[0]*m[6]*m[15] + m[0]*m[7]*m[14] + m[4]*m[2]*m[15]
           - m[4]*m[3]*m[14] - m[12]*m[2]*m[7] + m[12]*m[3]*m[6];
    inv[10] = m[0]*m[5]*m[15] - m[0]*m[7]*m[13] - m[4]*m[1]*m[15]
            + m[4]*m[3]*m[13] + m[12]*m[1]*m[7] - m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14] + m[0]*m[6]*m[13] + m[4]*m[1]*m[14]
            - m[4]*m[2]*m[13] - m[12]*m[1]*m[6] + m[12]*m[2]*m[5];

    inv[3] = -m[1]*m[6]*m[11] + m[1]*m[7]*m[10] + m[5]*m[2]*m[11]
           - m[5]*m[3]*m[10] - m[9]*m[2]*m[7] + m[9]*m[3]*m[6];
    inv[7] = m[0]*m[6]*m[11] - m[0]*m[7]*m[10] - m[4]*m[2]*m[11]
           + m[4]*m[3]*m[10] + m[8]*m[2]*m[7] - m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11] + m[0]*m[7]*m[9] + m[4]*m[1]*m[11]
            - m[4]*m[3]*m[9] - m[8]*m[1]*m[7] + m[8]*m[3]*m[5];
    inv[15] = m[0]*m[5]*m[10] - m[0]*m[6]*m[9] - m[4]*m[1]*m[10]
            + m[4]*m[2]*m[9] + m[8]*m[1]*m[6] - m[8]*m[2]*m[5];

    det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
    if (fabsf(det) < 1e-12f || !isfinite(det))
        return 0;
    det = 1.0f / det;
    for (i = 0; i < 16; i++) {
        inv_out[i / 4][i % 4] = inv[i] * det;
        if (!isfinite(inv_out[i / 4][i % 4]))
            return 0;
    }
    return 1;
}

static int mv_decompose(const float mv[4][4], float T[3], float q[4], float S[3])
{
    float r0[3], r1[3], r2[3], cx[3], det, tr, s, d01, len;
    float R[3][3];
    int i;

    if (fabsf(mv[3][0]) > 1e-4f || fabsf(mv[3][1]) > 1e-4f
            || fabsf(mv[3][2]) > 1e-4f || fabsf(mv[3][3] - 1.0f) > 1e-3f)
        return 0;

    for (i = 0; i < 3; i++) {
        T[i] = mv[i][3];
        r0[i] = mv[i][0];
        r1[i] = mv[i][1];
        r2[i] = mv[i][2];
    }
    S[0] = sqrtf(r0[0]*r0[0] + r0[1]*r0[1] + r0[2]*r0[2]);
    S[1] = sqrtf(r1[0]*r1[0] + r1[1]*r1[1] + r1[2]*r1[2]);
    S[2] = sqrtf(r2[0]*r2[0] + r2[1]*r2[1] + r2[2]*r2[2]);
    if (S[0] < 1e-7f || S[1] < 1e-7f || S[2] < 1e-7f)
        return 0;
    for (i = 0; i < 3; i++) {
        r0[i] /= S[0];
        r1[i] /= S[1];
        r2[i] /= S[2];
    }
    cx[0] = r1[1]*r2[2] - r1[2]*r2[1];
    cx[1] = r1[2]*r2[0] - r1[0]*r2[2];
    cx[2] = r1[0]*r2[1] - r1[1]*r2[0];
    det = r0[0]*cx[0] + r0[1]*cx[1] + r0[2]*cx[2];
    if (fabsf(det) < 0.25f)
        return 0;
    if (det < 0.0f) {
        S[0] = -S[0];
        r0[0] = -r0[0]; r0[1] = -r0[1]; r0[2] = -r0[2];
    }
    /* Orthonormalize R gently via Gram-Schmidt */
    d01 = r0[0]*r1[0] + r0[1]*r1[1] + r0[2]*r1[2];
    for (i = 0; i < 3; i++)
        r1[i] -= d01 * r0[i];
    len = sqrtf(r1[0]*r1[0] + r1[1]*r1[1] + r1[2]*r1[2]);
    if (len < 1e-6f)
        return 0;
    for (i = 0; i < 3; i++)
        r1[i] /= len;
    r2[0] = r0[1]*r1[2] - r0[2]*r1[1];
    r2[1] = r0[2]*r1[0] - r0[0]*r1[2];
    r2[2] = r0[0]*r1[1] - r0[1]*r1[0];
    for (i = 0; i < 3; i++) {
        R[i][0] = r0[i];
        R[i][1] = r1[i];
        R[i][2] = r2[i];
    }

    tr = R[0][0] + R[1][1] + R[2][2];
    if (tr > 0.0f) {
        s = sqrtf(tr + 1.0f) * 2.0f;
        q[0] = 0.25f * s;
        q[1] = (R[2][1] - R[1][2]) / s;
        q[2] = (R[0][2] - R[2][0]) / s;
        q[3] = (R[1][0] - R[0][1]) / s;
    } else if (R[0][0] > R[1][1] && R[0][0] > R[2][2]) {
        s = sqrtf(1.0f + R[0][0] - R[1][1] - R[2][2]) * 2.0f;
        q[0] = (R[2][1] - R[1][2]) / s;
        q[1] = 0.25f * s;
        q[2] = (R[0][1] + R[1][0]) / s;
        q[3] = (R[0][2] + R[2][0]) / s;
    } else if (R[1][1] > R[2][2]) {
        s = sqrtf(1.0f + R[1][1] - R[0][0] - R[2][2]) * 2.0f;
        q[0] = (R[0][2] - R[2][0]) / s;
        q[1] = (R[0][1] + R[1][0]) / s;
        q[2] = 0.25f * s;
        q[3] = (R[1][2] + R[2][1]) / s;
    } else {
        s = sqrtf(1.0f + R[2][2] - R[0][0] - R[1][1]) * 2.0f;
        q[0] = (R[1][0] - R[0][1]) / s;
        q[1] = (R[0][2] + R[2][0]) / s;
        q[2] = (R[1][2] + R[2][1]) / s;
        q[3] = 0.25f * s;
    }
    len = sqrtf(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]);
    if (len < 1e-6f)
        return 0;
    for (i = 0; i < 4; i++)
        q[i] /= len;
    return 1;
}

static void quat_slerp(const float a[4], const float b_in[4], float t, float out[4])
{
    float b[4], cosom, len;
    int i;

    cosom = a[0]*b_in[0] + a[1]*b_in[1] + a[2]*b_in[2] + a[3]*b_in[3];
    if (cosom < 0.0f) {
        cosom = -cosom;
        for (i = 0; i < 4; i++) b[i] = -b_in[i];
    } else {
        for (i = 0; i < 4; i++) b[i] = b_in[i];
    }
    if (cosom > 0.9995f) {
        for (i = 0; i < 4; i++)
            out[i] = a[i] + t * (b[i] - a[i]);
    } else {
        float omega = acosf(cosom > 1.0f ? 1.0f : cosom);
        float sinom = sinf(omega);
        float s0 = sinf((1.0f - t) * omega) / sinom;
        float s1 = sinf(t * omega) / sinom;
        for (i = 0; i < 4; i++)
            out[i] = s0 * a[i] + s1 * b[i];
    }
    len = sqrtf(out[0]*out[0] + out[1]*out[1] + out[2]*out[2] + out[3]*out[3]);
    if (len > 1e-8f)
        for (i = 0; i < 4; i++) out[i] /= len;
}

static void mv_compose(const float T[3], const float q[4], const float S[3], float mv[4][4])
{
    float w = q[0], x = q[1], y = q[2], z = q[3];
    float R[3][3];
    int i, j;

    R[0][0] = 1.0f - 2.0f*(y*y + z*z);
    R[0][1] = 2.0f*(x*y - z*w);
    R[0][2] = 2.0f*(x*z + y*w);
    R[1][0] = 2.0f*(x*y + z*w);
    R[1][1] = 1.0f - 2.0f*(x*x + z*z);
    R[1][2] = 2.0f*(y*z - x*w);
    R[2][0] = 2.0f*(x*z - y*w);
    R[2][1] = 2.0f*(y*z + x*w);
    R[2][2] = 1.0f - 2.0f*(x*x + y*y);

    for (i = 0; i < 3; i++) {
        for (j = 0; j < 3; j++)
            mv[i][j] = R[i][j] * S[j];
        mv[i][3] = T[i];
    }
    mv[3][0] = mv[3][1] = mv[3][2] = 0.0f;
    mv[3][3] = 1.0f;
}

static int mat4_is_identity(const float M[4][4])
{
    int i, j;
    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            float want = (i == j) ? 1.0f : 0.0f;
            if (fabsf(M[i][j] - want) > 1e-4f)
                return 0;
        }
    }
    return 1;
}

static void mat4_transform_pt(const float M[4][4], const float p[3], float out[3])
{
    int i;
    for (i = 0; i < 3; i++)
        out[i] = M[i][0]*p[0] + M[i][1]*p[1] + M[i][2]*p[2] + M[i][3];
}

static int is_clean_proj_vp(const float P[4][4])
{
    float p00 = fabsf(P[0][0]), p11 = fabsf(P[1][1]), p32 = fabsf(P[3][2]);
    float p2mag = fabsf(P[2][2]) + fabsf(P[2][3]) + 1.0f;
    if (p00 < 1.0f || p11 < 1.0f || p32 < 0.1f)
        return 0;
    if (fabsf(P[3][0]) + fabsf(P[3][1]) + fabsf(P[3][3]) > 1e-2f * p32)
        return 0;
    if (fabsf(P[0][1]) + fabsf(P[0][3]) > 1e-2f * p00)
        return 0;
    if (fabsf(P[1][0]) + fabsf(P[1][3]) > 1e-2f * p11)
        return 0;
    if (fabsf(P[2][0]) + fabsf(P[2][1]) > 1e-2f * p2mag)
        return 0;
    return 1;
}

static void rec_reset(RecFrame *rf)
{
    size_t i, s;
    for (i = 0; i < rf->cmd_count; i++) {
        for (s = 0; s < 4; s++) {
            if (rf->cmds[i].srv2[s]) ID3D11ShaderResourceView_Release(rf->cmds[i].srv2[s]);
            if (rf->cmds[i].srvc[s]) ID3D11ShaderResourceView_Release(rf->cmds[i].srvc[s]);
        }
    }
    rf->cmd_count = 0;
    rf->vb_used = 0;
    rf->ib_used = 0;
    rf->ffp_used = 0;
    rf->prog_used = 0;
    rf->fb_va = 0;
    rf->pitch = 0;
    rf->has_clear = 0;
    rf->ffp_3d_count = 0;
    rf->analyzed = rf->matched = 0;
    rf->scene_cut = 0;
    rf->has_proj_vp = 0;
    rf->cam_ok = 0;
    rf->cam_inliers = 0;
    rf->stat_exact = rf->stat_vlerp = rf->stat_unmatched = rf->stat_2d = rf->stat_cuts = rf->stat_stale_mv = 0;
}

/* Next frame to record into. */
static void rec_pick_build(void)
{
    int i;
    s_rec_build = -1;
    for (i = 0; i < REC_POOL; i++)
        if (!s_rec[i].pins && i != s_rec_hist[0] && i != s_rec_hist[1] && i != s_rec_hist[2]) {
            rec_reset(&s_rec[i]);
            s_rec_build = i;
            return;
        }
}

static void rec_free_interp_surfaces(void)
{
    s_interp_drop = s_interp_busy;
    if (s_interp_busy)
        return;
    if (s_interp_rtv) { ID3D11RenderTargetView_Release(s_interp_rtv); s_interp_rtv = NULL; }
    if (s_interp_rt)  { ID3D11Texture2D_Release(s_interp_rt);         s_interp_rt = NULL; }
    if (s_interp_dsv) { ID3D11DepthStencilView_Release(s_interp_dsv); s_interp_dsv = NULL; }
    if (s_interp_ds)  { ID3D11Texture2D_Release(s_interp_ds);         s_interp_ds = NULL; }
    s_interp_w = s_interp_h = 0;
}

static void rec_clear_history(void)
{
    int i;
    s_rec_hist[0] = s_rec_hist[1] = s_rec_hist[2] = -1;
    for (i = 0; i < REC_POOL; i++)
        if (!s_rec[i].pins)
            rec_reset(&s_rec[i]);
    rec_pick_build();
    s_rec_committed = 0;
    s_interp_flip_qpc = 0;
    memset(&s_latest_shared, 0, sizeof s_latest_shared);
}

static int rec_should_record(const Nv2aSurface *s)
{
    if (s_rec_build < 0 || !guest_frame_get_interp() || nv2a_backend_shadow())
        return 0;
    if (!s || SURF_SWZ(s) || s->bytes_per_pixel != 4)
        return 0;
    /* Only what can be the shown frame: not render-to-texture. */
    if (!s_cur_rt || s_cur_rt->swz || !s_cur_rt->scalable)
        return 0;
    return 1;
}

static int rec_push_vb(RecFrame *rf, const void *src, size_t bytes, size_t *out_off)
{
    size_t aligned;
    if (!bytes) {
        *out_off = rf->vb_used;
        return 1;
    }
    aligned = (rf->vb_used + 15u) & ~((size_t)15u);
    if (aligned + bytes > rf->vb_cap) {
        size_t ncap = rf->vb_cap ? rf->vb_cap * 2 : (4u << 20);
        uint8_t *p;
        while (ncap < aligned + bytes)
            ncap *= 2;
        p = (uint8_t *)realloc(rf->vb_data, ncap);
        if (!p) return 0;
        rf->vb_data = p;
        rf->vb_cap = ncap;
    }
    memcpy(rf->vb_data + aligned, src, bytes);
    *out_off = aligned;
    rf->vb_used = aligned + bytes;
    return 1;
}

static int rec_push_ib(RecFrame *rf, const uint32_t *src, size_t count, size_t *out_off)
{
    if (!count) {
        *out_off = rf->ib_used;
        return 1;
    }
    if (rf->ib_used + count > rf->ib_cap) {
        size_t ncap = rf->ib_cap ? rf->ib_cap * 2 : (256u << 10);
        uint32_t *p;
        while (ncap < rf->ib_used + count)
            ncap *= 2;
        p = (uint32_t *)realloc(rf->ib_data, ncap * sizeof *p);
        if (!p) return 0;
        rf->ib_data = p;
        rf->ib_cap = ncap;
    }
    memcpy(rf->ib_data + rf->ib_used, src, count * sizeof *src);
    *out_off = rf->ib_used;
    rf->ib_used += count;
    return 1;
}

static int rec_push_ffp(RecFrame *rf, const FfpConsts *fc, size_t *out_idx)
{
    if (rf->ffp_used + 1 > rf->ffp_cap) {
        size_t ncap = rf->ffp_cap ? rf->ffp_cap * 2 : 1024u;
        FfpConsts *p = (FfpConsts *)realloc(rf->ffp_data, ncap * sizeof *p);
        if (!p) return 0;
        rf->ffp_data = p;
        rf->ffp_cap = ncap;
    }
    *out_idx = rf->ffp_used;
    rf->ffp_data[rf->ffp_used++] = *fc;
    return 1;
}

static int rec_push_prog(RecFrame *rf, const ProgConsts *pc, size_t *out_idx)
{
    if (rf->prog_used + 1 > rf->prog_cap) {
        size_t ncap = rf->prog_cap ? rf->prog_cap * 2 : 256u;
        ProgConsts *p = (ProgConsts *)realloc(rf->prog_data, ncap * sizeof *p);
        if (!p) return 0;
        rf->prog_data = p;
        rf->prog_cap = ncap;
    }
    *out_idx = rf->prog_used;
    rf->prog_data[rf->prog_used++] = *pc;
    return 1;
}

static int rec_push_cmd(RecFrame *rf, RecCmd *cmd)
{
    size_t s;
    if (rf->cmd_count + 1 > rf->cmd_cap) {
        size_t ncap = rf->cmd_cap ? rf->cmd_cap * 2 : 2048u;
        RecCmd *p = (RecCmd *)realloc(rf->cmds, ncap * sizeof *p);
        if (!p) return 0;
        rf->cmds = p;
        rf->cmd_cap = ncap;
    }
    for (s = 0; s < 4; s++) {
        if (cmd->srv2[s]) ID3D11ShaderResourceView_AddRef(cmd->srv2[s]);
        if (cmd->srvc[s]) ID3D11ShaderResourceView_AddRef(cmd->srvc[s]);
    }
    rf->cmds[rf->cmd_count++] = *cmd;
    return 1;
}

/* A texture as it is now, for a draw that is replayed after the game has gone
 * on: one that is a surface the game renders to (tex_from_surface) is copied,
 * once for each time it was drawn. Other textures are never rewritten while
 * recorded draws may use them (tex_get). */
static ID3D11ShaderResourceView *rec_stable_srv(ID3D11ShaderResourceView *srv)
{
    D3D11_TEXTURE2D_DESC td;
    uint32_t i, k;

    for (i = 0; srv && i < MAX_RT; i++) {
        Rt *r = &s_rt[i];
        RtKeep *q, *spare = NULL;
        ID3D11Texture2D *from;

        if (!r->tex || (srv != r->srv && srv != r->snap_srv))
            continue;
        from = srv == r->srv ? r->tex : r->snap;
        for (k = 0; k < RT_KEEPS; k++) {
            q = &r->keep[k];
            if (q->srv && q->of == from && q->draws == r->draws)
                return q->srv;
        }
        for (k = 0; k < RT_KEEPS && !spare; k++) {
            q = &r->keep[k];
            if (q->srv) {               /* no recorded draw holds it? */
                ID3D11ShaderResourceView_AddRef(q->srv);
                if (ID3D11ShaderResourceView_Release(q->srv) > 1)
                    continue;
            }
            spare = q;
        }
        if (!spare)
            return srv;
        if (!spare->srv) {
            ID3D11Texture2D_GetDesc(from, &td);
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &spare->tex)))
                return srv;
            if (FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)spare->tex,
                                                             NULL, &spare->srv))) {
                ID3D11Texture2D_Release(spare->tex);
                spare->tex = NULL;
                return srv;
            }
        }
        ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)spare->tex, (ID3D11Resource *)from);
        spare->of = from;
        spare->draws = r->draws;
        return spare->srv;
    }
    return srv;
}

static void rec_copy_snap(RecCmd *cmd, const RecDrawSnap *snap)
{
    int st;

    cmd->f = snap->f;
    cmd->k = snap->k;
    for (st = 0; st < 4; st++) {
        cmd->srv2[st] = rec_stable_srv(snap->srv2[st]);
        cmd->srvc[st] = rec_stable_srv(snap->srvc[st]);
    }
    memcpy(cmd->smp, snap->smp, sizeof cmd->smp);
    cmd->ps = snap->ps;
    cmd->rstate = snap->rstate;
    cmd->scissor = snap->scissor;
    cmd->bs = snap->bs;
    memcpy(cmd->bf, snap->bf, sizeof cmd->bf);
    cmd->dss = snap->dss;
    cmd->sref = snap->sref;
}

static void rec_record_clear(const Nv2aSurface *s, uint32_t flags, const float color[4],
                             float depth, uint8_t stencil)
{
    RecFrame *rf = &s_rec[s_rec_build];
    RecCmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.kind = REC_CLEAR;
    cmd.color_va = s->color_va;
    cmd.pitch = s->pitch;
    cmd.has_zeta = (s_cur_ds != NULL);
    cmd.clear_flags = flags;
    memcpy(cmd.clear_color, color, 16);
    cmd.clear_depth = depth;
    cmd.clear_stencil = stencil;
    if (rec_push_cmd(rf, &cmd) && (flags & 0xF0))
        rf->has_clear = 1;
}

static void rec_record_full(const Nv2aSurface *s, const Nv2aBatch *b, const RecDrawSnap *snap)
{
    RecFrame *rf = &s_rec[s_rec_build];
    RecCmd cmd;
    size_t vbytes = (size_t)b->count * sizeof(Nv2aVertexFull);

    memset(&cmd, 0, sizeof cmd);
    cmd.kind = REC_FULL;
    cmd.color_va = s->color_va;
    cmd.pitch = s->pitch;
    cmd.has_zeta = (s_cur_ds != NULL);
    cmd.vtx_count = b->count;
    cmd.vtx_stride = (UINT)sizeof(Nv2aVertexFull);
    cmd.vb_bytes = vbytes;
    if (!rec_push_vb(rf, b->full, vbytes, &cmd.vb_off))
        return;
    rec_copy_snap(&cmd, snap);
    rec_push_cmd(rf, &cmd);
}

static void rec_record_simple(const Nv2aSurface *s, const Nv2aBatch *b, const Consts *k,
                              ID3D11ShaderResourceView *srv, ID3D11SamplerState *smp,
                              ID3D11PixelShader *ps, ID3D11RasterizerState *rstate,
                              const D3D11_RECT *scissor, ID3D11BlendState *bs, const float bf[4],
                              ID3D11DepthStencilState *dss, uint32_t sref)
{
    RecFrame *rf = &s_rec[s_rec_build];
    RecCmd cmd;
    size_t vbytes = (size_t)b->count * sizeof(Nv2aVertex);

    memset(&cmd, 0, sizeof cmd);
    cmd.kind = REC_SIMPLE;
    cmd.color_va = s->color_va;
    cmd.pitch = s->pitch;
    cmd.has_zeta = (s_cur_ds != NULL);
    cmd.vtx_count = b->count;
    cmd.vtx_stride = (UINT)sizeof(Nv2aVertex);
    cmd.vb_bytes = vbytes;
    if (!rec_push_vb(rf, b->vertices, vbytes, &cmd.vb_off))
        return;
    cmd.k = *k;
    cmd.srv2[0] = rec_stable_srv(srv);
    cmd.smp[0] = smp;
    cmd.ps = ps;
    cmd.rstate = rstate;
    cmd.scissor = *scissor;
    cmd.bs = bs;
    memcpy(cmd.bf, bf, sizeof cmd.bf);
    cmd.dss = dss;
    cmd.sref = sref;
    rec_push_cmd(rf, &cmd);
}

static void rec_record_prog(const Nv2aSurface *s, const Nv2aBatch *b, const ProgConsts *pc,
                            ID3D11VertexShader *vs, ID3D11InputLayout *il, UINT stride,
                            const RecDrawSnap *snap)
{
    RecFrame *rf = &s_rec[s_rec_build];
    const Nv2aProgramBatch *pb = b->program;
    RecCmd cmd;
    size_t vbytes = (size_t)pb->vertex_count * stride;

    memset(&cmd, 0, sizeof cmd);
    cmd.kind = REC_PROG;
    cmd.color_va = s->color_va;
    cmd.pitch = s->pitch;
    cmd.has_zeta = (s_cur_ds != NULL);
    cmd.vtx_count = pb->vertex_count;
    cmd.vtx_stride = stride;
    cmd.vb_bytes = vbytes;
    cmd.ib_count = pb->index_count;
    cmd.prog_vs = vs;
    cmd.prog_il = il;
    cmd.blend = b->state->blend_enable != 0;
    cmd.zwrite = b->state->depth_write != 0;
    cmd.ztest = b->state->depth_test_enable != 0;
    if (!rec_push_vb(rf, pb->inputs, vbytes, &cmd.vb_off))
        return;
    if (!rec_push_ib(rf, pb->indices, pb->index_count, &cmd.ib_off))
        return;
    if (!rec_push_prog(rf, pc, &cmd.prog_idx))
        return;
    rec_copy_snap(&cmd, snap);
    rec_push_cmd(rf, &cmd);
}

static void rec_record_ffp(const Nv2aSurface *s, const Nv2aBatch *b, const FfpConsts *fc,
                           const RecDrawSnap *snap)
{
    RecFrame *rf = &s_rec[s_rec_build];
    const Nv2aFfpBatch *fb = b->ffp;
    const Nv2aRenderState *rs = b->state;
    RecCmd cmd;
    size_t vbytes = (size_t)fb->vertex_count * sizeof(Nv2aFfpVertex);
    uint64_t sh = 14695981039346656037ull;
    uint32_t st;

    memset(&cmd, 0, sizeof cmd);
    cmd.kind = REC_FFP;
    cmd.color_va = s->color_va;
    cmd.pitch = s->pitch;
    cmd.has_zeta = (s_cur_ds != NULL);
    cmd.vtx_count = fb->vertex_count;
    cmd.vtx_stride = (UINT)sizeof(Nv2aFfpVertex);
    cmd.vb_bytes = vbytes;
    cmd.ib_count = fb->index_count;
    cmd.match_idx = -1;

    if (!rec_push_vb(rf, fb->vertices, vbytes, &cmd.vb_off))
        return;
    if (!rec_push_ib(rf, fb->indices, fb->index_count, &cmd.ib_off))
        return;
    if (!rec_push_ffp(rf, fc, &cmd.ffp_idx))
        return;
    rec_copy_snap(&cmd, snap);

    /* Material / texture / topology hash (invariant across skinning & camera movement) */
    sh = fnv1a_u32(sh, fb->vertex_count);
    sh = fnv1a_u32(sh, fb->index_count);
    sh = fnv1a_u32(sh, fb->attr_flags);
    sh = fnv1a_u32(sh, b->stage_valid);
    for (st = 0; st < 4; st++) {
        if (!((b->stage_valid >> st) & 1u))
            continue;
        sh = fnv1a_u32(sh, b->stage[st].offset);
        sh = fnv1a_u32(sh, b->stage[st].width);
        sh = fnv1a_u32(sh, b->stage[st].height);
        sh = fnv1a_u32(sh, b->stage[st].color);
    }
    if (b->combiner) {
        sh = fnv1a_u32(sh, b->combiner->control);
        sh = fnv1a_u32(sh, b->combiner->final0);
        sh = fnv1a_u32(sh, b->combiner->final1);
        sh = fnv1a_u32(sh, b->combiner->stage_program);
    }
    sh = fnv1a_u32(sh, rs->blend_enable | (rs->depth_test_enable << 1)
                       | (rs->depth_write << 2) | (rs->cull_enable << 3));
    sh = fnv1a_u32(sh, rs->cull_face);
    sh = fnv1a_u32(sh, (uint32_t)(uintptr_t)snap->ps);
    cmd.view[0] = snap->scissor.left;
    cmd.view[1] = snap->scissor.top;
    cmd.view[2] = snap->scissor.right;
    cmd.view[3] = snap->scissor.bottom;
    for (st = 0; st < 4; st++)
        sh = fnv1a_u32(sh, (uint32_t)cmd.view[st]);
    cmd.mat_key = sh;
    cmd.blend = rs->blend_enable != 0;
    cmd.zwrite = rs->depth_write != 0;
    cmd.ztest = rs->depth_test_enable != 0;
    rec_push_cmd(rf, &cmd);
}

/* ---- Matching (window thread) --------------------------------------------
 *
 * Everything from here to the replay runs on the thread that shows frames, on
 * recorded frames it has pinned: the game's thread only copies its draws. */

/* Keys, centroids and transforms of a frame's fixed-function draws. */
static uint64_t hash_words(uint64_t h, const void *data, size_t bytes)
{
    const uint8_t *p = (const uint8_t *)data;
    uint64_t v;
    for (; bytes >= 8; bytes -= 8, p += 8) {
        memcpy(&v, p, 8);
        h = (h ^ v) * 0x9FB21C651E98DF25ull;
        h ^= h >> 32;
    }
    return fnv1a_bytes(h, p, bytes);
}

static void rec_analyze_ffp(const RecFrame *rf, RecCmd *cmd)
{
    const FfpConsts *fc = &rf->ffp_data[cmd->ffp_idx];
    const Nv2aFfpVertex *v = (const Nv2aFfpVertex *)(rf->vb_data + cmd->vb_off);
    float mv_inv[4][4];
    uint32_t i;

    cmd->topo_key = hash_words(cmd->mat_key, rf->ib_data + cmd->ib_off,
                               (size_t)cmd->ib_count * sizeof(uint32_t));
    cmd->exact_key = hash_words(cmd->topo_key, v, cmd->vb_bytes);

    if (cmd->vtx_count > 0) {
        uint32_t step = cmd->vtx_count > 16u ? cmd->vtx_count / 16u : 1u, cnt = 0;
        float c[3] = { 0.0f, 0.0f, 0.0f };
        for (i = 0; i < cmd->vtx_count; i += step, cnt++) {
            c[0] += v[i].pos[0];
            c[1] += v[i].pos[1];
            c[2] += v[i].pos[2];
        }
        for (i = 0; i < 3; i++)
            cmd->centroid_local[i] = c[i] / (float)cnt;
    }

    memcpy(cmd->mv_eff, fc->mv, sizeof cmd->mv_eff);
    cmd->mv_is_identity = mat4_is_identity(fc->mv);
    cmd->lighting_on = (fc->flags[0] & 1u) != 0u;
    cmd->mv_ok = mv_decompose(fc->mv, cmd->mv_T, cmd->mv_q, cmd->mv_S);
    if (mat4_invert(fc->mv, mv_inv)) {
        float mv_inv_t[4][4], err_raw = 0.0f, err_tr = 0.0f;
        int r, c;
        mat4_mul(fc->composite, mv_inv, cmd->proj_vp);
        cmd->proj_ok = 1;
        cmd->is_3d = (fabsf(cmd->proj_vp[3][0]) + fabsf(cmd->proj_vp[3][1])
                      + fabsf(cmd->proj_vp[3][2])) > 1e-4f;
        mat4_transpose(mv_inv, mv_inv_t);
        for (r = 0; r < 3; r++) {
            for (c = 0; c < 3; c++) {
                err_raw += fabsf(fc->inv_mv[r][c] - mv_inv[r][c]);
                err_tr  += fabsf(fc->inv_mv[r][c] - mv_inv_t[r][c]);
            }
        }
        cmd->inv_mv_transposed = (err_tr <= err_raw) ? 1 : 0;
    } else {
        cmd->proj_ok = 0;
        cmd->is_3d = (fabsf(fc->composite[3][0]) + fabsf(fc->composite[3][1])
                      + fabsf(fc->composite[3][2])) > 1e-4f;
    }
    mat4_transform_pt(cmd->mv_eff, cmd->centroid_local, cmd->centroid_eye);
}

/* World particles.
 *
 * PSO projects these itself and draws each as a quad of screen-space
 * (D3DFVF_XYZRHW) vertices with rhw 1, through a vertex program. z is the real
 * projected depth, for the depth test, so with the frame's projection each
 * vertex goes back to where it was in front of the camera. The HUD is drawn the
 * same way but at fixed depths well under PARTICLE_MIN_Z, which in the world is
 * only a few units from the camera. */
#define PARTICLE_STRIDE  160u       /* ten float4 attributes: position, -, diffuse, ... */
#define PARTICLE_COLOR   2
#define PARTICLE_TC0     6
#define PARTICLE_MIN_Z   0.93f
#define PARTICLE_MAX     512

static const float *particle_vtx(const RecFrame *rf, const RecCmd *c, uint32_t v)
{
    return (const float *)(rf->vb_data + c->vb_off + (size_t)v * c->vtx_stride);
}

/* Eye-space point of a screen-space vertex, and back. The projection takes eye
 * space to surface pixels; depth comes out in z-buffer units (k.vp[2] is one
 * over the largest). */
static int particle_unproject(const float P[4][4], float zs, const float *v, float out[3])
{
    float a = P[2][2] * zs, b = P[2][3] * zs, c = P[3][2];
    float d = v[2] * c - a, w;

    if (fabsf(d) < 1e-9f)
        return 0;
    out[2] = b / d;
    w = c * out[2];
    if (!(w > 0.01f) || !isfinite(w))
        return 0;
    out[0] = (v[0] * w - P[0][2] * out[2] - P[0][3]) / P[0][0];
    out[1] = (v[1] * w - P[1][2] * out[2] - P[1][3]) / P[1][1];
    return 1;
}

static int particle_project(const float P[4][4], float zs, const float e[3], float out[3])
{
    float w = P[3][2] * e[2];
    if (!(w > 0.01f))
        return 0;
    out[0] = (P[0][0] * e[0] + P[0][2] * e[2] + P[0][3]) / w;
    out[1] = (P[1][1] * e[1] + P[1][2] * e[2] + P[1][3]) / w;
    out[2] = (P[2][2] * e[2] + P[2][3]) * zs / w;
    return out[2] <= 1.0f;
}

static void rec_analyze_particle(const RecFrame *rf, RecCmd *c)
{
    float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f }, e[3];
    uint32_t i, j;

    if (!rf->has_proj_vp || !c->blend || !c->ztest || c->zwrite
            || c->vtx_stride != PARTICLE_STRIDE || c->vtx_count < 3 || c->vtx_count > 64)
        return;
    for (i = 0; i < c->vtx_count; i++) {
        const float *v = particle_vtx(rf, c, i);
        if (v[3] != 1.0f || v[2] < PARTICLE_MIN_Z || v[2] >= 1.0f
                || !particle_unproject(rf->proj_vp, c->k.vp[2], v, e))
            return;
        for (j = 0; j < 3; j++) {
            if (e[j] < lo[j]) lo[j] = e[j];
            if (e[j] > hi[j]) hi[j] = e[j];
        }
    }
    for (j = 0; j < 3; j++)
        c->centroid_eye[j] = 0.5f * (lo[j] + hi[j]);
    c->size = 0.5f * sqrtf((hi[0]-lo[0])*(hi[0]-lo[0]) + (hi[1]-lo[1])*(hi[1]-lo[1])
                           + (hi[2]-lo[2])*(hi[2]-lo[2]));
    c->particle = 1;
}

/* Marks the 3D draws that have a view of their own: a smaller part of the
 * picture than the world's, seen by another camera. The minimap is one, 2000
 * units from its camera: moved with the world's, it swung about its window. */
static void rec_mark_views(RecFrame *rf)
{
    const RecCmd *world = NULL;
    long long area, best = 0;
    size_t i;

    for (i = 0; i < rf->cmd_count; i++) {
        const RecCmd *c = &rf->cmds[i];
        if (c->kind != REC_FFP || !c->is_3d || c->color_va != rf->fb_va)
            continue;
        area = (long long)(c->view[2] - c->view[0]) * (c->view[3] - c->view[1]);
        if (area > best) {
            best = area;
            world = c;
        }
    }
    for (i = 0; world && i < rf->cmd_count; i++) {
        RecCmd *c = &rf->cmds[i];
        if (c->kind == REC_FFP)
            c->own_view = memcmp(c->view, world->view, sizeof c->view) != 0;
    }
}

static void rec_finalize_frame(RecFrame *rf)
{
    size_t i;
    int found = 0;

    rec_mark_views(rf);

    rf->has_proj_vp = 0;
    rf->stat_stale_mv = 0;
    for (i = 0; i < rf->cmd_count; i++) {
        const RecCmd *c = &rf->cmds[i];
        if (c->kind != REC_FFP || c->color_va != rf->fb_va || c->pitch != rf->pitch || c->own_view)
            continue;
        if (c->proj_ok && is_clean_proj_vp(c->proj_vp)) {
            if (!found || c->lighting_on) {
                memcpy(rf->proj_vp, c->proj_vp, sizeof rf->proj_vp);
                found = 1;
                if (c->lighting_on)
                    break;
            }
        }
    }
    if (found) {
        rf->has_proj_vp = 1;
        memcpy(s_last_proj_vp, rf->proj_vp, sizeof s_last_proj_vp);
        s_last_proj_w = rf->w;
        s_last_proj_h = rf->h;
        s_last_proj_ok = 1;
    } else if (s_last_proj_ok && s_last_proj_w == rf->w && s_last_proj_h == rf->h) {
        memcpy(rf->proj_vp, s_last_proj_vp, sizeof rf->proj_vp);
        rf->has_proj_vp = 1;
    }

    if (!rf->has_proj_vp || !mat4_invert(rf->proj_vp, rf->proj_vp_inv))
        return;

    for (i = 0; i < rf->cmd_count; i++) {
        RecCmd *c = &rf->cmds[i];
        const FfpConsts *fc;
        float MV_true[4][4], T[3], q[4], S[3];
        if (c->kind != REC_FFP || c->color_va != rf->fb_va || c->pitch != rf->pitch || c->own_view)
            continue;
        if (c->proj_ok && is_clean_proj_vp(c->proj_vp))
            continue;
        fc = &rf->ffp_data[c->ffp_idx];
        if ((fabsf(fc->composite[3][0]) + fabsf(fc->composite[3][1])
                + fabsf(fc->composite[3][2])) <= 1e-4f)
            continue;
        mat4_mul(rf->proj_vp_inv, fc->composite, MV_true);
        if (!mv_decompose(MV_true, T, q, S))
            continue;
        memcpy(c->mv_eff, MV_true, sizeof c->mv_eff);
        memcpy(c->mv_T, T, sizeof T);
        memcpy(c->mv_q, q, sizeof q);
        memcpy(c->mv_S, S, sizeof S);
        c->mv_ok = 1;
        memcpy(c->proj_vp, rf->proj_vp, sizeof c->proj_vp);
        c->proj_ok = 1;
        c->mv_from_composite = 1;
        c->mv_is_identity = mat4_is_identity(MV_true);
        mat4_transform_pt(MV_true, c->centroid_local, c->centroid_eye);
        if (!c->is_3d) {
            c->is_3d = 1;
            rf->ffp_3d_count++;
        }
        rf->stat_stale_mv++;
    }
}

static int rec_pair_cut_guard(const RecFrame *curr, const RecCmd *p, const RecCmd *c)
{
    int i, j;
    if (p->mv_ok && c->mv_ok) {
        float cT[3], cq[4], cS[3];
        const float *cq_use = c->mv_q, *cS_use = c->mv_S;
        float M1_in_0[4][4];
        if (curr->cam_ok && !c->own_view && !p->mv_is_identity && !c->mv_is_identity) {
            mat4_mul(curr->cam_dv_inv, c->mv_eff, M1_in_0);
            if (mv_decompose(M1_in_0, cT, cq, cS)) {
                cq_use = cq;
                cS_use = cS;
            }
        }
        {
            float dotq = fabsf(p->mv_q[0]*cq_use[0] + p->mv_q[1]*cq_use[1]
                               + p->mv_q[2]*cq_use[2] + p->mv_q[3]*cq_use[3]);
            if (dotq < 0.793f) /* > ~75 deg local rotation between adjacent 30fps frames */
                return 1;
        }
        if ((p->mv_S[0] < 0.0f) != (cS_use[0] < 0.0f))
            return 1;
        for (i = 0; i < 3; i++) {
            float sa = fabsf(p->mv_S[i]), sb = fabsf(cS_use[i]);
            if (sa > 1e-5f && sb > 1e-5f && (sa > sb * 3.0f || sb > sa * 3.0f))
                return 1;
        }
    }
    if (p->proj_ok && c->proj_ok) {
        float diff = 0.0f, mag = 1.0f;
        for (i = 0; i < 4; i++) {
            for (j = 0; j < 4; j++) {
                float d = fabsf(c->proj_vp[i][j] - p->proj_vp[i][j]);
                float a = fabsf(c->proj_vp[i][j]);
                if (i == 0 && j == 3) continue; /* ignore small stereo/viewport jitter */
                if (i == 1 && j == 3) continue;
                diff += d;
                mag += a;
            }
        }
        if (diff > mag * 0.25f)
            return 1;
    }
    return 0;
}

static void rec_estimate_camera_delta(const RecFrame *prev, RecFrame *curr)
{
    size_t cands[64], nc = 0, i, k, m;
    uint32_t best_inliers = 0, best_vtx = 0;
    float best_dv[4][4], inv_best[4][4], dS[3];

    curr->cam_ok = 0;
    curr->cam_inliers = 0;

    for (i = 0; i < curr->cmd_count && nc < 64u; i++) {
        const RecCmd *c = &curr->cmds[i];
        const RecCmd *p;
        if (c->match_idx < 0 || c->kind != REC_FFP || !c->is_3d || !c->mv_ok || c->mv_is_identity || c->own_view)
            continue;
        p = &prev->cmds[c->match_idx];
        if (!p->mv_ok || p->mv_is_identity)
            continue;
        cands[nc++] = i;
    }
    if (!nc)
        return;

    for (k = 0; k < nc; k++) {
        const RecCmd *ck = &curr->cmds[cands[k]];
        const RecCmd *pk = &prev->cmds[ck->match_idx];
        float pk_inv[4][4], dv[4][4], T[3], q[4], S[3];
        uint32_t inliers = 0, vtx_sum = 0;

        if (!mat4_invert(pk->mv_eff, pk_inv))
            continue;
        mat4_mul(ck->mv_eff, pk_inv, dv);
        if (!mv_decompose(dv, T, q, S))
            continue;
        if (S[0] < 0.97f || S[0] > 1.03f || S[1] < 0.97f || S[1] > 1.03f
                || S[2] < 0.97f || S[2] > 1.03f)
            continue;

        for (m = 0; m < nc; m++) {
            const RecCmd *cm = &curr->cmds[cands[m]];
            const RecCmd *pm = &prev->cmds[cm->match_idx];
            float pred[4][4], tol_t;
            int r, col, ok = 1;

            mat4_mul(dv, pm->mv_eff, pred);
            for (r = 0; r < 3 && ok; r++) {
                for (col = 0; col < 3; col++) {
                    if (fabsf(pred[r][col] - cm->mv_eff[r][col]) >= 0.02f) {
                        ok = 0;
                        break;
                    }
                }
            }
            if (!ok) continue;
            tol_t = 0.1f + 0.01f * (fabsf(cm->mv_T[0]) + fabsf(cm->mv_T[1]) + fabsf(cm->mv_T[2]));
            for (r = 0; r < 3; r++) {
                if (fabsf(pred[r][3] - cm->mv_T[r]) >= tol_t) {
                    ok = 0;
                    break;
                }
            }
            if (ok) {
                inliers++;
                vtx_sum += cm->vtx_count;
            }
        }
        if (inliers > best_inliers || (inliers == best_inliers && vtx_sum > best_vtx)) {
            best_inliers = inliers;
            best_vtx = vtx_sum;
            memcpy(best_dv, dv, sizeof best_dv);
        }
    }

    if (!(best_inliers >= 2u || (best_inliers == 1u && nc == 1u && best_vtx >= 16u)))
        return;
    if (!mat4_invert(best_dv, inv_best))
        return;
    if (!mv_decompose(inv_best, curr->cam_T, curr->cam_q, dS))
        return;
    if (dS[0] < 0.97f || dS[0] > 1.03f || dS[1] < 0.97f || dS[1] > 1.03f
            || dS[2] < 0.97f || dS[2] > 1.03f)
        return;

    memcpy(curr->cam_dv, best_dv, sizeof curr->cam_dv);
    memcpy(curr->cam_dv_inv, inv_best, sizeof curr->cam_dv_inv);
    curr->cam_ok = 1;
    curr->cam_inliers = best_inliers;
}

static void rec_match_rebuild_hash(const RecFrame *prev, size_t ht_cap, int pass)
{
    size_t np = prev->cmd_count, mask = ht_cap - 1u, i;
    memset(s_match_head, -1, ht_cap * sizeof *s_match_head);
    for (i = 0; i < np; i++) {
        const RecCmd *p = &prev->cmds[i];
        uint64_t key;
        size_t bkt;
        s_match_next[i] = -1;
        if (s_match_used[i] || p->kind != REC_FFP || !p->is_3d || p->color_va != prev->fb_va)
            continue;
        key = (pass == 0) ? p->exact_key : p->topo_key;
        bkt = (size_t)(key ^ (key >> 32)) & mask;
        s_match_next[i] = s_match_head[bkt];
        s_match_head[bkt] = (int)i;
    }
}

/* RECOMP_INTERP_DUMP=<file>: while the file exists, every recorded frame's
 * draws and how they were matched go to <file>.txt and, if the file isn't
 * empty, each in-between frame to <file>_<frame>_<t>.bmp. */
static const char *interp_dump(void)
{
    static const char *path = (const char *)-1;
    if (path == (const char *)-1)
        path = getenv("RECOMP_INTERP_DUMP");
    return path && *path && GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES ? path : NULL;
}

static void interp_dump_draws(const RecFrame *rf)
{
    const char *path = interp_dump();
    char name[512];
    size_t i;
    uint32_t j;
    FILE *f;

    if (!path)
        return;
    snprintf(name, sizeof name, "%s.txt", path);
    f = fopen(name, "a");
    if (!f)
        return;
    fprintf(f, "FRAME %u ms %.2f cam %d inl %u T %.3f %.3f %.3f q %.5f cut %d\n", s_frame, qpc_ms(),
            rf->cam_ok, rf->cam_inliers, rf->cam_T[0], rf->cam_T[1], rf->cam_T[2], rf->cam_q[0],
            rf->scene_cut);
    for (i = 0; i < rf->cmd_count; i++) {
        const RecCmd *c = &rf->cmds[i];
        fprintf(f, "%d k%d fb%d v%u i%u bl%d zw%d zt%d srv %p", (int)i, c->kind, c->color_va == rf->fb_va,
                c->vtx_count, c->ib_count, c->blend, c->zwrite, c->ztest,
                (void *)(c->srv2[0] ? c->srv2[0] : c->srvc[0]));
        if (c->kind == REC_FFP) {
            fprintf(f, " 3d%d m%d vl%d ok%d id%d st%d topo %08x ex %08x eye %.2f %.2f %.2f T %.2f %.2f %.2f S %.3f %.3f %.3f",
                    c->is_3d, c->match_idx, c->match_vlerp, c->mv_ok, c->mv_is_identity,
                    c->mv_from_composite, (uint32_t)c->topo_key, (uint32_t)c->exact_key,
                    c->centroid_eye[0], c->centroid_eye[1], c->centroid_eye[2],
                    c->mv_T[0], c->mv_T[1], c->mv_T[2], c->mv_S[0], c->mv_S[1], c->mv_S[2]);
            fprintf(f, " q %.4f %.4f %.4f %.4f", c->mv_q[0], c->mv_q[1], c->mv_q[2], c->mv_q[3]);
            fprintf(f, " view %d %d %d %d own%d eye%d", c->view[0], c->view[1], c->view[2], c->view[3],
                    c->own_view, c->match_eye);
            if (c->blend || c->vtx_count <= 8) {
                const Nv2aFfpVertex *v = (const Nv2aFfpVertex *)(rf->vb_data + c->vb_off);
                for (j = 0; j < c->vtx_count && j < 4; j++)
                    fprintf(f, " | %.2f %.2f %.2f uv %.3f %.3f a %.2f", v[j].pos[0], v[j].pos[1],
                            v[j].pos[2], v[j].tc[0][0], v[j].tc[0][1], v[j].col[3]);
            }
        }
        if (c->kind == REC_PROG) {
            const float *v = (const float *)(rf->vb_data + c->vb_off);
            uint32_t n = c->vtx_stride / 16u, a;
            fprintf(f, " vs %p bs %p ps %p pt%d pm%d eye %.2f %.2f %.2f", (void *)c->prog_vs, (void *)c->bs,
                    (void *)c->ps, c->particle, c->match_idx, c->centroid_eye[0], c->centroid_eye[1],
                    c->centroid_eye[2]);
            for (j = 0; j < c->vtx_count && j < 4; j++) {
                fprintf(f, " |");
                for (a = 0; a < n; a++)
                    fprintf(f, " [%.3f %.3f %.5f %.5f]", v[(j * n + a) * 4], v[(j * n + a) * 4 + 1],
                            v[(j * n + a) * 4 + 2], v[(j * n + a) * 4 + 3]);
            }
        }
        fputc('\n', f);
    }
    fclose(f);
}

static void interp_dump_image(ID3D11Texture2D *tex, float t)
{
    const char *path = interp_dump();
    ID3D11Texture2D *st = NULL;
    D3D11_TEXTURE2D_DESC td;
    D3D11_MAPPED_SUBRESOURCE m;
    char name[512];
    WIN32_FILE_ATTRIBUTE_DATA fa;

    if (!path || !GetFileAttributesExA(path, GetFileExInfoStandard, &fa) || !fa.nFileSizeLow)
        return;
    ID3D11Texture2D_GetDesc(tex, &td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.MiscFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &st)))
        return;
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)st, (ID3D11Resource *)tex);
    if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m))) {
        snprintf(name, sizeof name, "%s_%06u_%03d.bmp", path, s_frame, (int)(t * 100.0f));
        cmp_write_bmp(name, td.Width, td.Height, (const uint8_t *)m.pData, m.RowPitch, 4, NULL, 0);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)st, 0);
    }
    ID3D11Texture2D_Release(st);
}

/* Where a draw of the previous frame should be now: carried by the camera and
 * by its own motion between the two frames before. */
static void rec_predict(const RecFrame *curr, const RecCmd *p, int use_vel, float out[3])
{
    float q[3];
    int i;
    for (i = 0; i < 3; i++)
        q[i] = p->centroid_eye[i] + (use_vel && p->has_vel ? p->vel[i] : 0.0f);
    if (curr->cam_ok && !p->own_view)
        mat4_transform_pt(curr->cam_dv, q, out);
    else
        memcpy(out, q, sizeof q);
}

static float dist3(const float a[3], const float b[3])
{
    float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return sqrtf(x*x + y*y + z*z);
}

static void rec_set_match(const RecFrame *prev, RecFrame *curr, RecCmd *c, int pi, int vlerp)
{
    const RecCmd *p = &prev->cmds[pi];
    float was[3];
    int i;

    s_match_used[pi] = 1;
    c->match_idx = pi;
    c->match_vlerp = vlerp;
    rec_predict(curr, p, 0, was);
    for (i = 0; i < 3; i++)
        c->vel[i] = c->centroid_eye[i] - was[i];
    c->has_vel = 1;
}

/* Standing still in the world: where the camera's move alone puts it. */
static int rec_is_still(const RecFrame *curr, const RecCmd *p, const RecCmd *c)
{
    float pred[4][4], tol;
    int r, k;

    if (!p->mv_ok || !c->mv_ok)
        return 0;
    if (curr->cam_ok && !p->own_view)
        mat4_mul(curr->cam_dv, p->mv_eff, pred);
    else
        memcpy(pred, p->mv_eff, sizeof pred);
    tol = 0.05f + 0.001f * (fabsf(c->mv_T[0]) + fabsf(c->mv_T[1]) + fabsf(c->mv_T[2]));
    for (r = 0; r < 3; r++) {
        if (fabsf(pred[r][3] - c->mv_T[r]) > tol)
            return 0;
        for (k = 0; k < 3; k++)
            if (fabsf(pred[r][k] - c->mv_eff[r][k]) > 0.01f * fabsf(c->mv_S[k]) + 1e-4f)
                return 0;
    }
    return 1;
}

typedef struct { float cost; int c, p; } RecPair;
static RecPair *s_pairs;
static size_t   s_pair_cap;

static int rec_pair_cmp(const void *a, const void *b)
{
    float x = ((const RecPair *)a)->cost, y = ((const RecPair *)b)->cost;
    return x < y ? -1 : x > y;
}

static size_t rec_bucket(uint64_t key, size_t mask)
{
    return (size_t)(key ^ (key >> 32)) & mask;
}

/* Match identical draws (by exact geometry, then by topology).
 *
 * Forests and corridors are the same few models many times over, and when the
 * camera turns some come into view that the last frame didn't draw. Taking the
 * nearest free one for each draw in turn let such a newcomer take its
 * neighbour's, which then took the next one's: they slid from one place to
 * another for a frame. So what stands still is settled first, and what is left
 * is matched cheapest pair first and only within reach; anything else is new,
 * and only moves with the camera. */
static void rec_match_still(const RecFrame *prev, RecFrame *curr, size_t ht_cap)
{
    size_t i, nc = curr->cmd_count;

    rec_match_rebuild_hash(prev, ht_cap, 0);
    for (i = 0; i < nc; i++) {
        RecCmd *c = &curr->cmds[i];
        int pi, best = -1;
        long long best_d = 0;
        if (c->kind != REC_FFP || !c->is_3d || c->color_va != curr->fb_va || c->match_idx >= 0)
            continue;
        for (pi = s_match_head[rec_bucket(c->exact_key, ht_cap - 1u)]; pi >= 0; pi = s_match_next[pi]) {
            const RecCmd *p = &prev->cmds[pi];
            long long d = llabs((long long)pi - (long long)i);
            if (s_match_used[pi] || p->exact_key != c->exact_key || !p->proj_ok || !c->proj_ok
                    || (best >= 0 && d >= best_d) || !rec_is_still(curr, p, c))
                continue;
            best = pi;
            best_d = d;
        }
        if (best >= 0)
            rec_set_match(prev, curr, c, best, 0);
    }
}

/* How far c is from where p was heading; NAN when out of reach. */
static float rec_mover_dist(const RecFrame *curr, const RecCmd *p, const RecCmd *c)
{
    float pred[3], cost, gate;

    rec_predict(curr, p, 1, pred);
    cost = dist3(pred, c->centroid_eye);
    gate = p->has_vel ? 10.0f + 0.75f * sqrtf(p->vel[0]*p->vel[0] + p->vel[1]*p->vel[1]
                                              + p->vel[2]*p->vel[2])
                      : 40.0f;
    return cost <= gate ? cost : NAN;
}

/* A model draws its parts in the same order every frame. Matching a turning
 * character's skinned parts by distance alone swapped look-alikes: her hair is
 * thirty strips under one transform, and a strip often ended nearer its
 * neighbour's last place than its own, so the vertex blend stretched one strip
 * into another and opened holes the face showed through. So each draw first
 * gets the one at the same place in the order, counted from the last draw
 * matched before it, if it has the same shape and is in reach. */
static void rec_match_order(const RecFrame *prev, RecFrame *curr)
{
    size_t i, nc = curr->cmd_count, np = prev->cmd_count;
    long long off = 0;

    for (i = 0; i < nc; i++) {
        RecCmd *c = &curr->cmds[i];
        const RecCmd *p;
        long long pi = (long long)i + off;
        if (c->match_idx >= 0) {
            off = (long long)c->match_idx - (long long)i;
            continue;
        }
        if (c->kind != REC_FFP || !c->is_3d || c->color_va != curr->fb_va || pi < 0 || pi >= (long long)np
                || s_match_used[pi])
            continue;
        p = &prev->cmds[pi];
        if (p->kind != REC_FFP || p->topo_key != c->topo_key || p->vtx_count != c->vtx_count
                || p->ib_count != c->ib_count || isnan(rec_mover_dist(curr, p, c)))
            continue;
        rec_set_match(prev, curr, c, (int)pi, 1);
    }
}

static void rec_match_movers(const RecFrame *prev, RecFrame *curr, size_t ht_cap, int pass)
{
    size_t i, n = 0, nc = curr->cmd_count;

    rec_match_rebuild_hash(prev, ht_cap, pass);
    for (i = 0; i < nc; i++) {
        const RecCmd *c = &curr->cmds[i];
        uint64_t key = pass ? c->topo_key : c->exact_key;
        int pi;
        if (c->kind != REC_FFP || !c->is_3d || c->color_va != curr->fb_va || c->match_idx >= 0)
            continue;
        for (pi = s_match_head[rec_bucket(key, ht_cap - 1u)]; pi >= 0; pi = s_match_next[pi]) {
            const RecCmd *p = &prev->cmds[pi];
            float cost;
            if (s_match_used[pi] || (pass ? p->topo_key : p->exact_key) != key
                    || p->vtx_count != c->vtx_count || p->ib_count != c->ib_count)
                continue;
            cost = rec_mover_dist(curr, p, c);
            if (isnan(cost))
                continue;
            if (p->mv_ok && c->mv_ok && !c->mv_is_identity) {
                /* parts in one place, told apart by how they are turned */
                float M[4][4], T[3], q[4], S[3], dot = 0.0f;
                int k;
                if (curr->cam_ok && !p->own_view)
                    mat4_mul(curr->cam_dv, p->mv_eff, M);
                else
                    memcpy(M, p->mv_eff, sizeof M);
                if (mv_decompose(M, T, q, S)) {
                    for (k = 0; k < 4; k++)
                        dot += q[k] * c->mv_q[k];
                    cost += 20.0f * (1.0f - fabsf(dot));
                }
            }
            cost += 1e-3f * (float)llabs((long long)pi - (long long)i);
            if (n == s_pair_cap) {
                size_t ncap = s_pair_cap ? s_pair_cap * 2 : 4096;
                RecPair *np = (RecPair *)realloc(s_pairs, ncap * sizeof *np);
                if (!np)
                    break;
                s_pairs = np;
                s_pair_cap = ncap;
            }
            s_pairs[n].cost = cost;
            s_pairs[n].c = (int)i;
            s_pairs[n++].p = pi;
        }
    }
    if (n)
        qsort(s_pairs, n, sizeof *s_pairs, rec_pair_cmp);
    for (i = 0; i < n; i++) {
        RecCmd *c = &curr->cmds[s_pairs[i].c];
        const RecCmd *p = &prev->cmds[s_pairs[i].p];
        if (c->match_idx >= 0 || s_match_used[s_pairs[i].p])
            continue;
        rec_set_match(prev, curr, c, s_pairs[i].p,
                      pass == 1 || !p->mv_ok || !c->mv_ok || !p->proj_ok || !c->proj_ok);
    }
}

/* The cell of a flipbook texture a particle shows: -1 for a whole texture. */
static int particle_cell(const RecFrame *rf, const RecCmd *c)
{
    float u0 = 1e30f, u1 = -1e30f, v0 = 1e30f, v1 = -1e30f;
    uint32_t i;
    int cols;
    for (i = 0; i < c->vtx_count; i++) {
        const float *t = particle_vtx(rf, c, i) + PARTICLE_TC0 * 4;
        if (t[0] < u0) u0 = t[0];
        if (t[0] > u1) u1 = t[0];
        if (t[1] < v0) v0 = t[1];
        if (t[1] > v1) v1 = t[1];
    }
    if (u1 - u0 > 0.51f || v1 - v0 > 0.51f || u1 - u0 < 0.02f || v1 - v0 < 0.02f)
        return -1;
    cols = (int)lrintf(1.0f / (u1 - u0));
    return (int)lrintf(v0 / (v1 - v0)) * cols + (int)lrintf(u0 / (u1 - u0));
}

/* Cost of p having become c, 1 at the edge of what is plausible; more: not it. */
static float particle_cost(const RecFrame *curr, const RecCmd *p, const RecCmd *c, int cp, int cc)
{
    float pred[3], size = p->size > c->size ? p->size : c->size, gate, cost, r;

    rec_predict(curr, p, 1, pred);
    gate = 4.0f + 0.75f * size;
    if (p->has_vel)
        gate += 0.5f * sqrtf(p->vel[0]*p->vel[0] + p->vel[1]*p->vel[1] + p->vel[2]*p->vel[2]);
    else
        gate *= 2.0f;
    cost = dist3(pred, c->centroid_eye) / gate;
    if (!(cost <= 1.0f))
        return 10.0f;
    r = (p->size + 0.01f) / (c->size + 0.01f);
    if (r < 1.0f) r = 1.0f / r;
    if (r > 3.0f)
        return 10.0f;
    cost += 0.3f * (r - 1.0f);
    /* The flipbook plays on: the same cell or the next. */
    if (cp >= 0 && cc >= 0 && cc != cp && cc != cp + 1)
        cost += 0.5f;
    return cost;
}

/* Match particles. An emitter draws its particles in a fixed order, dropping
 * the dead and adding the new at an end, so each texture's are lined up as two
 * sequences, keeping the order (the cheapest alignment, by dynamic
 * programming): nearest-first would pair a steady stream with its neighbours
 * and have it crawl, stand still or run backwards. */
static void rec_match_particles(const RecFrame *prev, RecFrame *curr)
{
    static float   s_row[2][PARTICLE_MAX + 1];
    static uint8_t s_step[(PARTICLE_MAX + 1) * (PARTICLE_MAX + 1)];
    static int     pl[PARTICLE_MAX], cl[PARTICLE_MAX], pcell[PARTICLE_MAX], ccell[PARTICLE_MAX];
    const float skip = 0.6f;
    size_t i, k;

    for (i = 0; i < curr->cmd_count; i++)
        curr->cmds[i].grouped = 0;
    for (i = 0; i < curr->cmd_count; i++) {
        const RecCmd *g = &curr->cmds[i];
        int n = 0, m = 0, a, b;

        if (!g->particle || g->grouped || g->color_va != curr->fb_va)
            continue;
#define SAME_EMITTER(x) ((x)->particle && (x)->srv2[0] == g->srv2[0] && (x)->bs == g->bs \
                         && (x)->ps == g->ps && (x)->vtx_count == g->vtx_count)
        for (k = i; k < curr->cmd_count; k++) {
            RecCmd *c = &curr->cmds[k];
            if (k > i ? !SAME_EMITTER(c) || c->grouped || c->color_va != curr->fb_va : 0)
                continue;
            c->grouped = 1;
            if (m < PARTICLE_MAX) {
                ccell[m] = particle_cell(curr, c);
                cl[m++] = (int)k;
            }
        }
        for (k = 0; k < prev->cmd_count; k++) {
            const RecCmd *p = &prev->cmds[k];
            if (n < PARTICLE_MAX && SAME_EMITTER(p) && p->color_va == prev->fb_va) {
                pcell[n] = particle_cell(prev, p);
                pl[n++] = (int)k;
            }
        }
#undef SAME_EMITTER
        if (!n)
            continue;
        for (b = 0; b <= m; b++) {
            s_row[0][b] = skip * (float)b;
            s_step[b] = 2;
        }
        for (a = 1; a <= n; a++) {
            float *was = s_row[(a - 1) & 1], *now = s_row[a & 1];
            uint8_t *st = &s_step[(size_t)a * (PARTICLE_MAX + 1)];
            now[0] = skip * (float)a;
            st[0] = 1;
            for (b = 1; b <= m; b++) {
                float both = was[b - 1] + particle_cost(curr, &prev->cmds[pl[a - 1]],
                                                        &curr->cmds[cl[b - 1]],
                                                        pcell[a - 1], ccell[b - 1]);
                float died = was[b] + skip, born = now[b - 1] + skip;
                if (both <= died && both <= born) { now[b] = both; st[b] = 0; }
                else if (died <= born)            { now[b] = died; st[b] = 1; }
                else                              { now[b] = born; st[b] = 2; }
            }
        }
        for (a = n, b = m; a > 0 || b > 0;) {
            uint8_t s = s_step[(size_t)a * (PARTICLE_MAX + 1) + (size_t)b];
            if (s == 0) {
                a--; b--;
                rec_set_match(prev, curr, &curr->cmds[cl[b]], pl[a], 1);
            } else if (s == 1) {
                a--;
            } else {
                b--;
            }
        }
    }
}

/* Effects that loop. A transporter's rings rise, each to where the next one
 * started, and then all start over: what one sees is each ring going on as the
 * next one, a new one at the bottom and the top one gone. Matched with
 * themselves, they slid back down between the two frames. So a draw thrown back
 * against its own motion is matched with the look-alike that was heading for
 * its place, and is new if there is none and another took its old self. */
static void rec_match_loops(const RecFrame *prev, RecFrame *curr, size_t ht_cap)
{
    size_t i, k, n = 0, nc = curr->cmd_count;

    if (!curr->cam_ok)
        return;
    for (i = 0; i < nc; i++) {
        RecCmd *c = &curr->cmds[i];
        const RecCmd *p;
        float dot = 0.0f, was = 0.0f, now = 0.0f;
        c->loop_from = -1;
        if (c->kind != REC_FFP || !c->blend || !c->is_3d || c->match_idx < 0 || !c->mv_ok || c->own_view)
            continue;
        p = &prev->cmds[c->match_idx];
        if (!p->has_vel || !c->has_vel)
            continue;
        for (k = 0; k < 3; k++) {
            dot += c->vel[k] * p->vel[k];
            was += p->vel[k] * p->vel[k];
            now += c->vel[k] * c->vel[k];
        }
        if (dot >= 0.0f || now < 4.0f * was + 0.01f)
            continue;
        s_match_used[c->match_idx] = 0;
        c->loop_from = c->match_idx;
        c->match_idx = -1;
        n++;
    }
    if (!n)
        return;
    rec_match_rebuild_hash(prev, ht_cap, 1);
    for (i = 0; i < nc; i++) {
        RecCmd *c = &curr->cmds[i];
        float best_d = 0.0f;
        int pi, best = -1;
        if (c->loop_from < 0)
            continue;
        for (pi = s_match_head[rec_bucket(c->topo_key, ht_cap - 1u)]; pi >= 0; pi = s_match_next[pi]) {
            const RecCmd *p = &prev->cmds[pi];
            float pred[3], d;
            if (s_match_used[pi] || pi == c->loop_from || p->topo_key != c->topo_key || !p->has_vel
                    || !p->mv_ok || !p->proj_ok || !c->proj_ok)
                continue;
            rec_predict(curr, p, 1, pred);
            d = dist3(pred, c->centroid_eye);
            if (d > 0.25f + 0.75f * sqrtf(p->vel[0]*p->vel[0] + p->vel[1]*p->vel[1] + p->vel[2]*p->vel[2])
                    || (best >= 0 && d >= best_d))
                continue;
            best = pi;
            best_d = d;
        }
        if (best >= 0)
            rec_set_match(prev, curr, c, best, 0);
    }
    for (i = 0; i < nc; i++) {
        RecCmd *c = &curr->cmds[i];
        if (c->loop_from < 0 || c->match_idx >= 0)
            continue;
        if (s_match_used[c->loop_from]) {
            c->match_vlerp = 0;
            c->has_vel = 0;
        } else {
            s_match_used[c->loop_from] = 1;
            c->match_idx = c->loop_from;
        }
    }
}

#define SHAPE_MAX_VERTS 64

/* Puts c's corners and p's (carried by the camera's move) in eye space, finds
 * for each of c's corners the nearest of p's, and returns how far that is on
 * average. Nearest, not the same index: a shape that looks the same turned 90
 * or 180 degrees comes back with its corners in another order. */
static float rec_shape_near(const RecFrame *prev, const RecFrame *curr, const RecCmd *p, const RecCmd *c,
                            float pe[][3], float ce[][3], uint8_t *nearest)
{
    const Nv2aFfpVertex *vp = (const Nv2aFfpVertex *)(prev->vb_data + p->vb_off);
    const Nv2aFfpVertex *vc = (const Nv2aFfpVertex *)(curr->vb_data + c->vb_off);
    float M[4][4], sum = 0.0f;
    uint32_t i, j;

    mat4_mul(curr->cam_dv, p->mv_eff, M);
    for (i = 0; i < c->vtx_count; i++) {
        mat4_transform_pt(M, vp[i].pos, pe[i]);
        mat4_transform_pt(c->mv_eff, vc[i].pos, ce[i]);
    }
    for (i = 0; i < c->vtx_count; i++) {
        float best = dist3(ce[i], pe[0]), d;
        nearest[i] = 0;
        for (j = 1; j < c->vtx_count; j++) {
            d = dist3(ce[i], pe[j]);
            if (d < best) { best = d; nearest[i] = (uint8_t)j; }
        }
        sum += best;
    }
    return sum / (float)c->vtx_count;
}

/* Effects that spin. A laser fence's beam is a cross of four arms, each its own
 * draw, turned about 72 degrees a frame; the cross looks the same every 90, so
 * what one sees is each arm taking the place of its neighbour, 18 degrees back,
 * a slow spin. Each arm matched with itself turned 72 degrees forward between
 * frames (spinning one way, then seeming to jump back), or was cut and stood
 * still. So an effect that turned far is matched with whichever draw of the
 * same kind was nearest its shape, and each corner is moved straight from the
 * nearest of that draw's (interp_record). */
static void rec_match_shapes(const RecFrame *prev, RecFrame *curr, size_t ht_cap)
{
    size_t i, n = 0, nc = curr->cmd_count;

    if (!curr->cam_ok)
        return;
    for (i = 0; i < nc; i++) {
        RecCmd *c = &curr->cmds[i];
        const RecCmd *p;
        float M[4][4], T[3], q[4], S[3], dot = 0.0f;
        int k;
        if (c->kind != REC_FFP || !c->blend || !c->is_3d || c->match_idx < 0 || !c->mv_ok || c->own_view)
            continue;
        p = &prev->cmds[c->match_idx];
        if (!p->mv_ok)
            continue;
        mat4_mul(curr->cam_dv_inv, c->mv_eff, M);
        if (!mv_decompose(M, T, q, S))
            continue;
        for (k = 0; k < 4; k++)
            dot += q[k] * p->mv_q[k];
        if (fabsf(dot) < 0.924f) {          /* turned more than 45 degrees */
            s_match_used[c->match_idx] = 0;
            c->match_idx = -1;
            c->match_vlerp = 0;
            c->has_vel = 0;
        }
    }
    rec_match_rebuild_hash(prev, ht_cap, 1);
    for (i = 0; i < nc; i++) {
        const RecCmd *c = &curr->cmds[i];
        const Nv2aFfpVertex *v;
        float gate = 0.0f, d;
        uint32_t k;
        int pi;
        if (c->kind != REC_FFP || !c->blend || !c->is_3d || c->match_idx >= 0 || !c->mv_ok
                || c->color_va != curr->fb_va || !c->vtx_count || c->vtx_count > SHAPE_MAX_VERTS || c->own_view)
            continue;
        v = (const Nv2aFfpVertex *)(curr->vb_data + c->vb_off);
        for (k = 0; k < c->vtx_count; k++) {
            d = dist3(v[k].pos, c->centroid_local);
            if (d > gate) gate = d;
        }
        gate = 1.0f + 0.25f * gate;
        for (pi = s_match_head[rec_bucket(c->topo_key, ht_cap - 1u)]; pi >= 0; pi = s_match_next[pi]) {
            const RecCmd *p = &prev->cmds[pi];
            float pe[SHAPE_MAX_VERTS][3], ce[SHAPE_MAX_VERTS][3], cost;
            uint8_t nearest[SHAPE_MAX_VERTS];
            if (s_match_used[pi] || p->topo_key != c->topo_key || p->vtx_count != c->vtx_count || !p->mv_ok)
                continue;
            cost = rec_shape_near(prev, curr, p, c, pe, ce, nearest);
            if (!(cost <= gate))
                continue;
            if (n == s_pair_cap) {
                size_t ncap = s_pair_cap ? s_pair_cap * 2 : 4096;
                RecPair *np = (RecPair *)realloc(s_pairs, ncap * sizeof *np);
                if (!np)
                    break;
                s_pairs = np;
                s_pair_cap = ncap;
            }
            s_pairs[n].cost = cost;
            s_pairs[n].c = (int)i;
            s_pairs[n++].p = pi;
        }
    }
    if (n)
        qsort(s_pairs, n, sizeof *s_pairs, rec_pair_cmp);
    for (i = 0; i < n; i++) {
        RecCmd *c = &curr->cmds[s_pairs[i].c];
        if (c->match_idx >= 0 || s_match_used[s_pairs[i].p])
            continue;
        s_match_used[s_pairs[i].p] = 1;
        c->match_idx = s_pairs[i].p;
        c->match_eye = 1;
    }
}

static void rec_match_frames(const RecFrame *prev, RecFrame *curr)
{
    size_t np = prev->cmd_count, nc = curr->cmd_count;
    size_t ht_cap = 16, i;
    uint32_t cuts = 0, matched = 0, total_3d = 0;

    curr->stat_exact = curr->stat_vlerp = curr->stat_unmatched = curr->stat_2d = curr->stat_cuts = 0;
    curr->stat_part = curr->stat_part_new = 0;
    curr->cam_ok = 0;
    curr->cam_inliers = 0;
    curr->scene_cut = 0;
    for (i = 0; i < nc; i++) {
        curr->cmds[i].match_idx = -1;
        curr->cmds[i].match_vlerp = 0;
        curr->cmds[i].has_vel = 0;
        curr->cmds[i].match_eye = 0;
    }
    if (!np || !nc)
        return;

    while (ht_cap < np * 2u)
        ht_cap *= 2u;
    if (ht_cap > s_match_ht_cap) {
        int *p = (int *)realloc(s_match_head, ht_cap * sizeof *p);
        if (!p) return;
        s_match_head = p;
        s_match_ht_cap = ht_cap;
    }
    if (np > s_match_item_cap) {
        int *nx = (int *)realloc(s_match_next, np * sizeof *nx);
        uint8_t *us = (uint8_t *)realloc(s_match_used, np * sizeof *us);
        if (nx) s_match_next = nx;
        if (us) s_match_used = us;
        if (!nx || !us)
            return;
        s_match_item_cap = np;
    }

    /* The camera's move, from geometry only one draw in each frame has. */
    memset(s_match_used, 0, np);
    rec_match_rebuild_hash(prev, ht_cap, 0);
    for (i = 0; i < nc; i++) {
        RecCmd *c = &curr->cmds[i];
        int pi, found = -1, cnt = 0;
        if (c->kind != REC_FFP || !c->is_3d || c->color_va != curr->fb_va)
            continue;
        for (pi = s_match_head[rec_bucket(c->exact_key, ht_cap - 1u)]; pi >= 0; pi = s_match_next[pi])
            if (prev->cmds[pi].exact_key == c->exact_key) {
                found = pi;
                if (s_match_used[pi] || ++cnt > 1)
                    break;
            }
        if (cnt == 1 && !s_match_used[found]) {
            s_match_used[found] = 1;
            c->match_idx = found;
        }
    }
    rec_estimate_camera_delta(prev, curr);
    if (!curr->cam_ok) {
        /* Too little that is unique: whatever kept its place in the order. */
        for (i = 0; i < nc && i < np; i++) {
            RecCmd *c = &curr->cmds[i];
            const RecCmd *p = &prev->cmds[i];
            c->match_idx = c->kind == REC_FFP && p->kind == REC_FFP && c->is_3d
                           && c->exact_key == p->exact_key ? (int)i : -1;
        }
        rec_estimate_camera_delta(prev, curr);
    }
    for (i = 0; i < nc; i++)
        curr->cmds[i].match_idx = -1;
    if (curr->cam_ok && fabsf(curr->cam_q[0]) < 0.707f) {
        curr->scene_cut = 1;
        return;
    }

    memset(s_match_used, 0, np);
    rec_match_still(prev, curr, ht_cap);
    rec_match_movers(prev, curr, ht_cap, 0);
    rec_match_order(prev, curr);
    rec_match_movers(prev, curr, ht_cap, 1);
    rec_match_particles(prev, curr);

    rec_match_loops(prev, curr, ht_cap);
    rec_match_shapes(prev, curr, ht_cap);

    /* Cut guards and statistics */
    for (i = 0; i < nc; i++) {
        RecCmd *c = &curr->cmds[i];
        if (c->color_va != curr->fb_va)
            continue;
        if (c->particle) {
            if (c->match_idx >= 0) curr->stat_part++;
            else                   curr->stat_part_new++;
            continue;
        }
        if (c->kind != REC_FFP)
            continue;
        if (!c->is_3d) {
            curr->stat_2d++;
            continue;
        }
        total_3d++;
        if (c->match_idx >= 0 && !c->match_eye && rec_pair_cut_guard(curr, &prev->cmds[c->match_idx], c)) {
            c->match_idx = -1;
            c->match_vlerp = 0;
            c->has_vel = 0;
            cuts++;
        }
        if (c->match_idx >= 0) {
            matched++;
            if (c->match_vlerp) curr->stat_vlerp++;
            else                curr->stat_exact++;
        } else {
            curr->stat_unmatched++;
        }
    }
    curr->stat_cuts = cuts;
    if (curr->has_clear != prev->has_clear)
        curr->scene_cut = 1;
    else if (total_3d >= 4u && (cuts > matched || matched * 5u < total_3d * 2u))
        curr->scene_cut = 1;
}

/* What the replay needs of a frame, worked out once. */
static void rec_analyze(RecFrame *rf)
{
    size_t i;
    if (rf->analyzed)
        return;
    rf->analyzed = 1;
    for (i = 0; i < rf->cmd_count; i++) {
        RecCmd *c = &rf->cmds[i];
        if (c->kind == REC_FFP && c->color_va == rf->fb_va) {
            rec_analyze_ffp(rf, c);
            rf->ffp_3d_count += c->is_3d != 0;
        }
    }
    rec_finalize_frame(rf);
    for (i = 0; i < rf->cmd_count; i++)
        if (rf->cmds[i].kind == REC_PROG && rf->cmds[i].color_va == rf->fb_va)
            rec_analyze_particle(rf, &rf->cmds[i]);
}

static void rec_prepare(RecFrame *prev, RecFrame *curr)
{
    rec_analyze(prev);
    rec_analyze(curr);
    if (curr->matched)
        return;
    curr->matched = 1;
    if (prev->ffp_3d_count > 0 && curr->ffp_3d_count > 0)
        rec_match_frames(prev, curr);
    else
        curr->scene_cut = 1;
    interp_dump_draws(curr);
}

static int rec_ensure_interp_surfaces(uint32_t w, uint32_t h)
{
    D3D11_TEXTURE2D_DESC td;
    if (s_interp_rt && s_interp_ds && s_interp_w == w && s_interp_h == h)
        return 1;
    rec_free_interp_surfaces();
    memset(&td, 0, sizeof td);
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_interp_rt))
            || FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)s_interp_rt,
                                                          NULL, &s_interp_rtv))) {
        rec_free_interp_surfaces();
        return 0;
    }
    td.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_interp_ds))
            || FAILED(ID3D11Device_CreateDepthStencilView(s_dev, (ID3D11Resource *)s_interp_ds,
                                                          NULL, &s_interp_dsv))) {
        rec_free_interp_surfaces();
        return 0;
    }
    s_interp_w = w;
    s_interp_h = h;
    return 1;
}

static void interp_write_mv(FfpConsts *out, const float mv_t[4][4], int update_mv, int inv_mv_transposed)
{
    if (!update_mv)
        return;
    memcpy(out->mv, mv_t, sizeof out->mv);
    {
        float inv_m[4][4], inv_mt[4][4];
        if (mat4_invert(mv_t, inv_m)) {
            if (inv_mv_transposed) {
                mat4_transpose(inv_m, inv_mt);
                memcpy(out->inv_mv, inv_mt, sizeof out->inv_mv);
            } else {
                memcpy(out->inv_mv, inv_m, sizeof out->inv_mv);
            }
        }
    }
}

/* Texture coordinates that move less than this in a game frame are a scroll,
 * and are blended. More is another cell of a flipbook (the smallest seen is an
 * eighth of the texture), which blended would slide the picture across. */
#define UV_STEP 0.05f

static void interp_tex_mat(const float a[4][4], const float b[4][4], float t, float out[4][4])
{
    float d[4][4];
    int i, j, turned = 0;

    /* out holds b */
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            d[i][j] = b[i][j] - a[i][j];
    for (i = 0; i < 2; i++)
        for (j = 0; j < 2; j++)
            turned |= fabsf(d[i][j]) > 1e-4f;
    for (i = 0; i < 2 && !turned; i++)      /* a scroll that started over */
        for (j = 2; j < 4; j++)
            d[i][j] -= (float)lrintf(d[i][j]);
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            if (!(fabsf(d[i][j]) < (turned ? 4.0f * UV_STEP : UV_STEP)))
                return;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            out[i][j] = b[i][j] - (1.0f - t) * d[i][j];
}

static void interp_ffp_consts(const RecCmd *p, const RecCmd *c,
                              const FfpConsts *fp, const FfpConsts *fc_in,
                              float t, const float V_rel[4][4], const float cam_dv_inv[4][4],
                              FfpConsts *out)
{
    float it = 1.0f - t;
    uint32_t i, j;

    *out = *fc_in;
    if (V_rel && cam_dv_inv && p->mv_ok && c->mv_ok && p->proj_ok && c->proj_ok
            && !p->mv_is_identity && !c->mv_is_identity) {
        float M1_in_0[4][4], M_t[4][4], mv_t[4][4], P[4][4];
        float max_diff = 0.0f, T1[3], q1[4], S1[3];

        mat4_mul(cam_dv_inv, c->mv_eff, M1_in_0);
        for (i = 0; i < 4; i++) {
            for (j = 0; j < 4; j++) {
                float d = fabsf(M1_in_0[i][j] - p->mv_eff[i][j]);
                if (d > max_diff) max_diff = d;
            }
        }
        if (max_diff < 1e-4f) {
            mat4_mul(V_rel, p->mv_eff, mv_t);
        } else if (mv_decompose(M1_in_0, T1, q1, S1)) {
            float T[3], q[4], S[3];
            for (i = 0; i < 3; i++) {
                T[i] = it * p->mv_T[i] + t * T1[i];
                S[i] = it * p->mv_S[i] + t * S1[i];
            }
            quat_slerp(p->mv_q, q1, t, q);
            mv_compose(T, q, S, M_t);
            mat4_mul(V_rel, M_t, mv_t);
        } else {
            for (i = 0; i < 4; i++)
                for (j = 0; j < 4; j++)
                    M_t[i][j] = it * p->mv_eff[i][j] + t * M1_in_0[i][j];
            mat4_mul(V_rel, M_t, mv_t);
        }
        for (i = 0; i < 4; i++)
            for (j = 0; j < 4; j++)
                P[i][j] = it * p->proj_vp[i][j] + t * c->proj_vp[i][j];
        mat4_mul(P, mv_t, out->composite);
        interp_write_mv(out, mv_t, !c->mv_from_composite, c->inv_mv_transposed);
    } else if (p->mv_ok && c->mv_ok && p->proj_ok && c->proj_ok) {
        float T[3], q[4], S[3], mv_t[4][4], P[4][4];
        for (i = 0; i < 3; i++) {
            T[i] = it * p->mv_T[i] + t * c->mv_T[i];
            S[i] = it * p->mv_S[i] + t * c->mv_S[i];
        }
        quat_slerp(p->mv_q, c->mv_q, t, q);
        mv_compose(T, q, S, mv_t);
        for (i = 0; i < 4; i++)
            for (j = 0; j < 4; j++)
                P[i][j] = it * p->proj_vp[i][j] + t * c->proj_vp[i][j];
        mat4_mul(P, mv_t, out->composite);
        interp_write_mv(out, mv_t, !c->mv_from_composite, c->inv_mv_transposed);
    } else {
        for (i = 0; i < 4; i++) {
            for (j = 0; j < 4; j++) {
                out->composite[i][j] = it * fp->composite[i][j] + t * fc_in->composite[i][j];
                if (!c->mv_from_composite) {
                    out->mv[i][j]     = it * fp->mv[i][j]     + t * fc_in->mv[i][j];
                    out->inv_mv[i][j] = it * fp->inv_mv[i][j] + t * fc_in->inv_mv[i][j];
                }
            }
        }
    }

    for (i = 0; i < 4; i++) {
        out->scene_amb[i] = it * fp->scene_amb[i] + t * fc_in->scene_amb[i];
        out->mat_emiss[i] = it * fp->mat_emiss[i] + t * fc_in->mat_emiss[i];
        out->fog_plane[i] = it * fp->fog_plane[i] + t * fc_in->fog_plane[i];
    }
    if (fp->pf[0] != 0.0f && fc_in->pf[0] != 0.0f) {
        out->pf[2] = it * fp->pf[2] + t * fc_in->pf[2];
        out->pf[3] = it * fp->pf[3] + t * fc_in->pf[3];
    }
    for (i = 0; i < 8; i++) {
        if (((fp->flags[1] >> i) & 1u) == 0u || ((fc_in->flags[1] >> i) & 1u) == 0u)
            continue;
        for (j = 0; j < 4; j++) {
            out->light_amb[i][j] = it * fp->light_amb[i][j] + t * fc_in->light_amb[i][j];
            out->light_dif[i][j] = it * fp->light_dif[i][j] + t * fc_in->light_dif[i][j];
            out->light_pos[i][j] = it * fp->light_pos[i][j] + t * fc_in->light_pos[i][j];
            out->light_att[i][j] = it * fp->light_att[i][j] + t * fc_in->light_att[i][j];
        }
    }
    if ((fp->flags[0] & 0x0F00u) == (fc_in->flags[0] & 0x0F00u) && (fc_in->flags[0] & 0x0F00u)) {
        for (i = 0; i < 16; i += 4)
            interp_tex_mat(&fp->tex_mat[i], &fc_in->tex_mat[i], t, &out->tex_mat[i]);
    }
}

static void interp_ffp_vertices(const Nv2aFfpVertex *vp, const Nv2aFfpVertex *vc,
                                Nv2aFfpVertex *vo, UINT count, float t)
{
    float it = 1.0f - t;
    UINT i, st, j;
    int uv_ok[4];
    for (st = 0; st < 4; st++) {
        uv_ok[st] = 1;
        for (i = 0; i < count && uv_ok[st]; i++)
            uv_ok[st] = fabsf(vc[i].tc[st][0] - vp[i].tc[st][0]) < UV_STEP
                     && fabsf(vc[i].tc[st][1] - vp[i].tc[st][1]) < UV_STEP;
    }
    for (i = 0; i < count; i++) {
        float nx, ny, nz, nlen;
        vo[i].pos[0] = it * vp[i].pos[0] + t * vc[i].pos[0];
        vo[i].pos[1] = it * vp[i].pos[1] + t * vc[i].pos[1];
        vo[i].pos[2] = it * vp[i].pos[2] + t * vc[i].pos[2];
        vo[i].pos[3] = vc[i].pos[3];
        nx = it * vp[i].nrm[0] + t * vc[i].nrm[0];
        ny = it * vp[i].nrm[1] + t * vc[i].nrm[1];
        nz = it * vp[i].nrm[2] + t * vc[i].nrm[2];
        nlen = sqrtf(nx*nx + ny*ny + nz*nz);
        if (nlen > 1e-6f) { nx /= nlen; ny /= nlen; nz /= nlen; }
        vo[i].nrm[0] = nx; vo[i].nrm[1] = ny; vo[i].nrm[2] = nz;
        for (j = 0; j < 4; j++) {
            vo[i].col[j]  = it * vp[i].col[j]  + t * vc[i].col[j];
            vo[i].spec[j] = it * vp[i].spec[j] + t * vc[i].spec[j];
        }
        vo[i].fog_x = it * vp[i].fog_x + t * vc[i].fog_x;
        for (st = 0; st < 4; st++)
            for (j = 0; j < 4; j++)
                vo[i].tc[st][j] = uv_ok[st] ? it * vp[i].tc[st][j] + t * vc[i].tc[st][j]
                                            : vc[i].tc[st][j];
    }
}

static void be_draw_locked(const Nv2aSurface *s, const Nv2aBatch *b)
{
    const Nv2aRenderState *rs = b->state;
    ID3D11ShaderResourceView *srv = NULL;
    ID3D11SamplerState *smp_s = NULL;
    ID3D11PixelShader *ps;
    ID3D11RasterizerState *rstate;
    ID3D11BlendState *bs;
    ID3D11DepthStencilState *dss;
    D3D11_RECT scissor;
    float bf[4];
    uint32_t sref;
    Consts k;
    UINT bytes = b->count * (UINT)(b->full ? sizeof(Nv2aVertexFull) : sizeof(Nv2aVertex));
    UINT stride = sizeof(Nv2aVertex), off = 0;
    double pt0 = prof_on() ? qpc_ms() : 0.0;

    if (b->program) {
        draw_program(s, b);
        if (pt0) s_prof_draw_ms += qpc_ms() - pt0;
        return;
    }
    if (b->ffp) {
        draw_ffp(s, b);
        if (pt0) s_prof_draw_ms += qpc_ms() - pt0;
        return;
    }
    if (!b->count || !device_up() || !bind(s, rs)) {
        if (pt0) s_prof_draw_ms += qpc_ms() - pt0;
        return;
    }

    /* Vertex buffer: grow as needed, rewritten per draw. */
    if (!vb_reserve(bytes)) {
        if (pt0) s_prof_draw_ms += qpc_ms() - pt0;
        return;
    }
    if (s_log_draws)
        log_draw(b->full ? "combiner" : b->texture ? "textured" : "untextured", s, b);
    if (b->full) {
        s_path[2]++;
        draw_full(s, b);
        if (pt0) s_prof_draw_ms += qpc_ms() - pt0;
        return;
    }
    if (!vb_put(b->vertices, bytes, &off)) {
        if (pt0) s_prof_draw_ms += qpc_ms() - pt0;
        return;
    }

    if (b->texture) {
        srv = tex_get(b->texture);
        if (!srv)
            s_path[3]++;
    }
    s_path[srv ? 0 : 1]++;

    k.vp[0] = 2.0f / (float)s_cur_rt->w;
    k.vp[1] = -2.0f / (float)s_cur_rt->h;
    k.vp[2] = 1.0f / zscale(rs);
    k.vp[3] = 0.0f;
    k.tx[0] = srv ? 1.0f / (float)b->texture->width : 0.0f;
    k.tx[1] = srv ? 1.0f / (float)b->texture->height : 0.0f;
    k.tx[2] = (float)(rs->alpha_ref & 0xFF);
    k.tx[3] = rs->alpha_test_enable && rs->alpha_func >= 0x200 && rs->alpha_func <= 0x207
            ? (float)(rs->alpha_func - 0x200) : 7.0f;
    wbuf_fill(&k, rs, b);
    upload_cb_cached(s_cb, &k, sizeof k, &s_cb_last, &s_cb_last_ok);

    ID3D11DeviceContext_IASetInputLayout(s_ctx, s_layout);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_IASetVertexBuffers(s_ctx, 0, 1, &s_vb, &stride, &off);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_vs, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 0, 1, &s_cb);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 0, 1, &s_cb);
    rstate = raster_clip_rect(rs, &scissor);
    set_rs_cached(rstate);
    if (srv) {
        smp_s = sampler(b->texture);
        ps = wbuf_on(rs) ? s_ps_tex_w : s_ps_tex;
        set_ps_cached(ps);
        ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &srv);
        ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 1, &smp_s);
    } else {
        ps = wbuf_on(rs) ? s_ps_col_w : s_ps_col;
        set_ps_cached(ps);
    }
    set_output_state_out(rs, &bs, bf, &dss, &sref);
    ID3D11DeviceContext_Draw(s_ctx, b->count, 0);
    s_cur_rt->dirty = s_cur_rt->drawn = 1;
    s_cur_rt->draws++;
    if (rec_should_record(s))
        rec_record_simple(s, b, &k, srv, smp_s, ps, rstate, &scissor, bs, bf, dss, sref);
    if (pt0) s_prof_draw_ms += qpc_ms() - pt0;
}

static void be_draw(const Nv2aSurface *s, const Nv2aBatch *b)
{
    game_lock();
    be_draw_locked(s, b);
    ReleaseSRWLockExclusive(&s_d3d_lock);
}

/* ---- Shadow comparison (RECOMP_GPUBE_SHADOW) ------------------------------
 *
 * The CPU rasteriser drew the frame into guest memory and this back end drew
 * the same input into its own surfaces. At each flip every surface drawn into
 * is read back and compared with guest memory, RGB only (alpha of an X8
 * surface means nothing). A frame that differs by more than a rounding step
 * is written to logs\compare\ as three BMPs: the CPU's, this back end's and
 * their difference (x4). Every 50 flips a summary, with the draws by path. */

static uint32_t s_cmp_frames, s_cmp_bad, s_cmp_dumps, s_cmp_worst_px;
static uint32_t s_cmp_worst_frame, s_cmp_worst_va;

static void cmp_rgb(uint32_t px, uint32_t bpp, int *r, int *g, int *b)
{
    if (bpp == 4) {
        *r = (px >> 16) & 0xFF; *g = (px >> 8) & 0xFF; *b = px & 0xFF;
    } else {
        *r = (int)d3d8_expand_channel((px >> 11) & 0x1F, 5);
        *g = (int)d3d8_expand_channel((px >> 5) & 0x3F, 6);
        *b = (int)d3d8_expand_channel(px & 0x1F, 5);
    }
}

static uint32_t cmp_px(const uint8_t *row, uint32_t x, uint32_t bpp)
{
    return bpp == 4 ? ((const uint32_t *)row)[x] : ((const uint16_t *)row)[x];
}

/* 24-bit BMP of a w x h image; pixel(x, y) returns 0x00RRGGBB. */
static void cmp_write_bmp(const char *path, uint32_t w, uint32_t h,
                          const uint8_t *base, uint32_t pitch, uint32_t bpp,
                          const uint8_t *base2, uint32_t pitch2)
{
    uint32_t row = w * 3, pad = (4 - (row & 3)) & 3, size = 54 + (row + pad) * h, x, y;
    uint8_t hdr[54], *line;
    FILE *f = fopen(path, "wb");

    if (!f)
        return;
    memset(hdr, 0, sizeof hdr);
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &size, 4);
    hdr[10] = 54; hdr[14] = 40;
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    hdr[26] = 1; hdr[28] = 24;
    fwrite(hdr, 1, 54, f);
    line = (uint8_t *)calloc(1, row + pad);
    for (y = h; y-- > 0;) {                     /* bottom-up */
        const uint8_t *a = base + (size_t)y * pitch;
        const uint8_t *b2 = base2 ? base2 + (size_t)y * pitch2 : NULL;
        for (x = 0; x < w; x++) {
            int r, g, b;
            cmp_rgb(cmp_px(a, x, bpp), bpp, &r, &g, &b);
            if (b2) {                           /* difference image */
                int r2, g2, bb2;
                cmp_rgb(cmp_px(b2, x, bpp), bpp, &r2, &g2, &bb2);
                r = abs(r - r2) * 4; g = abs(g - g2) * 4; b = abs(b - bb2) * 4;
                if (r > 255) r = 255;
                if (g > 255) g = 255;
                if (b > 255) b = 255;
            }
            if (line) {
                line[x * 3 + 0] = (uint8_t)b;
                line[x * 3 + 1] = (uint8_t)g;
                line[x * 3 + 2] = (uint8_t)r;
            }
        }
        if (line)
            fwrite(line, 1, row + pad, f);
    }
    free(line);
    fclose(f);
}

static void shadow_compare(Rt *r)
{
    D3D11_MAPPED_SUBRESOURCE m;
    const uint8_t *cpu = GUEST(r->va);
    uint32_t cpu_pitch = r->pitch;
    uint8_t *lin = NULL;
    uint32_t x, y, diff = 0, big = 0, maxd = 0;

    if (!r->staging) {
        D3D11_TEXTURE2D_DESC td;
        ID3D11Texture2D_GetDesc(r->tex, &td);
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &r->staging)))
            return;
    }
    /* The rasteriser's swizzled surface, row-major, to compare like for like. */
    if (r->swz) {
        lin = (uint8_t *)malloc((size_t)r->w * r->h * r->bpp);
        if (!lin)
            return;
        rt_swz_copy(r, lin, r->w * r->bpp, 0);
        cpu = lin;
        cpu_pitch = r->w * r->bpp;
    }
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)r->staging,
                                     (ID3D11Resource *)r->tex);
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)r->staging, 0,
                                       D3D11_MAP_READ, 0, &m))) {
        free(lin);
        return;
    }
    for (y = 0; y < r->h; y++) {
        const uint8_t *a = cpu + (size_t)y * cpu_pitch;
        const uint8_t *g = (const uint8_t *)m.pData + (size_t)y * m.RowPitch;
        for (x = 0; x < r->w; x++) {
            int r1, g1, b1, r2, g2, b2, d;
            cmp_rgb(cmp_px(a, x, r->bpp), r->bpp, &r1, &g1, &b1);
            cmp_rgb(cmp_px(g, x, r->bpp), r->bpp, &r2, &g2, &b2);
            d = abs(r1 - r2);
            if (abs(g1 - g2) > d) d = abs(g1 - g2);
            if (abs(b1 - b2) > d) d = abs(b1 - b2);
            if (d) diff++;
            if (d > 8) big++;
            if ((uint32_t)d > maxd) maxd = (uint32_t)d;
        }
    }
    s_cmp_frames++;
    if (big) {
        s_cmp_bad++;
        if (big > s_cmp_worst_px) {
            s_cmp_worst_px = big;
            s_cmp_worst_frame = s_frame;
            s_cmp_worst_va = r->va;
        }
        /* The first differing frames, then one in every 100 and every frame
         * that differs badly (an outlier is the interesting one), at most 40. */
        if (s_cmp_dumps < 40 && (s_cmp_dumps < 6 || s_frame % 100 == 0 || big > 10000)) {
            char p[160];
            CreateDirectoryA("logs", NULL);
            CreateDirectoryA("logs\\compare", NULL);
            snprintf(p, sizeof p, "logs\\compare\\f%05u_%08X_cpu.bmp", s_frame, r->va);
            cmp_write_bmp(p, r->w, r->h, cpu, cpu_pitch, r->bpp, NULL, 0);
            snprintf(p, sizeof p, "logs\\compare\\f%05u_%08X_gpu.bmp", s_frame, r->va);
            cmp_write_bmp(p, r->w, r->h, (const uint8_t *)m.pData, m.RowPitch, r->bpp, NULL, 0);
            snprintf(p, sizeof p, "logs\\compare\\f%05u_%08X_diff.bmp", s_frame, r->va);
            cmp_write_bmp(p, r->w, r->h, cpu, cpu_pitch, r->bpp,
                          (const uint8_t *)m.pData, m.RowPitch);
            fprintf(stderr, "[GPUBE-SHADOW] frame %u surface %08X %ux%u: %u px differ, "
                            "%u by more than 8, max %u -> logs\\compare\\f%05u_%08X_*.bmp\n",
                    s_frame, r->va, r->w, r->h, diff, big, maxd, s_frame, r->va);
            /* The next frame's draws, after the first difference and after
             * every tenth dump. */
            if (s_cmp_dumps % 10 == 0)
                s_log_draws = 2;
            s_cmp_dumps++;
        }
    }
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)r->staging, 0);
    free(lin);
}

static void shadow_report(void)
{
    if (s_frame % 50)
        return;
    fprintf(stderr, "[GPUBE-SHADOW] %u surfaces compared, %u differ (worst: frame %u "
                    "surface %08X, %u px); draws: %u textured, %u untextured, %u combiner, "
                    "%u missing texture, %u missing stage texture\n",
            s_cmp_frames, s_cmp_bad, s_cmp_worst_frame, s_cmp_worst_va, s_cmp_worst_px,
            s_path[0], s_path[1], s_path[2], s_path[3], s_path[4]);
    fflush(stderr);
    s_cmp_frames = s_cmp_bad = s_cmp_worst_px = 0;
    memset(s_path, 0, sizeof s_path);
}

static int fb_dump_active(void)
{
    static const char *spec = (const char *)-1;
    if (spec == (const char *)-1)
        spec = getenv("RECOMP_FB_DUMP_FLIPS");
    if (!spec)
        return 0;
    if (strcmp(spec, "1") == 0)
        return 1;
    {
        FILE *f = fopen(spec, "rb");
        if (f) {
            fclose(f);
            return 1;
        }
    }
    return 0;
}

static void be_flip_locked(void)
{
    uint32_t i;
    int force_lin;
    double pt0 = prof_on() ? qpc_ms() : 0.0;

    if (!s_ready)
        return;
    if (nv2a_backend_shadow()) {
        /* s_log_draws: 2 = set during this frame's comparison, log the next
         * one; 1 = that frame has been logged, stop. */
        if (s_log_draws == 1) {
            s_log_draws = 0;
            fprintf(stderr, "[GPUBE-DRAW] --- end of frame %u\n", s_frame);
        }
        for (i = 0; i < MAX_RT; i++)
            if (s_rt[i].tex && s_rt[i].drawn) {
                shadow_compare(&s_rt[i]);
                s_rt[i].drawn = 0;
            }
        if (s_log_draws == 2) {
            s_log_draws = 1;
            s_log_seq = 0;
            fprintf(stderr, "[GPUBE-DRAW] --- draws of frame %u\n", s_frame + 1);
        }
        shadow_report();
    }
    force_lin = fb_dump_active();
    for (i = 0; i < MAX_RT; i++)
        if (s_rt[i].tex) {
            if (force_lin && s_rt[i].big) {
                s_wb_force = 1;
                rt_queue(&s_rt[i]);
                s_wb_force = 0;
            } else {
                rt_queue(&s_rt[i]);
            }
        }
    rt_complete_all();          /* one wait for the GPU, not one per surface */
    /* Read the surface in again on the next draw: between frames the CPU
     * may write it (image blits, a title clearing it by hand). */
    s_cur_rt = NULL;
    invalidate_state_cache();
    if (pt0) s_prof_flip_ms += qpc_ms() - pt0;
}

static void be_flip(void)
{
    game_lock();
    be_flip_locked();
    ReleaseSRWLockExclusive(&s_d3d_lock);
}

static void shared_free(void)
{
    uint32_t i;
    for (i = 0; i < 3; i++) {
        if (s_shared[i].km) IDXGIKeyedMutex_Release(s_shared[i].km);
        if (s_shared[i].tex) ID3D11Texture2D_Release(s_shared[i].tex);
    }
    memset(s_shared, 0, sizeof s_shared);
    s_shared_w = s_shared_h = s_shared_slot = 0;
}

static int shared_ensure(uint32_t w, uint32_t h)
{
    D3D11_TEXTURE2D_DESC td;
    uint32_t i;

    if (s_shared_failed)
        return 0;
    if (s_shared[0].tex && s_shared_w == w && s_shared_h == h)
        return 1;
    shared_free();
    s_shared_gen++;
    memset(&td, 0, sizeof td);
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    for (i = 0; i < 3; i++) {
        IDXGIResource *res = NULL;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_shared[i].tex))
                || FAILED(ID3D11Texture2D_QueryInterface(s_shared[i].tex, &IID_IDXGIResource, (void **)&res))
                || FAILED(IDXGIResource_GetSharedHandle(res, &s_shared[i].handle))
                || FAILED(ID3D11Texture2D_QueryInterface(s_shared[i].tex, &IID_IDXGIKeyedMutex,
                                                         (void **)&s_shared[i].km))) {
            if (res) IDXGIResource_Release(res);
            shared_free();
            s_shared_failed = 1;
            fprintf(stderr, "[GPUBE] shared texture creation failed; falling back to CPU copy\n");
            return 0;
        }
        IDXGIResource_Release(res);
    }
    s_shared_w = w;
    s_shared_h = h;
    return 1;
}

static int be_present_shared_locked(uint32_t fb_va, uint32_t pitch, GuestSharedFrame *out)
{
    static int env_on = -1;
    Rt *r = NULL;
    uint32_t i, slot;
    double pt0 = prof_on() ? qpc_ms() : 0.0;

    if (env_on < 0) {
        const char *e = getenv("RECOMP_SHARED_PRESENT");
        env_on = !(e && e[0] == '0');
    }
    if (!env_on || s_shared_failed || !s_ready || nv2a_backend_shadow() || !out)
        return 0;
    for (i = 0; i < MAX_RT; i++) {
        Rt *c = &s_rt[i];
        if (c->tex && !c->swz && c->va == fb_va && c->pitch == pitch) {
            r = c;
            break;
        }
    }
    if (!r || r->bpp != 4)
        return 0;
    if (r->frame != s_frame
            && (!r->mem_ok || !r->mem || memcmp(GUEST(r->va), r->mem, (size_t)r->pitch * r->h) != 0))
        return 0;

    if (!shared_ensure(r->tw, r->th))
        return 0;

    slot = (s_shared_slot + 1u) % 3u;
    if (FAILED(IDXGIKeyedMutex_AcquireSync(s_shared[slot].km, 0, 50)))
        return 0;
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)s_shared[slot].tex,
                                     (ID3D11Resource *)r->tex);
    IDXGIKeyedMutex_ReleaseSync(s_shared[slot].km, 0);
    s_shared_slot = slot;
    out->handle = (uintptr_t)s_shared[slot].handle;
    out->w = r->tw;
    out->h = r->th;
    out->generation = s_shared_gen;
    s_latest_shared = *out;

    if (guest_frame_get_interp() && !s_rec_committed && s_rec_build >= 0) {
        LARGE_INTEGER now, freq;
        RecFrame *rf = &s_rec[s_rec_build];
        LONGLONG nominal, dt, ideal;

        if (!s_interp_qpc_freq) {
            QueryPerformanceFrequency(&freq);
            s_interp_qpc_freq = freq.QuadPart ? freq.QuadPart : 1;
            s_interp_dt_ticks = s_interp_qpc_freq / 30;
        }
        nominal = s_interp_qpc_freq / 30;
        QueryPerformanceCounter(&now);
        dt = now.QuadPart - s_interp_flip_qpc;
        if (!s_interp_flip_qpc || dt > s_interp_qpc_freq / 2) {
            /* Long gap (pause / movie / loading): drop stale history */
            s_rec_hist[0] = s_rec_hist[1] = s_rec_hist[2] = -1;
            s_interp_dt_ticks = nominal;
        } else if (dt >= s_interp_qpc_freq / 120) {
            s_interp_dt_ticks = (s_interp_dt_ticks * 3 + dt) / 4;
        }
        s_interp_flip_qpc = now.QuadPart;
        rf->seq = s_rec_seq++;

        rf->fb_va = fb_va;
        rf->pitch = pitch;
        rf->tw = r->tw;
        rf->th = r->th;
        rf->w = r->w;
        rf->h = r->h;
        rf->fx = r->fx;
        rf->fy = r->fy;

        /* When to start moving to this frame. A frame is done a few ms sooner
         * or later each time, by how much there was to draw; shown from that
         * moment, motion sped up and slowed down with it. So each starts where
         * the one before ends, drawn slowly towards a little after the frames
         * come; one later than that starts at once. */
        rf->show_ticks = s_interp_dt_ticks > nominal ? s_interp_dt_ticks : nominal;
        rf->show_qpc = now.QuadPart;
        if (s_rec_hist[0] >= 0) {
            ideal = s_rec[s_rec_hist[0]].show_qpc + s_rec[s_rec_hist[0]].show_ticks;
            ideal += (now.QuadPart + nominal / 8 - ideal) / 8;
            if (ideal > now.QuadPart)
                rf->show_qpc = ideal < now.QuadPart + nominal ? ideal : now.QuadPart + nominal;
        }

        s_rec_hist[2] = s_rec_hist[1];
        s_rec_hist[1] = s_rec_hist[0];
        s_rec_hist[0] = s_rec_build;
        s_rec_committed = 1;
        rec_pick_build();
    }

    if (pt0) s_prof_present_ms += qpc_ms() - pt0;
    return 1;
}

static int be_present_shared(uint32_t fb_va, uint32_t pitch, GuestSharedFrame *out)
{
    int ok;
    game_lock();
    ok = be_present_shared_locked(fb_va, pitch, out);
    ReleaseSRWLockExclusive(&s_d3d_lock);
    return ok;
}

/* ---- Replay (window thread) ----------------------------------------------
 *
 * An in-between frame is drawn into a deferred context, with buffers of its
 * own, while the game goes on drawing; s_d3d_lock is only taken to pick the
 * frames and to submit. Drawn on the game's own context under the lock, each
 * one held the game up for as long as it took, and a game frame that comes late
 * is slow motion: PSO moves on a fixed step per frame. */
static ID3D11DeviceContext *s_dc;
static ID3D11Buffer        *s_i_vb, *s_i_ib, *s_i_cb[4];
static UINT                 s_i_vb_bytes, s_i_ib_bytes;

enum { ICB_SIMPLE, ICB_FULL, ICB_FFP, ICB_PROG };

static int interp_buffer(ID3D11Buffer **buf, UINT *have, UINT need, UINT bind)
{
    D3D11_BUFFER_DESC bd;
    if (*buf && *have >= need)
        return 1;
    if (*buf) ID3D11Buffer_Release(*buf);
    *buf = NULL;
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = bind == D3D11_BIND_CONSTANT_BUFFER ? need : (need + need / 2 + 0xFFFFu) & ~0xFFFFu;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = bind;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, buf))) {
        *have = 0;
        return 0;
    }
    *have = bd.ByteWidth;
    return 1;
}

static int interp_device_up(void)
{
    static const UINT bytes[4] = { sizeof(Consts), sizeof(FullConsts), sizeof(FfpConsts), sizeof(ProgConsts) };
    UINT have = 0;
    int i;
    if (!s_dc) {
        D3D11_FEATURE_DATA_THREADING th = { 0 };
        if (FAILED(ID3D11Device_CreateDeferredContext(s_dev, 0, &s_dc)))
            return 0;
        ID3D11Device_CheckFeatureSupport(s_dev, D3D11_FEATURE_THREADING, &th, sizeof th);
        fprintf(stderr, "[INTERP] deferred context up (driver command lists: %s)\n",
                th.DriverCommandLists ? "yes" : "no");
    }
    for (i = 0; i < 4; i++)
        if (!s_i_cb[i] && !interp_buffer(&s_i_cb[i], &have, (bytes[i] + 15u) & ~15u,
                                         D3D11_BIND_CONSTANT_BUFFER))
            return 0;
    return 1;
}

static void *interp_map(ID3D11Buffer *b)
{
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ID3D11DeviceContext_Map(s_dc, (ID3D11Resource *)b, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return NULL;
    return m.pData;
}

/* Constants, when they differ from the last in this command list. */
static void interp_consts(int which, const void *data, size_t n, const void **last)
{
    void *p;
    if (*last && (*last == data || !memcmp(*last, data, n)))
        return;
    p = interp_map(s_i_cb[which]);
    if (!p)
        return;
    memcpy(p, data, n);
    ID3D11DeviceContext_Unmap(s_dc, (ID3D11Resource *)s_i_cb[which], 0);
    *last = data;
}

/* A particle's vertices at t: from where the previous frame had it, if it was
 * there, and in any case moved with the camera. Its flipbook cell stays this
 * frame's, for as long as the game shows it. */
static void interp_particle(const RecFrame *prev, const RecFrame *curr, const RecCmd *c, float t,
                            int cam, const float V_rel[4][4], const float V_unmatched[4][4],
                            uint8_t *dst)
{
    const RecCmd *p = c->match_idx >= 0 ? &prev->cmds[c->match_idx] : NULL;
    float P[4][4], e0[3], e1[3], e[3], o[3];
    uint32_t i, j;

    if (!p && !cam)
        return;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            P[i][j] = prev->has_proj_vp ? prev->proj_vp[i][j] + t * (curr->proj_vp[i][j] - prev->proj_vp[i][j])
                                        : curr->proj_vp[i][j];
    for (i = 0; i < c->vtx_count; i++) {
        float *v = (float *)(dst + (size_t)i * c->vtx_stride);
        if (!particle_unproject(curr->proj_vp, c->k.vp[2], v, e1))
            continue;
        if (p) {
            const float *vp = particle_vtx(prev, p, i);
            if (!particle_unproject(prev->proj_vp, p->k.vp[2], vp, e0))
                continue;
            if (cam) {
                mat4_transform_pt(curr->cam_dv_inv, e1, e);
                memcpy(e1, e, sizeof e1);
            }
            for (j = 0; j < 3; j++)
                e1[j] = e0[j] + t * (e1[j] - e0[j]);
            if (cam)
                mat4_transform_pt(V_rel, e1, e);
            else
                memcpy(e, e1, sizeof e);
            for (j = 0; j < 4; j++) {
                float a = vp[PARTICLE_COLOR * 4 + j];
                v[PARTICLE_COLOR * 4 + j] = a + t * (v[PARTICLE_COLOR * 4 + j] - a);
            }
        } else {
            mat4_transform_pt(V_unmatched, e1, e);
        }
        if (particle_project(P, c->k.vp[2], e, o))
            memcpy(v, o, sizeof o);
    }
}

/* How fast what is shown moves, 1 being the game's own speed: for the
 * diagnostic line. */
static uint32_t s_speed_n, s_speed_off;
static double   s_speed_sum;

static void interp_speed(const RecFrame *curr, float t, LONGLONG now)
{
    static double last_pos;
    static LONGLONG last_now;
    double pos = (double)curr->seq + t, speed;

    if (last_now && now > last_now && now - last_now < s_interp_qpc_freq / 10) {
        speed = (pos - last_pos) * (double)(s_interp_qpc_freq / 30) / (double)(now - last_now);
        s_speed_n++;
        s_speed_sum += speed;
        s_speed_off += speed < 0.75 || speed > 1.25;
    }
    last_pos = pos;
    last_now = now;
}

/* The two frames to show between now, and how far. Called with the lock held.
 * 0: none, 1: towards the newest, 2: towards the one before it. */
static int interp_pick(RecFrame **prev, RecFrame **curr, float *t)
{
    LARGE_INTEGER now;
    double f;
    int n = 0;

    if (s_rec_hist[0] < 0 || s_rec_hist[1] < 0)
        return 0;
    QueryPerformanceCounter(&now);
    /* The newest came a little early: the pair before it isn't done yet. */
    if (now.QuadPart < s_rec[s_rec_hist[0]].show_qpc && s_rec_hist[2] >= 0)
        n = 1;
    *curr = &s_rec[s_rec_hist[n]];
    *prev = &s_rec[s_rec_hist[n + 1]];
    f = (double)(now.QuadPart - (*curr)->show_qpc) / (double)(*curr)->show_ticks;
    *t = (float)(f < 0.0 ? 0.0 : f > 1.0 ? 1.0 : f);
    if (interp_diag_on())
        interp_speed(*curr, *t, now.QuadPart);
    return n + 1;
}

static void interp_diag(const RecFrame *curr, float t, double replay_ms, double held_ms)
{
    static uint32_t frames, sum[8];
    static double t_sum, replay, replay_max, held, held_max;
    double n;

    if (!interp_diag_on())
        return;
    frames++;
    sum[0] += curr->stat_exact;
    sum[1] += curr->stat_vlerp;
    sum[2] += curr->stat_unmatched;
    sum[3] += curr->stat_cuts;
    sum[4] += curr->stat_part;
    sum[5] += curr->stat_part_new;
    sum[6] += curr->cam_ok != 0;
    t_sum += t;
    replay += replay_ms;
    held += held_ms;
    if (replay_ms > replay_max) replay_max = replay_ms;
    if (held_ms > held_max) held_max = held_ms;
    if (frames < 120u)
        return;
    n = (double)frames;
    fprintf(stderr, "[INTERP] %u subframes, each: exact %.1f, vlerp %.1f, unmatched %.1f, cuts %.1f, "
                    "particles %.1f (%.1f new), cam %u/%u, avg_t %.3f, speed %.2f (%u of %u uneven); replay %.2f ms (max %.1f), "
                    "lock held %.2f ms (max %.1f), game waited %.1f ms in all (max %.1f)\n",
            frames, sum[0] / n, sum[1] / n, sum[2] / n, sum[3] / n, sum[4] / n, sum[5] / n,
            sum[6], frames, t_sum / n, s_speed_n ? s_speed_sum / s_speed_n : 0.0, s_speed_off, s_speed_n, replay / n, replay_max, held / n, held_max,
            s_diag_wait_ms, s_diag_wait_max);
    fflush(stderr);
    frames = 0;
    memset(sum, 0, sizeof sum);
    t_sum = replay = replay_max = held = held_max = 0.0;
    s_diag_wait_ms = s_diag_wait_max = 0.0;
    s_speed_n = s_speed_off = 0;
    s_speed_sum = 0.0;
}

/* Draw prev -> curr at t into s_interp_rt, as a command list. */
static ID3D11CommandList *interp_record(const RecFrame *prev, const RecFrame *curr, float t)
{
    static FfpConsts fc_buf[2];
    static uint8_t *s_vtx;
    static size_t s_vtx_cap;
    ID3D11DeviceContext *dc = s_dc;
    ID3D11CommandList *cl = NULL;
    ID3D11PixelShader *last_ps = NULL;
    ID3D11RasterizerState *last_rs = NULL;
    const void *last[4] = { NULL, NULL, NULL, NULL };
    ID3D11Buffer *pcb[2] = { s_i_cb[ICB_SIMPLE], s_i_cb[ICB_FULL] };
    float V_rel[4][4], V_unmatched[4][4];
    int cam = 0, cur_has_zeta = -1, fci = 0;
    D3D11_VIEWPORT vp;
    size_t i;
    void *m;

    if (curr->cam_ok) {
        static const float q_ident[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
        static const float ones[3] = { 1.0f, 1.0f, 1.0f };
        float C_T[3], C_q[4], C_t[4][4];
        int k;
        for (k = 0; k < 3; k++)
            C_T[k] = t * curr->cam_T[k];
        quat_slerp(q_ident, curr->cam_q, t, C_q);
        mv_compose(C_T, C_q, ones, C_t);
        if (mat4_invert(C_t, V_rel)) {
            mat4_mul(V_rel, curr->cam_dv_inv, V_unmatched);
            cam = 1;
        }
    }

    /* Every vertex and index of the frame in one go, at the offsets they were
     * recorded at, the moving ones already moved. Built in ordinary memory:
     * the buffer's is slow to read. */
    if (curr->vb_used > s_vtx_cap) {
        uint8_t *p = (uint8_t *)realloc(s_vtx, curr->vb_used * 2);
        if (!p)
            return NULL;
        s_vtx = p;
        s_vtx_cap = curr->vb_used * 2;
    }
    if (curr->vb_used)
        memcpy(s_vtx, curr->vb_data, curr->vb_used);
    for (i = 0; i < curr->cmd_count; i++) {
        const RecCmd *c = &curr->cmds[i];
        if (c->color_va != curr->fb_va || c->pitch != curr->pitch)
            continue;
        if (c->particle) {
            interp_particle(prev, curr, c, t, cam, V_rel, V_unmatched, s_vtx + c->vb_off);
        } else if (c->kind == REC_FFP && c->match_eye && cam) {
            Nv2aFfpVertex *vo = (Nv2aFfpVertex *)(s_vtx + c->vb_off);
            float pe[SHAPE_MAX_VERTS][3], ce[SHAPE_MAX_VERTS][3], inv[4][4], e[3];
            uint8_t nearest[SHAPE_MAX_VERTS];
            uint32_t k, j;
            rec_shape_near(prev, curr, &prev->cmds[c->match_idx], c, pe, ce, nearest);
            if (mat4_invert(c->mv_eff, inv)) {
                for (k = 0; k < c->vtx_count; k++) {
                    for (j = 0; j < 3; j++)
                        e[j] = ce[k][j] + (1.0f - t) * (pe[nearest[k]][j] - ce[k][j]);
                    mat4_transform_pt(inv, e, vo[k].pos);
                }
            }
        } else if (c->kind == REC_FFP && c->match_idx >= 0 && c->match_vlerp) {
            const RecCmd *p = &prev->cmds[c->match_idx];
            if (p->vb_bytes == c->vb_bytes)
                interp_ffp_vertices((const Nv2aFfpVertex *)(prev->vb_data + p->vb_off),
                                    (const Nv2aFfpVertex *)(curr->vb_data + c->vb_off),
                                    (Nv2aFfpVertex *)(s_vtx + c->vb_off), c->vtx_count, t);
        }
    }
    if (!interp_buffer(&s_i_vb, &s_i_vb_bytes, (UINT)curr->vb_used + 16u, D3D11_BIND_VERTEX_BUFFER)
            || !interp_buffer(&s_i_ib, &s_i_ib_bytes, (UINT)curr->ib_used * 4u + 16u, D3D11_BIND_INDEX_BUFFER))
        return NULL;
    if (!(m = interp_map(s_i_vb)))
        return NULL;
    if (curr->vb_used)
        memcpy(m, s_vtx, curr->vb_used);
    ID3D11DeviceContext_Unmap(dc, (ID3D11Resource *)s_i_vb, 0);
    if (!(m = interp_map(s_i_ib)))
        return NULL;
    if (curr->ib_used)
        memcpy(m, curr->ib_data, curr->ib_used * 4u);
    ID3D11DeviceContext_Unmap(dc, (ID3D11Resource *)s_i_ib, 0);

    vp.TopLeftX = 0.0f; vp.TopLeftY = 0.0f;
    vp.Width = (float)curr->tw; vp.Height = (float)curr->th;
    vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_RSSetViewports(dc, 1, &vp);
    ID3D11DeviceContext_IASetPrimitiveTopology(dc, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_IASetIndexBuffer(dc, s_i_ib, DXGI_FORMAT_R32_UINT, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(dc, 0, 2, pcb);

    for (i = 0; i < curr->cmd_count; i++) {
        const RecCmd *c = &curr->cmds[i];
        UINT stride = c->vtx_stride, voff = (UINT)c->vb_off;
        int need_ds;

        if (c->color_va != curr->fb_va || c->pitch != curr->pitch)
            continue;
        need_ds = c->has_zeta ? 1 : 0;
        if (need_ds != cur_has_zeta) {
            ID3D11DeviceContext_OMSetRenderTargets(dc, 1, &s_interp_rtv, need_ds ? s_interp_dsv : NULL);
            cur_has_zeta = need_ds;
        }
        if (c->kind == REC_CLEAR) {
            if (c->clear_flags & 0xF0u)
                ID3D11DeviceContext_ClearRenderTargetView(dc, s_interp_rtv, c->clear_color);
            if ((c->clear_flags & 0x3u) && cur_has_zeta) {
                UINT f = ((c->clear_flags & 1u) ? D3D11_CLEAR_DEPTH : 0)
                       | ((c->clear_flags & 2u) ? D3D11_CLEAR_STENCIL : 0);
                ID3D11DeviceContext_ClearDepthStencilView(dc, s_interp_dsv, f,
                                                          c->clear_depth, c->clear_stencil);
            }
            continue;
        }

        if (c->kind == REC_SIMPLE || c->kind == REC_FULL) {
            if (!c->vtx_count)
                continue;
            ID3D11DeviceContext_IASetInputLayout(dc, c->kind == REC_FULL ? s_layout_full : s_layout);
            ID3D11DeviceContext_VSSetShader(dc, c->kind == REC_FULL ? s_vs_full : s_vs, NULL, 0);
            ID3D11DeviceContext_VSSetConstantBuffers(dc, 0, 1, &s_i_cb[ICB_SIMPLE]);
        } else if (c->kind == REC_PROG) {
            ID3D11Buffer *vcb[3] = { s_i_cb[ICB_SIMPLE], NULL, s_i_cb[ICB_PROG] };
            if (!c->ib_count || !c->prog_vs || !c->prog_il)
                continue;
            interp_consts(ICB_PROG, &curr->prog_data[c->prog_idx], sizeof(ProgConsts), &last[ICB_PROG]);
            ID3D11DeviceContext_IASetInputLayout(dc, c->prog_il);
            ID3D11DeviceContext_VSSetShader(dc, c->prog_vs, NULL, 0);
            ID3D11DeviceContext_VSSetConstantBuffers(dc, 0, 3, vcb);
        } else {
            const FfpConsts *fc_curr = &curr->ffp_data[c->ffp_idx], *fc = fc_curr;
            FfpConsts *tmp = &fc_buf[fci];
            ID3D11Buffer *vcb[3] = { s_i_cb[ICB_SIMPLE], NULL, s_i_cb[ICB_FFP] };

            if (!c->ib_count || !s_vs_ffp || !s_il_ffp)
                continue;
            if (c->match_idx >= 0 && !c->match_eye) {
                const RecCmd *p = &prev->cmds[c->match_idx];
                interp_ffp_consts(p, c, &prev->ffp_data[p->ffp_idx], fc_curr, t,
                                  cam && !c->own_view ? V_rel : NULL, cam && !c->own_view ? curr->cam_dv_inv : NULL, tmp);
                fc = tmp;
            } else if (c->is_3d && cam && !c->own_view && c->mv_ok && c->proj_ok && !c->mv_is_identity) {
                float mv_t[4][4];
                *tmp = *fc_curr;
                mat4_mul(V_unmatched, c->mv_eff, mv_t);
                mat4_mul(c->proj_vp, mv_t, tmp->composite);
                interp_write_mv(tmp, mv_t, !c->mv_from_composite, c->inv_mv_transposed);
                fc = tmp;
            }
            interp_consts(ICB_FFP, fc, sizeof *fc, &last[ICB_FFP]);
            if (last[ICB_FFP] == tmp)
                fci ^= 1;       /* kept to compare the next with */
            ID3D11DeviceContext_IASetInputLayout(dc, s_il_ffp);
            ID3D11DeviceContext_VSSetShader(dc, s_vs_ffp, NULL, 0);
            ID3D11DeviceContext_VSSetConstantBuffers(dc, 0, 3, vcb);
        }

        interp_consts(ICB_SIMPLE, &c->k, sizeof c->k, &last[ICB_SIMPLE]);
        if (c->vb_bytes)
            ID3D11DeviceContext_IASetVertexBuffers(dc, 0, 1, &s_i_vb, &stride, &voff);
        ID3D11DeviceContext_RSSetScissorRects(dc, 1, &c->scissor);
        if (c->rstate != last_rs) {
            ID3D11DeviceContext_RSSetState(dc, c->rstate);
            last_rs = c->rstate;
        }
        if (c->ps != last_ps) {
            ID3D11DeviceContext_PSSetShader(dc, c->ps, NULL, 0);
            last_ps = c->ps;
        }
        ID3D11DeviceContext_OMSetBlendState(dc, c->bs, c->bf, 0xFFFFFFFFu);
        ID3D11DeviceContext_OMSetDepthStencilState(dc, c->dss, c->sref);
        if (c->kind == REC_SIMPLE) {
            if (c->srv2[0]) {
                ID3D11DeviceContext_PSSetShaderResources(dc, 0, 1, &c->srv2[0]);
                ID3D11DeviceContext_PSSetSamplers(dc, 0, 1, &c->smp[0]);
            }
            ID3D11DeviceContext_Draw(dc, c->vtx_count, 0);
            continue;
        }
        interp_consts(ICB_FULL, &c->f, sizeof c->f, &last[ICB_FULL]);
        ID3D11DeviceContext_PSSetShaderResources(dc, 0, 4, c->srv2);
        ID3D11DeviceContext_PSSetShaderResources(dc, 4, 4, c->srvc);
        ID3D11DeviceContext_PSSetSamplers(dc, 0, 4, c->smp);
        if (c->kind == REC_FULL)
            ID3D11DeviceContext_Draw(dc, c->vtx_count, 0);
        else
            ID3D11DeviceContext_DrawIndexed(dc, c->ib_count, (UINT)c->ib_off, 0);
    }
    if (FAILED(ID3D11DeviceContext_FinishCommandList(dc, FALSE, &cl)))
        return NULL;
    return cl;
}

static int be_render_interpolated(GuestSharedFrame *out)
{
    RecFrame *prev = NULL, *curr = NULL;
    ID3D11CommandList *cl = NULL;
    uint32_t slot;
    uint64_t gen;
    float t = 1.0f;
    int ok = 0, age = 0;
    double t0 = qpc_ms(), t1, t2;

    if (!out || !guest_frame_get_interp() || nv2a_backend_shadow())
        return 0;
    AcquireSRWLockExclusive(&s_d3d_lock);
    if (s_ready && !s_shared_failed && s_latest_shared.handle) {
        *out = s_latest_shared;
        ok = 1;
        age = interp_pick(&prev, &curr, &t);
        if (age && (prev->tw != curr->tw || prev->th != curr->th || (age == 1 && t >= 0.999f)
                    || !interp_device_up() || !rec_ensure_interp_surfaces(curr->tw, curr->th)))
            age = 0;
        if (age) {
            prev->pins++;
            curr->pins++;
            s_interp_busy = 1;
        }
    }
    gen = s_shared_gen;
    ReleaseSRWLockExclusive(&s_d3d_lock);
    if (!age)
        return ok;

    rec_prepare(prev, curr);
    if (!curr->scene_cut)
        cl = interp_record(prev, curr, t);
    t1 = qpc_ms();

    AcquireSRWLockExclusive(&s_d3d_lock);
    t2 = qpc_ms();
    if (cl && gen == s_shared_gen && s_latest_shared.handle) {
        ID3D11DeviceContext_ExecuteCommandList(s_ctx, cl, TRUE);
        interp_dump_image(s_interp_rt, t);
        slot = (s_shared_slot + 1u) % 3u;
        if ((uintptr_t)s_shared[slot].handle == s_latest_shared.handle)
            slot = (slot + 1u) % 3u;
        if (SUCCEEDED(IDXGIKeyedMutex_AcquireSync(s_shared[slot].km, 0, 50))) {
            ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)s_shared[slot].tex,
                                             (ID3D11Resource *)s_interp_rt);
            IDXGIKeyedMutex_ReleaseSync(s_shared[slot].km, 0);
            s_shared_slot = slot;
            out->handle = (uintptr_t)s_shared[slot].handle;
            out->w = curr->tw;
            out->h = curr->th;
            out->generation = s_shared_gen;
        }
    } else {                    /* a cut, or the size changed meanwhile */
        *out = s_latest_shared;
        ok = s_latest_shared.handle != 0;
    }
    prev->pins--;
    curr->pins--;
    s_interp_busy = 0;
    if (s_interp_drop)
        rec_free_interp_surfaces();
    if (cl)
        interp_diag(curr, t, t1 - t0, qpc_ms() - t2);
    ReleaseSRWLockExclusive(&s_d3d_lock);
    if (cl) ID3D11CommandList_Release(cl);
    return ok;
}

static int be_present_frame_locked(uint32_t fb_va, uint32_t pitch,
                                   uint32_t **buf, uint32_t *cap,
                                   uint32_t *out_w, uint32_t *out_h)
{
    Rt *r = NULL;
    uint32_t i, need, y;
    D3D11_MAPPED_SUBRESOURCE m;
    double pt0 = prof_on() ? qpc_ms() : 0.0;

    if (!s_ready || nv2a_backend_shadow())
        return 0;
    for (i = 0; i < MAX_RT; i++) {
        Rt *c = &s_rt[i];
        if (c->tex && !c->swz && c->va == fb_va && c->pitch == pitch) {
            r = c;
            break;
        }
    }
    if (!r || !r->big)
        return 0;
    if (r->frame != s_frame
            && (!r->mem_ok || memcmp(GUEST(r->va), r->mem, (size_t)r->pitch * r->h) != 0))
        return 0;

    if (!s_present_staging || s_present_w != r->tw || s_present_h != r->th
            || s_present_bpp != r->bpp) {
        D3D11_TEXTURE2D_DESC td;
        if (s_present_staging) {
            ID3D11Texture2D_Release(s_present_staging);
            s_present_staging = NULL;
        }
        ID3D11Texture2D_GetDesc(r->tex, &td);
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_present_staging)))
            return 0;
        s_present_w = r->tw;
        s_present_h = r->th;
        s_present_bpp = r->bpp;
    }

    need = r->tw * r->th;
    if (!*buf || *cap < need || (*cap > need * 2u && *cap > 640u * 480u * 4u)) {
        uint32_t *p = (uint32_t *)realloc(*buf, (size_t)need * sizeof(uint32_t));
        if (!p) {
            if (!*buf || *cap < need)
                return 0;
        } else {
            *buf = p;
            *cap = need;
        }
    }

    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)s_present_staging,
                                     (ID3D11Resource *)r->tex);
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_present_staging, 0,
                                       D3D11_MAP_READ, 0, &m)))
        return 0;
    if (r->bpp == 4) {
        uint32_t row = r->tw * 4u;
        for (y = 0; y < r->th; y++)
            memcpy(*buf + (size_t)y * r->tw,
                   (const uint8_t *)m.pData + (size_t)y * m.RowPitch, row);
    } else {
        uint32_t x;
        for (y = 0; y < r->th; y++) {
            const uint16_t *p = (const uint16_t *)((const uint8_t *)m.pData + (size_t)y * m.RowPitch);
            uint32_t *dst = *buf + (size_t)y * r->tw;
            for (x = 0; x < r->tw; x++) {
                uint16_t v = p[x];
                uint32_t rr = d3d8_expand_channel((v >> 11) & 0x1F, 5);
                uint32_t gg = d3d8_expand_channel((v >>  5) & 0x3F, 6);
                uint32_t bb = d3d8_expand_channel( v        & 0x1F, 5);
                dst[x] = 0xFF000000u | (rr << 16) | (gg << 8) | bb;
            }
        }
    }
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_present_staging, 0);
    *out_w = r->tw;
    *out_h = r->th;
    if (pt0) s_prof_present_ms += qpc_ms() - pt0;
    return 1;
}

static int be_present_frame(uint32_t fb_va, uint32_t pitch,
                            uint32_t **buf, uint32_t *cap,
                            uint32_t *out_w, uint32_t *out_h)
{
    int ok;
    game_lock();
    ok = be_present_frame_locked(fb_va, pitch, buf, cap, out_w, out_h);
    ReleaseSRWLockExclusive(&s_d3d_lock);
    return ok;
}

static void be_after_flip_locked(void)
{
    float fx, fy;
    int any_evicted = 0;
    uint32_t i;

    if (!s_ready)
        return;
    s_frame++;
    if (prof_on() && ++s_prof_flips >= 100) {
        double inv = 1.0 / (double)s_prof_flips;
        fprintf(stderr,
                "[GPUBE-PROF] %u flips: draw %.2f, tex %.2f, relayout %.2f, cpu %.2f, "
                "flip %.2f, present %.2f ms/flip | psh %u/%u hits (%u compiled) | ffp %u draws\n",
                s_prof_flips,
                s_prof_draw_ms * inv, s_prof_tex_ms * inv, s_prof_relayout_ms * inv,
                s_prof_cpu_ms * inv, s_prof_flip_ms * inv, s_prof_present_ms * inv,
                s_prof_psh_hits, s_prof_psh_total, s_psh_count, s_prof_ffp_draws);
        fflush(stderr);
        s_prof_flips = s_prof_psh_hits = s_prof_psh_total = s_prof_ffp_draws = 0;
        s_prof_draw_ms = s_prof_tex_ms = s_prof_relayout_ms = 0.0;
        s_prof_cpu_ms = s_prof_flip_ms = s_prof_present_ms = 0.0;
    }
    if (texstat_on())
        texstat_report();
    if ((s_frame % 100) == 0)
        nv2a_tex_check_report();

    if (nv2a_backend_shadow())
        return;
    rt_scale_xy(&fx, &fy);
    for (i = 0; i < MAX_RT; i++) {
        Rt *r = &s_rt[i];
        float rfx, rfy;
        uint32_t want_tw, want_th;
        if (!r->tex || !r->scalable)
            continue;
        rfx = fx / (float)(r->ax ? r->ax : 1u);
        rfy = fy / (float)(r->ay ? r->ay : 1u);
        want_tw = (uint32_t)lrintf((float)r->w * rfx);
        want_th = (uint32_t)lrintf((float)r->h * rfy);
        if (want_tw < 1) want_tw = 1;
        if (want_th < 1) want_th = 1;
        if ((want_tw != r->w || want_th != r->h)
                && (want_tw > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION
                    || want_th > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION
                    || !scale_ready())) {
            want_tw = r->w;
            want_th = r->h;
        }
        if (want_tw != r->tw || want_th != r->th) {
            rt_download(r);
            rt_free(r);
            any_evicted = 1;
        }
    }
    if (any_evicted) {
        ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
        s_cur_rt = NULL;
        s_cur_ds = NULL;
        invalidate_state_cache();
        shared_free();
        rec_clear_history();
        rec_free_interp_surfaces();
        for (i = 0; i < MAX_DS; i++) {
            if (s_ds[i].dsv) ID3D11DepthStencilView_Release(s_ds[i].dsv);
            if (s_ds[i].tex) ID3D11Texture2D_Release(s_ds[i].tex);
            memset(&s_ds[i], 0, sizeof s_ds[i]);
        }
        if (s_present_staging) {
            ID3D11Texture2D_Release(s_present_staging);
            s_present_staging = NULL;
        }
        s_present_w = s_present_h = s_present_bpp = 0;
    }
    if (s_rec_build < 0)
        rec_pick_build();
    else if (!s_rec_committed)
        rec_reset(&s_rec[s_rec_build]);
    s_rec_committed = 0;
    if (!guest_frame_get_interp() && (s_rec_hist[0] >= 0 || s_interp_rt)) {
        rec_clear_history();
        rec_free_interp_surfaces();
    }
}

static void be_after_flip(void)
{
    game_lock();
    be_after_flip_locked();
    ReleaseSRWLockExclusive(&s_d3d_lock);
}

/* A semaphore release: what the GPU drew before it is in memory when the
 * title sees the release (D3D waits on it before it locks a surface). The
 * current target is written back when it is left or at the flip, as before. */
static void be_sync(void)
{
    game_lock();
    if (s_ready)
        rt_complete_all();
    ReleaseSRWLockExclusive(&s_d3d_lock);
}

/* An image blit, which the executor does in guest memory: surfaces in the range
 * go to memory before it, and are read in again after it if it wrote there.
 * PSO copies the 640x480 back buffer this way before it draws water effects.
 * In shadow mode memory is the rasteriser's, and already right. */
static void be_cpu_access_locked(uint32_t va, uint32_t bytes, int written)
{
    uint32_t i;
    double pt0 = prof_on() ? qpc_ms() : 0.0;

    if (!s_ready)
        return;
    for (i = 0; i < MAX_RT && !nv2a_backend_shadow(); i++) {
        Rt *r = &s_rt[i];
        if (!r->tex || r->va >= va + bytes || r->va + rt_bytes(r) <= va)
            continue;
        if (!written) {
            rt_download(r);
        } else {
            r->frame = s_frame - 1;     /* bind reads it in again */
            r->mem_ok = 0;
            if (r == s_cur_rt)
                s_cur_rt = NULL;
        }
    }
    if (written)
        tex_invalidate_range(va, bytes);
    if (pt0) s_prof_cpu_ms += qpc_ms() - pt0;
}

static void be_cpu_access(uint32_t va, uint32_t bytes, int written)
{
    game_lock();
    be_cpu_access_locked(va, bytes, written);
    ReleaseSRWLockExclusive(&s_d3d_lock);
}

/* Vertex programs and FFP T&L run here unless RECOMP_GPU_VSH=0 / RECOMP_GPU_FFP=0. */
static const Nv2aBackend s_backend = { be_clear, be_draw, be_after_flip, be_sync,
                                       NV2A_BACKEND_CAP_PROGRAM | NV2A_BACKEND_CAP_FFP, be_cpu_access };

void pso_gpu_backend_register(void)
{
    /* be_flip writes the surfaces back to guest memory, so it has to run before
     * the window copies the frame: present_sync, not the flip callback. */
    guest_frame_set_provider(be_present_frame);
    guest_frame_set_shared_provider(be_present_shared);
    guest_frame_set_interp_renderer(be_render_interpolated);
    nv2a_backend_register_with_present_sync(&s_backend, be_flip);
    fprintf(stderr, "[GPUBE] D3D11 back end registered\n");
}
