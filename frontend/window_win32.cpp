/* The window, its D3D11 swap chain and the game's picture in it.
 *
 * Opened before the game starts and kept until the end. Window sizes,
 * letterboxing and borderless fullscreen are as in the SDK's own window
 * (sdk/src/video/fb_present.c, gpu_present.c), which this replaces. */
#include <windows.h>
#include <mmsystem.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "frontend.h"
#include "savesync.h"
#include "settings.h"
#include "setup_run.h"
#include "window.h"

static const WindowGame *s_game;
static HWND s_hwnd;
static bool s_running = true;
static bool s_ready;            /* the screens are loaded */
static HANDLE s_thread;         /* the game, once it has been started */
static bool s_playing;          /* it has shown a picture */
static DWORD s_close_asked;     /* when closing was asked for while the game saved; 0: not */

#define CLOSE_WAIT_MS 10000     /* a game that never stops saving can still be closed */

static ID3D11Device *s_dev;
static ID3D11DeviceContext *s_ctx;
static IDXGISwapChain *s_chain;
static ID3D11RenderTargetView *s_rtv;
static UINT s_w, s_h;           /* back buffer */

static ID3D11Texture2D *s_frame;
static ID3D11ShaderResourceView *s_srv;
static UINT s_frame_w, s_frame_h;
static bool s_resizing;
static ID3D11SamplerState *s_samp[2];   /* smooth, sharp */
static ID3D11VertexShader *s_vs;
static ID3D11PixelShader *s_ps;
static float s_active_aspect = (float)GAME_W / GAME_H;

struct SharedSlot {
    uintptr_t handle;
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
    IDXGIKeyedMutex *km;
};
static SharedSlot s_shared[3];
static uint64_t s_shared_gen;

/* Lightweight D3D11 FPS HUD resources */
static ID3D11VertexShader *s_hud_vs;
static ID3D11PixelShader *s_hud_ps;
static ID3D11InputLayout *s_hud_il;
static ID3D11Buffer *s_hud_vb;
static ID3D11Texture2D *s_hud_font;
static ID3D11ShaderResourceView *s_hud_font_srv;
static ID3D11BlendState *s_hud_bs;
static ID3D11RasterizerState *s_hud_rs;
static ID3D11DepthStencilState *s_hud_dss;
static int s_hud_state; /* 0 = uninit, 1 = ready, -1 = failed */

template <class T> static void drop(T *&p)
{
    if (p)
        p->Release();
    p = nullptr;
}

static int fail(const wchar_t *what)
{
    fwprintf(stderr, L"[WINDOW] %ls\n", what);
    /* Without a visible window this is a test: nobody is there to answer. */
    if (!s_hwnd || IsWindowVisible(s_hwnd))
        MessageBoxW(s_hwnd, what, L"Phantasy Star Online", MB_ICONERROR);
    return 1;
}

/* ── Window ────────────────────────────────────────────────── */

static bool setting_on(int setting)
{
    return *setting_value(setting) != '0';
}

static float clamp_aspect(float a)
{
    const float min_a = (float)GAME_W / GAME_H;
    if (!(a > 0.0f))
        return min_a;
    if (a < min_a) return min_a;
    if (a > 3.6f)  return 3.6f;
    return a;
}

static float fixed_aspect_setting()
{
    const char *val = setting_value(SET_ASPECT_RATIO);
    float ax = 0.0f, ay = 0.0f;
    if (_stricmp(val, "window") == 0)
        return 0.0f;
    if (sscanf(val, "%f:%f", &ax, &ay) == 2 && ax > 0.0f && ay > 0.0f)
        return clamp_aspect(ax / ay);
    const double f = atof(val);
    return f > 0.0 ? clamp_aspect((float)f) : ((float)GAME_W / GAME_H);
}

static float desired_aspect(UINT cw, UINT ch)
{
    const float fixed = fixed_aspect_setting();
    if (fixed > 0.0f)
        return fixed;
    return (cw && ch) ? clamp_aspect((float)cw / (float)ch) : ((float)GAME_W / GAME_H);
}

/* The window's outer size for a scale and aspect, or for the largest that fits. */
static SIZE window_size(int scale, float aspect, DWORD style, UINT dpi, const RECT *work)
{
    const int base_w = (int)std::lround(GAME_H * clamp_aspect(aspect));
    for (;; scale--) {
        RECT r = { 0, 0, MulDiv(base_w * scale, dpi, 96), MulDiv(GAME_H * scale, dpi, 96) };
        AdjustWindowRectExForDpi(&r, style, FALSE, 0, dpi);
        const SIZE s = { r.right - r.left, r.bottom - r.top };
        if (scale <= 1 || !work || (s.cx <= work->right - work->left && s.cy <= work->bottom - work->top))
            return s;
    }
}

static int scale_setting()
{
    const int scale = atoi(setting_value(SET_WINDOW_SCALE));
    return scale < 1 || scale > 8 ? 2 : scale;
}

static int desired_interp_fps()
{
    const char *v = setting_value(SET_FRAME_RATE);
    if (!v || !*v || strcmp(v, "30") == 0)
        return 30;
    if (_stricmp(v, "monitor") == 0)
        return 0;
    const int fps = atoi(v);
    if (fps == 60 || fps == 120)
        return fps;
    return 30;
}

static int monitor_refresh_hz()
{
    MONITORINFOEXW mi = {};
    DEVMODEW dm = {};
    mi.cbSize = sizeof mi;
    dm.dmSize = sizeof dm;
    if (s_hwnd && GetMonitorInfoW(MonitorFromWindow(s_hwnd, MONITOR_DEFAULTTONEAREST), &mi)
        && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)
        && dm.dmDisplayFrequency >= 30)
        return (int)dm.dmDisplayFrequency;
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency >= 30)
        return (int)dm.dmDisplayFrequency;
    return 60;
}

