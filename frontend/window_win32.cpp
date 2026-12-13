/* The window, its D3D11 swap chain and the game's picture in it.
 *
 * Opened before the game starts and kept until the end. Window sizes,
 * letterboxing and borderless fullscreen are as in the SDK's own window
 * (sdk/src/video/fb_present.c, gpu_present.c), which this replaces. */
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <vector>

#include "frontend.h"
#include "window.h"

static const WindowGame *s_game;
static HWND s_hwnd;
static bool s_running = true;
static HANDLE s_thread;         /* the game, once it has been started */
static bool s_playing;          /* it has shown a picture: the screens are gone */

static ID3D11Device *s_dev;
static ID3D11DeviceContext *s_ctx;
static IDXGISwapChain *s_chain;
static ID3D11RenderTargetView *s_rtv;
static UINT s_w, s_h;           /* back buffer */

static ID3D11Texture2D *s_frame;
static ID3D11ShaderResourceView *s_srv;
static ID3D11SamplerState *s_samp;
static ID3D11VertexShader *s_vs;
static ID3D11PixelShader *s_ps;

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

static void toggle_fullscreen(HWND h)
{
    static bool full;
    static RECT saved;
    static LONG_PTR style;

    if (!full) {
        MONITORINFO mi = {};
        mi.cbSize = sizeof mi;
        if (!GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi))
            return;
        GetWindowRect(h, &saved);
        style = GetWindowLongPtrW(h, GWL_STYLE);
        SetWindowLongPtrW(h, GWL_STYLE, (style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
        SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {
        SetWindowLongPtrW(h, GWL_STYLE, style);
        SetWindowPos(h, nullptr, saved.left, saved.top, saved.right - saved.left, saved.bottom - saved.top,
                     SWP_FRAMECHANGED | SWP_NOZORDER | SWP_SHOWWINDOW);
    }
    full = !full;
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    LRESULT result = 0;

    switch (m) {
    case WM_CLOSE:
    case WM_DESTROY:
        s_running = false;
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
                toggle_fullscreen(h);
            return 0;
        }
        break;
    case WM_KEYDOWN:
        if (w == VK_F11) {
            if (!(l & (1 << 30)))
                toggle_fullscreen(h);
            return 0;
        }
        break;
    }
    if (s_thread) {
        if (s_game->input(h, m, w, l, &result))
            return result;
    } else if (frontend_message(h, m, w, l)) {
        return 0;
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
    RECT r, work = { 0, 0, 1920, 1080 };
    WNDCLASSW wc = {};
    int scale = o->scale;

    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"PsoWindow";
    RegisterClassW(&wc);

    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    for (;; scale--) {
        r = { 0, 0, MulDiv(GAME_W * scale, dpi, 96), MulDiv(GAME_H * scale, dpi, 96) };
        AdjustWindowRectExForDpi(&r, style, FALSE, 0, dpi);
        if (scale <= 1 || hidden
            || (r.right - r.left <= work.right - work.left && r.bottom - r.top <= work.bottom - work.top))
            break;
    }
    const int w = r.right - r.left, h = r.bottom - r.top;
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

static bool open_picture(bool sharp)
{
    D3D11_TEXTURE2D_DESC td = {};
    D3D11_SAMPLER_DESC smp = {};
    ID3DBlob *vs = compile("vs", "vs_4_0"), *ps = compile("ps", "ps_4_0");

    td.Width = GAME_W;
    td.Height = GAME_H;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    smp.Filter = sharp ? D3D11_FILTER_MIN_MAG_MIP_POINT : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    smp.MaxLOD = D3D11_FLOAT32_MAX;
    const bool ok = vs && ps
        && SUCCEEDED(s_dev->CreateTexture2D(&td, nullptr, &s_frame))
        && SUCCEEDED(s_dev->CreateShaderResourceView(s_frame, nullptr, &s_srv))
        && SUCCEEDED(s_dev->CreateSamplerState(&smp, &s_samp))
        && SUCCEEDED(s_dev->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &s_vs))
        && SUCCEEDED(s_dev->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &s_ps));
    drop(vs);
    drop(ps);
    return ok;
}

/* The game's picture, as large as fits without changing its shape. */
static void draw_picture(const uint32_t *pixels)
{
    const float sx = (float)s_w / GAME_W, sy = (float)s_h / GAME_H, s = sx < sy ? sx : sy;
    D3D11_VIEWPORT vp = {};

    vp.Width = GAME_W * s;
    vp.Height = GAME_H * s;
    vp.TopLeftX = ((float)s_w - vp.Width) * 0.5f;
    vp.TopLeftY = ((float)s_h - vp.Height) * 0.5f;
    vp.MaxDepth = 1;
    s_ctx->ClearState();        /* nothing of the screens' drawing stays set */
    s_ctx->UpdateSubresource(s_frame, 0, nullptr, pixels, GAME_W * 4, 0);
    s_ctx->OMSetRenderTargets(1, &s_rtv, nullptr);
    s_ctx->RSSetViewports(1, &vp);
    s_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    s_ctx->VSSetShader(s_vs, nullptr, 0);
    s_ctx->PSSetShader(s_ps, nullptr, 0);
    s_ctx->PSSetShaderResources(0, 1, &s_srv);
    s_ctx->PSSetSamplers(0, 1, &s_samp);
    s_ctx->Draw(3, 0);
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
    /* Recompiled code recurses on the native stack; the SDK's SDL window gives
     * the game 64 MB too. */
    s_thread = CreateThread(nullptr, 64u << 20, game_thread, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    return s_thread != nullptr;
}

int window_main(const WindowGame *game, const WindowOptions *o)
{
    std::vector<uint32_t> pixels(GAME_W * GAME_H);
    const float no_colour[4] = { 0, 0, 0, 1 };
    DWORD titled = 0;
    int frames = 0, rc = 0;

    s_game = game;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (!open_window(o))
        return fail(L"Could not open a window.");
    if (!open_device() || !open_picture(o->sharp != 0))
        return fail(L"Could not start Direct3D 11. The game needs a graphics card that supports it.");
    if (!frontend_init(s_hwnd, s_dev))
        return fail(L"Could not load the launch screen from the \"ui\" folder beside the program.");
    if (!o->shot) {
        ShowWindow(s_hwnd, SW_SHOW);
        if (o->fullscreen)
            toggle_fullscreen(s_hwnd);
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
        if (!s_thread) {
            if (GetForegroundWindow() == s_hwnd)
                frontend_poll_pads();
            switch (frontend_action()) {
            case FRONTEND_PLAY:
                if (!start_game()) {
                    rc = fail(L"Could not start the game.");
                    s_running = false;
                }
                break;
            case FRONTEND_QUIT:
                s_running = false;
                break;
            default:
                break;
            }
        }
        if (!s_running)
            break;

        const bool picture = s_thread && s_game->copy_frame(pixels.data());
        if (picture && !s_playing) {
            s_playing = true;
            frontend_shutdown();
        }
        if (s_thread && GetTickCount() - titled >= 1000) {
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
        if (!size_back_buffer((UINT)c.right, (UINT)c.bottom)) {
            rc = fail(L"Direct3D 11 stopped working.");
            break;
        }
        s_ctx->ClearRenderTargetView(s_rtv, no_colour);
        if (s_playing)
            draw_picture(pixels.data());
        else
            frontend_draw(s_rtv, c.right, c.bottom, o->shot ? 1.0f : (float)GetDpiForWindow(s_hwnd) / 96.0f);

        /* Half a second in, the opening transition has finished. */
        if (o->shot && ++frames == 30) {
            if (!save_shot(o->shot))
                rc = fail(L"Could not save the picture.");
            break;
        }
        /* Present returns at once without vsync, or when nothing is visible. */
        if (s_chain->Present(o->vsync ? 1 : 0, 0) != S_OK || !o->vsync || o->shot)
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
    frontend_shutdown();
    drop(s_ps);
    drop(s_vs);
    drop(s_samp);
    drop(s_srv);
    drop(s_frame);
    drop(s_rtv);
    drop(s_chain);
    drop(s_ctx);
    drop(s_dev);
    DestroyWindow(s_hwnd);
    return rc;
}
