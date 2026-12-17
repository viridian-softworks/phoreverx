/* The window, its D3D11 swap chain and the game's picture in it.
 *
 * Opened before the game starts and kept until the end. Window sizes,
 * letterboxing and borderless fullscreen are as in the SDK's own window
 * (sdk/src/video/fb_present.c, gpu_present.c), which this replaces. */
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "frontend.h"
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

/* Makes the window follow its settings. Cheap when nothing changed. */
static void apply_settings()
{
    static bool full;
    static int scale;           /* as last applied; the player may resize it */
    static bool aspect_init;
    static float applied_fixed_aspect;
    static RECT windowed;
    MONITORINFO mi = {};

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
        if (w == VK_ESCAPE && s_playing && !frontend_visible()) {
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

    sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 1;
    sd.OutputWindow = s_hwnd;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                             D3D11_CREATE_DEVICE_BGRA_SUPPORT, &want, 1, D3D11_SDK_VERSION,
                                             &sd, &s_chain, &s_dev, nullptr, &s_ctx)))
        return false;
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

/* The game's picture, as large as fits at its target aspect ratio. */
static void draw_picture(const uint32_t *pixels, UINT w, UINT h)
{
    if (!w || !h || !ensure_frame_texture(w, h))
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
    s_ctx->ClearState();        /* nothing of the screens' drawing stays set */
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

    s_game = game;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (!open_window(o))
        return fail(L"Could not open a window.");
    if (!open_device() || !open_picture())
        return fail(L"Could not start Direct3D 11. The game needs a graphics card that supports it.");
    if (!frontend_init(s_hwnd, s_dev, o->setup != 0))
        return fail(L"Could not load the screens from the \"ui\" folder beside the program.");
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
    if (o->skip_launch && !start_game())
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
        int copied = s_thread ? s_game->copy_frame(pixels.data(), (uint32_t)pixels.size(), &fw, &fh) : 0;
        if (copied < 0 && fw && fh) {
            pixels.resize((size_t)fw * fh);
            copied = s_game->copy_frame(pixels.data(), (uint32_t)pixels.size(), &fw, &fh);
        }
        const bool picture = copied > 0;
        if (picture) {
            pic_w = fw;
            pic_h = fh;
            if (pixels.capacity() > (size_t)fw * fh * 2 && pixels.capacity() > (size_t)GAME_W * GAME_H * 4) {
                pixels.resize((size_t)fw * fh);
                pixels.shrink_to_fit();
            }
        }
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
            draw_picture(pixels.data(), pic_w, pic_h);
        if (frontend_visible())
            frontend_draw(s_rtv, c.right, c.bottom);

        /* Half a second in, the opening transition has finished. */
        if (o->shot && ++frames == 30) {
            if (!save_shot(o->shot))
                rc = fail(L"Could not save the picture.");
            break;
        }
        /* Present returns at once without vsync, or when nothing is visible. */
        const bool vsync = !o->shot && setting_on(SET_VSYNC);
        if (s_chain->Present(vsync ? 1 : 0, 0) != S_OK || !vsync)
            Sleep(16);
    }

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