/* Makes the window follow its settings. Cheap when nothing changed. */
static void apply_settings()
{
    static bool full;
    static int scale;           /* as last applied; the player may resize it */
    static bool aspect_init;
    static float applied_fixed_aspect;
    static RECT windowed;
    static int sent_interp = -1;
    MONITORINFO mi = {};

    const int want_interp = desired_interp_fps() != 30 ? 1 : 0;
    if (s_game && s_game->set_interp && want_interp != sent_interp) {
        sent_interp = want_interp;
        s_game->set_interp(want_interp);
    }

    const bool want_full = setting_on(SET_FULLSCREEN);
    const int want_scale = scale_setting();
    const float want_fixed = fixed_aspect_setting();
    if (!scale)
        scale = want_scale;     /* open_window did it */
    if (!aspect_init) {
        applied_fixed_aspect = want_fixed;
        aspect_init = true;
    }
    const bool fixed_changed = want_fixed > 0.0f && fabsf(want_fixed - applied_fixed_aspect) > 0.001f;
    if (want_full == full && want_scale == scale && !fixed_changed)
        return;
    mi.cbSize = sizeof mi;
    if (!GetMonitorInfoW(MonitorFromWindow(s_hwnd, MONITOR_DEFAULTTONEAREST), &mi))
        return;
    if (want_full && !full)
        GetWindowRect(s_hwnd, &windowed);
    if (want_scale != scale || fixed_changed) {
        if (!want_full && IsZoomed(s_hwnd))
            ShowWindow(s_hwnd, SW_RESTORE);
        const float win_aspect = want_fixed > 0.0f ? want_fixed : ((float)GAME_W / GAME_H);
        const SIZE s = window_size(want_scale, win_aspect, WS_OVERLAPPEDWINDOW, GetDpiForWindow(s_hwnd), &mi.rcWork);
        windowed.left = mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - s.cx) / 2;
        windowed.top = mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - s.cy) / 2;
        windowed.right = windowed.left + s.cx;
        windowed.bottom = windowed.top + s.cy;
    }
    if (want_full != full) {
        const LONG_PTR style = GetWindowLongPtrW(s_hwnd, GWL_STYLE);
        SetWindowLongPtrW(s_hwnd, GWL_STYLE, want_full ? (style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP
                                                       : (style & ~WS_POPUP) | WS_OVERLAPPEDWINDOW);
    }
    const RECT &r = want_full ? mi.rcMonitor : windowed;
    SetWindowPos(s_hwnd, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top,
                 SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    full = want_full;
    scale = want_scale;
    if (want_fixed > 0.0f)
        applied_fixed_aspect = want_fixed;
}

static void toggle_fullscreen()
{
    setting_change(SET_FULLSCREEN, setting_on(SET_FULLSCREEN) ? "0" : "1");
}

/* Ending the process mid-save would leave the saves half written, and the game
 * would call them all damaged: wait until it has finished. */
static void ask_close()
{
    if (s_thread && s_game->saving && s_game->saving()) {
        if (!s_close_asked) {
            s_close_asked = GetTickCount() | 1;
            SetWindowTextW(s_hwnd, L"Saving... the game closes when it's done");
        }
    } else {
        s_running = false;
    }
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    LRESULT result = 0;

    switch (m) {
    case WM_CLOSE:
        ask_close();
        return 0;
    case WM_DESTROY:
        s_running = false;
        return 0;
    case WM_ENTERSIZEMOVE:
        s_resizing = true;
        return 0;
    case WM_EXITSIZEMOVE:
        s_resizing = false;
        return 0;
    case WM_DPICHANGED: {
        const RECT *r = (const RECT *)l;
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_SYSKEYDOWN:
        if (w == VK_RETURN) {                   /* Alt+Enter, not its repeats */
            if (!(l & (1 << 30)))
                toggle_fullscreen();
            return 0;
        }
        break;
    case WM_KEYDOWN:
        if (w == VK_F11) {
            if (!(l & (1 << 30)))
                toggle_fullscreen();
            return 0;
        }
        if (w == VK_ESCAPE && s_playing && !frontend_visible()
            && !(s_game->typing && s_game->typing())) {
            if (!(l & (1 << 30)))
                frontend_open_settings();
            return 0;
        }
        break;
    }
    if (s_ready && frontend_visible()) {
        if (frontend_message(h, m, w, l))
            return 0;
    } else if (s_thread && s_game->input(h, m, w, l, &result)) {
        return result;
    }
    return DefWindowProcW(h, m, w, l);
}

static bool open_window(const WindowOptions *o)
{
    const bool hidden = o->shot != nullptr;
    const DWORD style = hidden ? WS_POPUP : WS_OVERLAPPEDWINDOW;
    const HINSTANCE inst = GetModuleHandleW(nullptr);
    /* A picture is drawn at 96 dpi whatever the monitor's, so two compare. */
    const UINT dpi = hidden ? 96 : GetDpiForSystem();
    RECT work = { 0, 0, 1920, 1080 };
    WNDCLASSW wc = {};

    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"PsoWindow";
    RegisterClassW(&wc);

    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const float init_aspect = hidden ? ((float)GAME_W / GAME_H)
                                     : (fixed_aspect_setting() > 0.0f ? fixed_aspect_setting() : ((float)GAME_W / GAME_H));
    const SIZE size = window_size(hidden ? 2 : scale_setting(), init_aspect, style, dpi, hidden ? nullptr : &work);
    const int w = size.cx, h = size.cy;
    s_hwnd = CreateWindowExW(0, wc.lpszClassName, L"Phantasy Star Online", style,
                             work.left + (work.right - work.left - w) / 2,
                             work.top + (work.bottom - work.top - h) / 2, w, h, nullptr, nullptr, inst, nullptr);
    return s_hwnd != nullptr;
}

/* ── D3D11 ─────────────────────────────────────────────────── */

static bool open_device()
{
    const D3D_FEATURE_LEVEL want = D3D_FEATURE_LEVEL_11_0;
    DXGI_SWAP_CHAIN_DESC sd = {};
    IDXGIFactory *factory = nullptr;
    IDXGIFactory1 *fac1 = nullptr;
    IDXGIAdapter1 *best_ad = nullptr;
    DXGI_ADAPTER_DESC1 best_desc = {};

    sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 1;
    sd.OutputWindow = s_hwnd;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&fac1))) {
        IDXGIAdapter1 *ad = nullptr;
        for (UINT i = 0; fac1->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 d = {};
            if (SUCCEEDED(ad->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                if (!best_ad || d.DedicatedVideoMemory > best_desc.DedicatedVideoMemory) {
                    drop(best_ad);
                    best_ad = ad;
                    best_desc = d;
                    ad = nullptr;
                }
            }
            drop(ad);
        }
        fac1->Release();
    }

    HRESULT hr = E_FAIL;
    if (best_ad) {
        hr = D3D11CreateDeviceAndSwapChain(best_ad, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                           D3D11_CREATE_DEVICE_BGRA_SUPPORT, &want, 1, D3D11_SDK_VERSION,
                                           &sd, &s_chain, &s_dev, nullptr, &s_ctx);
        if (SUCCEEDED(hr))
            fwprintf(stderr, L"[WINDOW] adapter: %ls (%llu MB)\n", best_desc.Description,
                     (unsigned long long)(best_desc.DedicatedVideoMemory >> 20));
        drop(best_ad);
    }
    if (FAILED(hr)) {
        if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT, &want, 1, D3D11_SDK_VERSION,
                                                 &sd, &s_chain, &s_dev, nullptr, &s_ctx)))
            return false;
    }
    /* Alt+Enter is toggle_fullscreen's, not DXGI's exclusive mode. */
    if (SUCCEEDED(s_chain->GetParent(IID_PPV_ARGS(&factory)))) {
        factory->MakeWindowAssociation(s_hwnd, DXGI_MWA_NO_ALT_ENTER);
        factory->Release();
    }
    return true;
}

/* The back buffer follows the window's size. */
static bool size_back_buffer(UINT w, UINT h)
{
    ID3D11Texture2D *back = nullptr;

    if (s_rtv && w == s_w && h == s_h)
        return true;
    s_ctx->OMSetRenderTargets(0, nullptr, nullptr);
    drop(s_rtv);
    if (FAILED(s_chain->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0))
        || FAILED(s_chain->GetBuffer(0, IID_PPV_ARGS(&back))))
        return false;
    const HRESULT hr = s_dev->CreateRenderTargetView(back, nullptr, &s_rtv);
    back->Release();
    s_w = w;
    s_h = h;
    return SUCCEEDED(hr);
}

static const char s_hlsl[] =
    "Texture2D t : register(t0); SamplerState s : register(s0);\n"
    "struct V { float4 p : SV_Position; float2 uv : TEXCOORD0; };\n"
    "V vs(uint i : SV_VertexID) { V o; float2 q = float2((i << 1) & 2, i & 2);\n"
    "  o.uv = q; o.p = float4(q * float2(2, -2) + float2(-1, 1), 0, 1); return o; }\n"
    "float4 ps(V i) : SV_Target { return float4(t.Sample(s, i.uv).rgb, 1); }\n";

static ID3DBlob *compile(const char *entry, const char *target)
{
    ID3DBlob *code = nullptr, *err = nullptr;
    D3DCompile(s_hlsl, sizeof s_hlsl - 1, "window", nullptr, nullptr, entry, target, 0, 0, &code, &err);
    drop(err);
    return code;
}

static bool ensure_frame_texture(UINT w, UINT h)
{
    if (s_frame && s_frame_w == w && s_frame_h == h)
        return true;
    drop(s_srv);
    drop(s_frame);
    s_frame_w = s_frame_h = 0;

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w;
    td.Height = h;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(s_dev->CreateTexture2D(&td, nullptr, &s_frame))
        || FAILED(s_dev->CreateShaderResourceView(s_frame, nullptr, &s_srv))) {
        drop(s_srv);
        drop(s_frame);
        return false;
    }
    s_frame_w = w;
    s_frame_h = h;
    return true;
}

static bool open_picture()
{
    D3D11_SAMPLER_DESC smp = {};
    ID3DBlob *vs = compile("vs", "vs_4_0"), *ps = compile("ps", "ps_4_0");

    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    smp.MaxLOD = D3D11_FLOAT32_MAX;
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    bool ok = SUCCEEDED(s_dev->CreateSamplerState(&smp, &s_samp[0]));
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    ok = ok && vs && ps
        && ensure_frame_texture(GAME_W, GAME_H)
        && SUCCEEDED(s_dev->CreateSamplerState(&smp, &s_samp[1]))
        && SUCCEEDED(s_dev->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &s_vs))
        && SUCCEEDED(s_dev->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &s_ps));
    drop(vs);
    drop(ps);
    return ok;
}

static void drop_shared()
{
    for (SharedSlot &s : s_shared) {
        drop(s.km);
        drop(s.srv);
        drop(s.tex);
        s.handle = 0;
    }
    s_shared_gen = 0;
}

static const SharedSlot *open_shared_slot(uintptr_t handle, uint64_t gen)
{
    if (!handle)
        return nullptr;
    if (gen != s_shared_gen) {
        drop_shared();
        s_shared_gen = gen;
    }
    SharedSlot *empty = nullptr;
    for (SharedSlot &s : s_shared) {
        if (s.handle == handle && s.srv)
            return &s;
        if (!s.handle && !empty)
            empty = &s;
    }
    if (!empty) {
        empty = &s_shared[0];
        drop(empty->km);
        drop(empty->srv);
        drop(empty->tex);
        empty->handle = 0;
    }
    if (FAILED(s_dev->OpenSharedResource((HANDLE)handle, __uuidof(ID3D11Texture2D), (void **)&empty->tex))
        || FAILED(s_dev->CreateShaderResourceView(empty->tex, nullptr, &empty->srv))) {
        drop(empty->srv);
        drop(empty->tex);
        return nullptr;
    }
    empty->tex->QueryInterface(__uuidof(IDXGIKeyedMutex), (void **)&empty->km);
    empty->handle = handle;
    return empty;
}

/* The game's picture, as large as fits at its target aspect ratio. */
static void draw_picture(const uint32_t *pixels, UINT w, UINT h, bool upload_pixels, const SharedSlot *shared)
{
    if (!w || !h)
        return;
    const float target_a = (w == GAME_W && h == GAME_H) ? s_active_aspect : ((float)w / (float)h);
    const float win_a = (float)s_w / (float)s_h;
    D3D11_VIEWPORT vp = {};

    if (win_a > target_a) {
        vp.Height = (float)s_h;
        vp.Width = vp.Height * target_a;
    } else {
        vp.Width = (float)s_w;
        vp.Height = vp.Width / target_a;
    }
    vp.TopLeftX = ((float)s_w - vp.Width) * 0.5f;
    vp.TopLeftY = ((float)s_h - vp.Height) * 0.5f;
    vp.MaxDepth = 1;

    if (shared && shared->srv) {
        bool locked = false;
        if (shared->km) {
            if (FAILED(shared->km->AcquireSync(0, 50)))
                return;
            locked = true;
        }
        ID3D11ShaderResourceView *no_srv = nullptr;
        s_ctx->ClearState();        /* nothing of the screens' drawing stays set */
        s_ctx->OMSetRenderTargets(1, &s_rtv, nullptr);
        s_ctx->RSSetViewports(1, &vp);
        s_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        s_ctx->VSSetShader(s_vs, nullptr, 0);
        s_ctx->PSSetShader(s_ps, nullptr, 0);
        s_ctx->PSSetShaderResources(0, 1, &shared->srv);
        s_ctx->PSSetSamplers(0, 1, &s_samp[(*setting_value(SET_FILTER) | 32) == 'p']);
        s_ctx->Draw(3, 0);
        s_ctx->PSSetShaderResources(0, 1, &no_srv);
        if (locked)
            shared->km->ReleaseSync(0);
        return;
    }

    const bool need_alloc = !s_frame || s_frame_w != w || s_frame_h != h;
    if (!ensure_frame_texture(w, h))
        return;
    s_ctx->ClearState();        /* nothing of the screens' drawing stays set */
    if (pixels && (upload_pixels || need_alloc))
        s_ctx->UpdateSubresource(s_frame, 0, nullptr, pixels, w * 4, 0);
    s_ctx->OMSetRenderTargets(1, &s_rtv, nullptr);
    s_ctx->RSSetViewports(1, &vp);
    s_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    s_ctx->VSSetShader(s_vs, nullptr, 0);
    s_ctx->PSSetShader(s_ps, nullptr, 0);
    s_ctx->PSSetShaderResources(0, 1, &s_srv);
    s_ctx->PSSetSamplers(0, 1, &s_samp[(*setting_value(SET_FILTER) | 32) == 'p']);
    s_ctx->Draw(3, 0);
}

/* ── Onscreen FPS HUD ──────────────────────────────────────── */

struct HudVert {
    float x, y, u, v;
    uint32_t col;
};

static uint32_t hud_rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    return ((uint32_t)a << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
}

static const char s_hud_hlsl[] =
    "Texture2D t : register(t0); SamplerState s : register(s0);\n"
    "struct VI { float2 p : POSITION; float2 uv : TEXCOORD0; float4 c : COLOR; };\n"
    "struct VO { float4 p : SV_Position; float2 uv : TEXCOORD0; float4 c : COLOR; };\n"
    "VO vs(VI i) { VO o; o.p = float4(i.p, 0, 1); o.uv = i.uv; o.c = i.c; return o; }\n"
    "float4 ps(VO i) : SV_Target {\n"
    "  if (i.uv.x < 0.0) return i.c;\n"
    "  return float4(i.c.rgb, i.c.a * t.Sample(s, i.uv).r);\n"
    "}\n";

static bool hud_init()
{
    if (s_hud_state != 0)
        return s_hud_state > 0;
    s_hud_state = -1;

    static const uint8_t font[16][8] = {
        {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* ' ' */
        {0x00,0x00,0x00,0x7E,0x7E,0x00,0x00,0x00}, /* '-' */
        {0x00,0x00,0x00,0x00,0x00,0x00,0x18,0x18}, /* '.' */
        {0x3C,0x66,0x6E,0x76,0x66,0x66,0x3C,0x00}, /* '0' */
        {0x18,0x38,0x18,0x18,0x18,0x18,0x7E,0x00}, /* '1' */
        {0x3C,0x66,0x06,0x1C,0x30,0x60,0x7E,0x00}, /* '2' */
        {0x3C,0x66,0x06,0x1C,0x06,0x66,0x3C,0x00}, /* '3' */
        {0x0C,0x1C,0x3C,0x6C,0x7E,0x0C,0x0C,0x00}, /* '4' */
        {0x7E,0x60,0x7C,0x06,0x06,0x66,0x3C,0x00}, /* '5' */
        {0x1C,0x30,0x60,0x7C,0x66,0x66,0x3C,0x00}, /* '6' */
        {0x7E,0x66,0x06,0x0C,0x18,0x18,0x18,0x00}, /* '7' */
        {0x3C,0x66,0x66,0x3C,0x66,0x66,0x3C,0x00}, /* '8' */
        {0x3C,0x66,0x66,0x3E,0x06,0x0C,0x38,0x00}, /* '9' */
        {0x7E,0x60,0x60,0x7C,0x60,0x60,0x60,0x00}, /* 'F' */
        {0x7C,0x66,0x66,0x7C,0x60,0x60,0x60,0x00}, /* 'P' */
        {0x3C,0x66,0x60,0x3C,0x06,0x66,0x3C,0x00}, /* 'S' */
    };
    uint8_t atlas[128 * 8] = {};
    for (int g = 0; g < 16; g++)
        for (int y = 0; y < 8; y++)
            for (int x = 0; x < 8; x++)
                if (font[g][y] & (0x80 >> x))
                    atlas[y * 128 + g * 8 + x] = 255;

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 128; td.Height = 8; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init = { atlas, 128, 0 };

    ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
    D3DCompile(s_hud_hlsl, sizeof s_hud_hlsl - 1, "hud", nullptr, nullptr, "vs", "vs_4_0", 0, 0, &vsb, &err);
    drop(err);
    D3DCompile(s_hud_hlsl, sizeof s_hud_hlsl - 1, "hud", nullptr, nullptr, "ps", "ps_4_0", 0, 0, &psb, &err);
    drop(err);

    D3D11_INPUT_ELEMENT_DESC il[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR",    0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = 256 * sizeof(HudVert);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    D3D11_BLEND_DESC bsd = {};
    bsd.RenderTarget[0].BlendEnable = TRUE;
    bsd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bsd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bsd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bsd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bsd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bsd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bsd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

    D3D11_RASTERIZER_DESC rsd = {};
    rsd.FillMode = D3D11_FILL_SOLID;
    rsd.CullMode = D3D11_CULL_NONE;
    rsd.DepthClipEnable = FALSE;

    D3D11_DEPTH_STENCIL_DESC dsd = {};
    dsd.DepthEnable = FALSE;

    if (vsb && psb
        && SUCCEEDED(s_dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &s_hud_vs))
        && SUCCEEDED(s_dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &s_hud_ps))
        && SUCCEEDED(s_dev->CreateInputLayout(il, 3, vsb->GetBufferPointer(), vsb->GetBufferSize(), &s_hud_il))
        && SUCCEEDED(s_dev->CreateBuffer(&bd, nullptr, &s_hud_vb))
        && SUCCEEDED(s_dev->CreateTexture2D(&td, &init, &s_hud_font))
        && SUCCEEDED(s_dev->CreateShaderResourceView(s_hud_font, nullptr, &s_hud_font_srv))
        && SUCCEEDED(s_dev->CreateBlendState(&bsd, &s_hud_bs))
        && SUCCEEDED(s_dev->CreateRasterizerState(&rsd, &s_hud_rs))
        && SUCCEEDED(s_dev->CreateDepthStencilState(&dsd, &s_hud_dss))) {
        s_hud_state = 1;
    }
    drop(vsb);
    drop(psb);
    return s_hud_state > 0;
}

static void drop_hud()
{
    drop(s_hud_dss);
    drop(s_hud_rs);
    drop(s_hud_bs);
    drop(s_hud_font_srv);
    drop(s_hud_font);
    drop(s_hud_vb);
    drop(s_hud_il);
    drop(s_hud_ps);
    drop(s_hud_vs);
    s_hud_state = 0;
}

static int hud_glyph(char c)
{
    if (c == '-') return 1;
    if (c == '.') return 2;
    if (c >= '0' && c <= '9') return 3 + (c - '0');
    if (c == 'F') return 13;
    if (c == 'P') return 14;
    if (c == 'S') return 15;
    return 0;
}

static void hud_quad(std::vector<HudVert> &v, float x0, float y0, float x1, float y1,
                     float u0, float v0, float u1, float v1, uint32_t col, float sw, float sh)
{
    const float nx0 = x0 / sw * 2.0f - 1.0f, ny0 = 1.0f - y0 / sh * 2.0f;
    const float nx1 = x1 / sw * 2.0f - 1.0f, ny1 = 1.0f - y1 / sh * 2.0f;
    v.push_back({ nx0, ny0, u0, v0, col });
    v.push_back({ nx1, ny0, u1, v0, col });
    v.push_back({ nx1, ny1, u1, v1, col });
    v.push_back({ nx0, ny0, u0, v0, col });
    v.push_back({ nx1, ny1, u1, v1, col });
    v.push_back({ nx0, ny1, u0, v1, col });
}

static void draw_fps_hud(float fps, bool have_stats, float warn_fps)
{
    if (!s_w || !s_h || !hud_init())
        return;

    char text[32];
    if (!have_stats || fps <= 0.0f)
        snprintf(text, sizeof text, "--.- FPS");
    else
        snprintf(text, sizeof text, "%.1f FPS", fps);

    const float dpi = s_hwnd ? (float)GetDpiForWindow(s_hwnd) / 96.0f : 1.0f;
    const int iscale = (int)std::lround(2.0f * dpi);
    const float scale = (float)(iscale > 1 ? iscale : 1);
    const float cw = 8.0f * scale, ch = 8.0f * scale;
    const int len = (int)strlen(text);
    const float pad_x = 8.0f * dpi, pad_y = 6.0f * dpi, accent_w = 3.0f * dpi;
    const float x = 14.0f * dpi, y = 14.0f * dpi;
    const float bw = accent_w + pad_x * 2.0f + (float)len * cw;
    const float bh = pad_y * 2.0f + ch;

    const uint32_t bg_col = hud_rgba(4, 16, 31, 200);
    const uint32_t acc_col = hud_rgba(33, 182, 232, 255);
    const uint32_t txt_col = (!have_stats || fps <= 0.0f || fps >= warn_fps)
        ? hud_rgba(216, 244, 255, 255)
        : (fps >= 20.0f ? hud_rgba(255, 179, 71, 255) : hud_rgba(255, 107, 107, 255));

    std::vector<HudVert> verts;
    verts.reserve((size_t)(2 + len) * 6);
    hud_quad(verts, x, y, x + bw, y + bh, -1.0f, 0.0f, -1.0f, 0.0f, bg_col, (float)s_w, (float)s_h);
    hud_quad(verts, x, y, x + accent_w, y + bh, -1.0f, 0.0f, -1.0f, 0.0f, acc_col, (float)s_w, (float)s_h);

    float tx = x + accent_w + pad_x;
    const float ty = y + pad_y;
    for (int i = 0; i < len; i++) {
        const int g = hud_glyph(text[i]);
        if (g > 0) {
            const float u0 = (float)(g * 8) / 128.0f;
            const float u1 = (float)(g * 8 + 8) / 128.0f;
            hud_quad(verts, tx, ty, tx + cw, ty + ch, u0, 0.0f, u1, 1.0f, txt_col, (float)s_w, (float)s_h);
        }
        tx += cw;
    }

    D3D11_MAPPED_SUBRESOURCE m;
    if (verts.size() > 256 || FAILED(s_ctx->Map(s_hud_vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return;
    memcpy(m.pData, verts.data(), verts.size() * sizeof(HudVert));
    s_ctx->Unmap(s_hud_vb, 0);

    D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)s_w, (float)s_h, 0.0f, 1.0f };
    UINT stride = sizeof(HudVert), off = 0;
    s_ctx->ClearState();
    s_ctx->OMSetRenderTargets(1, &s_rtv, nullptr);
    s_ctx->OMSetBlendState(s_hud_bs, nullptr, 0xFFFFFFFFu);
    s_ctx->OMSetDepthStencilState(s_hud_dss, 0);
    s_ctx->RSSetViewports(1, &vp);
    s_ctx->RSSetState(s_hud_rs);
    s_ctx->IASetInputLayout(s_hud_il);
    s_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    s_ctx->IASetVertexBuffers(0, 1, &s_hud_vb, &stride, &off);
    s_ctx->VSSetShader(s_hud_vs, nullptr, 0);
    s_ctx->PSSetShader(s_hud_ps, nullptr, 0);
    s_ctx->PSSetShaderResources(0, 1, &s_hud_font_srv);
    s_ctx->PSSetSamplers(0, 1, &s_samp[1]);
    s_ctx->Draw((UINT)verts.size(), 0);
}

static void apply_resolution(UINT cw, UINT ch)
{
    if (!s_game)
        return;

    static const bool env_size = getenv("RECOMP_GPUBE_SIZE") != nullptr;
    static std::string last_scale_setting;
    static std::string last_aspect_setting;
    static uint32_t sent_w, sent_h;
    static float sent_aspect;

    const char *scale_val = setting_value(SET_INTERNAL_SCALE);
    const char *aspect_val = setting_value(SET_ASPECT_RATIO);
    const bool scale_changed = !last_scale_setting.empty() && last_scale_setting != scale_val;
    const bool aspect_changed = !last_aspect_setting.empty() && last_aspect_setting != aspect_val;
    const bool match_window_scale = _stricmp(scale_val, "window") == 0;
    const bool match_window_aspect = _stricmp(aspect_val, "window") == 0;

    if (s_resizing && (match_window_scale || match_window_aspect)
        && !scale_changed && !aspect_changed && sent_w != 0)
        return;

    const float aspect = desired_aspect(cw, ch);
    s_active_aspect = aspect;
    if (s_game->set_aspect && fabsf(aspect - sent_aspect) > 0.0005f) {
        sent_aspect = aspect;
        s_game->set_aspect(aspect);
    }

    last_aspect_setting = aspect_val;

    if (!s_game->set_resolution) {
        last_scale_setting = scale_val;
        return;
    }
    if (env_size && !scale_changed && !aspect_changed && sent_w == 0) {
        last_scale_setting = scale_val;
        return;
    }

    uint32_t w = GAME_W, h = GAME_H;
    if (match_window_scale) {
        if (!cw || !ch)
            return;
        const float win_a = (float)cw / (float)ch;
        const float fit_h = (win_a > aspect) ? (float)ch : ((float)cw / aspect);
        float s = fit_h / (float)GAME_H;
        if (s < 1.0f) s = 1.0f;
        if (s > 6.0f) s = 6.0f;
        h = (uint32_t)std::lround((float)GAME_H * s);
        w = (uint32_t)std::lround((float)h * aspect);
    } else {
        int n = atoi(scale_val);
        if (n < 1 || n > 8)
            n = 1;
        h = GAME_H * (uint32_t)n;
        w = (uint32_t)std::lround((float)h * aspect);
    }

    last_scale_setting = scale_val;
    if (w != sent_w || h != sent_h) {
        sent_w = w;
        sent_h = h;
        s_game->set_resolution(w, h);
    }
}

/* The back buffer as a 32-bit BMP. */
static bool save_shot(const wchar_t *path)
{
    ID3D11Texture2D *back = nullptr, *copy = nullptr;
    D3D11_TEXTURE2D_DESC td;
    D3D11_MAPPED_SUBRESOURCE map;
    bool ok = false;

    if (FAILED(s_chain->GetBuffer(0, IID_PPV_ARGS(&back))))
        return false;
    back->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (SUCCEEDED(s_dev->CreateTexture2D(&td, nullptr, &copy))) {
        s_ctx->CopyResource(copy, back);
        if (SUCCEEDED(s_ctx->Map(copy, 0, D3D11_MAP_READ, 0, &map))) {
            BITMAPFILEHEADER fh = {};
            BITMAPINFOHEADER ih = {};
            ih.biSize = sizeof ih;
            ih.biWidth = (LONG)td.Width;
            ih.biHeight = -(LONG)td.Height;
            ih.biPlanes = 1;
            ih.biBitCount = 32;
            fh.bfType = 0x4D42;
            fh.bfOffBits = sizeof fh + sizeof ih;
            fh.bfSize = fh.bfOffBits + td.Width * td.Height * 4;
            if (FILE *f = _wfopen(path, L"wb")) {
                ok = fwrite(&fh, sizeof fh, 1, f) == 1 && fwrite(&ih, sizeof ih, 1, f) == 1;
                for (UINT y = 0; ok && y < td.Height; y++)
                    ok = fwrite((const uint8_t *)map.pData + (size_t)y * map.RowPitch, 4, td.Width, f) == td.Width;
                ok = fclose(f) == 0 && ok;
            }
            s_ctx->Unmap(copy, 0);
        }
        copy->Release();
    }
    back->Release();
    return ok;
}

/* ── Main loop ─────────────────────────────────────────────── */

static DWORD WINAPI game_thread(LPVOID)
{
    return (DWORD)s_game->run();
}

static bool start_game()
{
    if (!s_game || !s_game->run) {
        frontend_status("There is no game in this program");
        return true;
    }
    frontend_status("Starting...");
    settings_export();
    if (s_game->set_interp)
        s_game->set_interp(desired_interp_fps() != 30 ? 1 : 0);
    if (s_hwnd) {
        RECT c = {};
        GetClientRect(s_hwnd, &c);
        apply_resolution((UINT)c.right, (UINT)c.bottom);
    }
    /* Recompiled code recurses on the native stack; the SDK's SDL window gives
     * the game 64 MB too. */
    s_thread = CreateThread(nullptr, 64u << 20, game_thread, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    return s_thread != nullptr;
}

int window_main(const WindowGame *game, const WindowOptions *o)
{
    std::vector<uint32_t> pixels(GAME_W * GAME_H);
    uint32_t pic_w = GAME_W, pic_h = GAME_H;
    const float no_colour[4] = { 0, 0, 0, 1 };
    DWORD titled = 0;
    int frames = 0, rc = 0;
    bool blocked = false;
    LARGE_INTEGER qpc_freq = {}, next_present_qpc = {}, fps_qpc0 = {};
    int fps_frames = 0;
    float out_fps = 0.0f;

    QueryPerformanceFrequency(&qpc_freq);
    timeBeginPeriod(1);

    s_game = game;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (!open_window(o)) {
        timeEndPeriod(1);
        return fail(L"Could not open a window.");
    }
    if (!open_device() || !open_picture()) {
        timeEndPeriod(1);
        return fail(L"Could not start Direct3D 11. The game needs a graphics card that supports it.");
    }
    frontend_rooms(game ? game->rooms : nullptr);
    if (!frontend_init(s_hwnd, s_dev, o->setup != 0)) {
        timeEndPeriod(1);
        return fail(L"Could not load the screens from the \"ui\" folder beside the program.");
    }
    s_ready = true;
    if (o->setup_iso)
        setup_start(o->setup_iso);
    if (!o->shot)
        ShowWindow(s_hwnd, SW_SHOW);
    if (!o->shot) {
        apply_settings();
        RECT init_c = {};
        GetClientRect(s_hwnd, &init_c);
        apply_resolution((UINT)init_c.right, (UINT)init_c.bottom);
    }
    const bool asking = game && !o->shot && !o->setup && frontend_sync(o->skip_launch != 0);
    if (o->skip_launch && !asking && !start_game())
        return fail(L"Could not start the game.");

    while (s_running) {
        MSG msg;
        RECT c;

        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (s_thread && WaitForSingleObject(s_thread, 0) == WAIT_OBJECT_0) {
            DWORD code = 1;
            GetExitCodeThread(s_thread, &code);
            rc = (int)code;
            s_thread = nullptr;
            break;
        }
        const bool held = GetForegroundWindow() == s_hwnd && frontend_poll_pads();
        switch (frontend_action()) {
        case FRONTEND_PLAY:
            if (!s_thread && !start_game()) {
                rc = fail(L"Could not start the game.");
                s_running = false;
            }
            break;
        case FRONTEND_QUIT:
            ask_close();
            break;
        default:
            break;
        }
        if (s_close_asked && (!s_game->saving() || GetTickCount() - s_close_asked >= CLOSE_WAIT_MS))
            s_running = false;
        if (!s_running)
            break;
        if (!o->shot)
            apply_settings();

        uint32_t fw = 0, fh = 0;
        const SharedSlot *active_shared = nullptr;
        bool upload_pixels = false;
        uintptr_t sh_handle = 0;
        uint32_t sh_w = 0, sh_h = 0;
        uint64_t sh_gen = 0;
        const int target_fps = desired_interp_fps();
        const bool interp_on = (target_fps != 30);
        bool used_interp = false;
        if (s_thread && interp_on && s_game->render_interp
            && s_game->render_interp(&sh_handle, &sh_w, &sh_h, &sh_gen)) {
            active_shared = open_shared_slot(sh_handle, sh_gen);
            if (active_shared) {
                pic_w = sh_w;
                pic_h = sh_h;
                used_interp = true;
            } else if (s_game->disable_shared) {
                s_game->disable_shared();
            }
        }
        if (s_thread && !active_shared && s_game->acquire_shared
            && s_game->acquire_shared(&sh_handle, &sh_w, &sh_h, &sh_gen)) {
            active_shared = open_shared_slot(sh_handle, sh_gen);
            if (active_shared) {
                pic_w = sh_w;
                pic_h = sh_h;
            } else if (s_game->disable_shared) {
                s_game->disable_shared();
            }
        }
        int copied = 0;
        if (!active_shared && s_thread) {
            copied = s_game->copy_frame(pixels.data(), (uint32_t)pixels.size(), &fw, &fh);
            if (copied < 0 && fw && fh) {
                pixels.resize((size_t)fw * fh);
                copied = s_game->copy_frame(pixels.data(), (uint32_t)pixels.size(), &fw, &fh);
            }
            if (copied > 0) {
                pic_w = fw;
                pic_h = fh;
                upload_pixels = (copied == 1);
                if (pixels.capacity() > (size_t)fw * fh * 2 && pixels.capacity() > (size_t)GAME_W * GAME_H * 4) {
                    pixels.resize((size_t)fw * fh);
                    pixels.shrink_to_fit();
                }
            }
        }
        const bool picture = active_shared != nullptr || copied > 0;
        if (picture && !s_playing) {
            s_playing = true;
            frontend_in_game();
        }
        /* After a screen closes the game waits for the pads to be let go, so it
         * doesn't see the button that closed it. */
        const bool block = frontend_visible() || (blocked && held);
        if (s_thread && block != blocked) {
            s_game->block_input(block);
            blocked = block;
        }
        if (s_playing && s_game->pause)
            frontend_paused(s_game->pause(frontend_visible() && setting_on(SET_MENU_PAUSE)) != 0);
        if (s_playing && s_game->in_session)
            frontend_in_session(s_game->in_session() != 0);
        if (s_thread && !s_close_asked && GetTickCount() - titled >= 1000) {
            wchar_t title[128];
            s_game->title(title, 128);
            SetWindowTextW(s_hwnd, title);
            titled = GetTickCount();
        }

        GetClientRect(s_hwnd, &c);
        if (c.right <= 0 || c.bottom <= 0) {            /* minimised */
            Sleep(16);
            continue;
        }
        if (!o->shot)
            apply_resolution((UINT)c.right, (UINT)c.bottom);
        if (!size_back_buffer((UINT)c.right, (UINT)c.bottom)) {
            rc = fail(L"Direct3D 11 stopped working.");
            break;
        }
        s_ctx->ClearRenderTargetView(s_rtv, no_colour);
        if (s_playing)
            draw_picture(pixels.data(), pic_w, pic_h, upload_pixels, active_shared);
        if (frontend_visible())
            frontend_draw(s_rtv, c.right, c.bottom);
        if (s_playing) {
            LARGE_INTEGER now_qpc;
            QueryPerformanceCounter(&now_qpc);
            fps_frames++;
            if (!fps_qpc0.QuadPart) {
                fps_qpc0 = now_qpc;
                fps_frames = 0;
            } else {
                const double dt = (double)(now_qpc.QuadPart - fps_qpc0.QuadPart) / (double)qpc_freq.QuadPart;
                if (dt >= 0.4) {
                    out_fps = (float)((double)fps_frames / dt);
                    fps_qpc0 = now_qpc;
                    fps_frames = 0;
                }
            }
        }
        if (s_playing && setting_on(SET_SHOW_FPS)) {
            if (used_interp) {
                const float exp_fps = target_fps > 0 ? (float)target_fps : (float)monitor_refresh_hz();
                draw_fps_hud(out_fps, out_fps > 0.0f, exp_fps * 0.9f);
            } else {
                float fps = 0.0f;
                uint32_t draws = 0;
                bool have_stats = s_game && s_game->stats && s_game->stats(&fps, &draws) != 0;
                draw_fps_hud(fps, have_stats, 29.0f);
            }
        }

        /* Half a second in, the opening transition has finished. */
        if (o->shot && ++frames == 30) {
            if (!save_shot(o->shot))
                rc = fail(L"Could not save the picture.");
            break;
        }
        /* Present returns at once without vsync, or when nothing is visible. */
        const bool vsync = !o->shot && setting_on(SET_VSYNC);
        const HRESULT phr = s_chain->Present(vsync ? 1 : 0, 0);
        if (!interp_on) {
            next_present_qpc.QuadPart = 0;
            if (phr != S_OK || !vsync)
                Sleep(16);
        } else {
            int cap_fps = target_fps;
            if (cap_fps == 0 && !vsync)
                cap_fps = monitor_refresh_hz();
            if (cap_fps > 0) {
                const LONGLONG step = qpc_freq.QuadPart / cap_fps;
                LARGE_INTEGER now;
                QueryPerformanceCounter(&now);
                if (!next_present_qpc.QuadPart || now.QuadPart - next_present_qpc.QuadPart > step * 2)
                    next_present_qpc.QuadPart = now.QuadPart + step;
                else
                    next_present_qpc.QuadPart += step;
                for (;;) {
                    QueryPerformanceCounter(&now);
                    const LONGLONG rem = next_present_qpc.QuadPart - now.QuadPart;
                    if (rem <= 0)
                        break;
                    const double rem_ms = (double)rem * 1000.0 / (double)qpc_freq.QuadPart;
                    if (rem_ms > 2.0)
                        Sleep((DWORD)(rem_ms - 1.5));
                    else
                        YieldProcessor();
                }
            } else if (phr != S_OK) {
                Sleep(8);
            }
        }
    }

    timeEndPeriod(1);
    sync_end(s_thread ? s_game->saving : nullptr);

    if (s_thread) {
        /* TerminateProcess, not a return: the game's threads are still running,
         * and an orderly exit can wait on a lock one of them held. */
        s_game->closing();
        fflush(stdout);
        fflush(stderr);
        TerminateProcess(GetCurrentProcess(), (UINT)rc);
    }
    s_ready = false;
    frontend_shutdown();
    drop_hud();
    drop_shared();
    drop(s_ps);
    drop(s_vs);
    drop(s_samp[0]);
    drop(s_samp[1]);
    drop(s_srv);
    drop(s_frame);
    drop(s_rtv);
    drop(s_chain);
    drop(s_ctx);
    drop(s_dev);
    DestroyWindow(s_hwnd);
    return rc;
}
