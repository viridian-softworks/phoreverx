/* Shows the launch screen in a window of its own, to prove that RmlUi builds
 * and draws through D3D11 with each compiler. No game code.
 *
 *     frontend_test                  arrows or D-pad, Enter or A, Esc or B quits
 *     frontend_test --shot out.bmp   draw without showing the window, save the
 *                                    picture and quit; 0 when it worked
 */
#include "RmlUi_Include_Windows.h"
#include <RmlUi/Core.h>
#include "RmlUi_Platform_Win32.h"
#include "RmlUi_Renderer_DX11.h"
#include <xinput.h>
#include <shellapi.h>
#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>

static Rml::Context *s_context;
static TextInputMethodEditor_Win32 *s_ime;
static bool s_running = true;

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_DESTROY) {
        s_running = false;
        return 0;
    }
    if (m == WM_KEYDOWN && w == VK_ESCAPE) {
        s_running = false;
        return 0;
    }
    if (m == WM_DPICHANGED) {
        const RECT *r = (const RECT *)l;
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    if (s_context && !RmlWin32::WindowProcedure(s_context, *s_ime, h, m, w, l))
        return 0;
    return DefWindowProcW(h, m, w, l);
}

/* The pad's D-pad, A and B as the keys RmlUi navigates with. */
static void poll_pad()
{
    static WORD last;
    static const struct { WORD button; Rml::Input::KeyIdentifier key; } map[] = {
        { XINPUT_GAMEPAD_DPAD_UP,   Rml::Input::KI_UP },
        { XINPUT_GAMEPAD_DPAD_DOWN, Rml::Input::KI_DOWN },
        { XINPUT_GAMEPAD_A,         Rml::Input::KI_RETURN },
    };
    XINPUT_STATE st = {};
    if (XInputGetState(0, &st) != ERROR_SUCCESS)
        st.Gamepad.wButtons = 0;
    WORD now = st.Gamepad.wButtons, pressed = now & ~last, released = last & ~now;
    last = now;
    for (const auto &m : map) {
        if (pressed & m.button)
            s_context->ProcessKeyDown(m.key, 0);
        if (released & m.button)
            s_context->ProcessKeyUp(m.key, 0);
    }
    if (pressed & XINPUT_GAMEPAD_B)
        s_running = false;
}

class MenuListener : public Rml::EventListener {
    void ProcessEvent(Rml::Event &event) override
    {
        const Rml::String &id = event.GetTargetElement()->GetId();
        if (id == "quit")
            s_running = false;
        else if (Rml::Element *status = event.GetCurrentElement()->GetOwnerDocument()->GetElementById("status"))
            status->SetInnerRML(id + " pressed");
    }
};

/* The back buffer as a 32-bit BMP. */
static bool save_shot(ID3D11Device *dev, ID3D11DeviceContext *ctx, IDXGISwapChain *chain, const wchar_t *path)
{
    ID3D11Texture2D *back = nullptr, *copy = nullptr;
    D3D11_TEXTURE2D_DESC td;
    D3D11_MAPPED_SUBRESOURCE map;
    bool ok = false;

    if (FAILED(chain->GetBuffer(0, IID_PPV_ARGS(&back))))
        return false;
    back->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &copy))) {
        ctx->CopyResource(copy, back);
        if (SUCCEEDED(ctx->Map(copy, 0, D3D11_MAP_READ, 0, &map))) {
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
            ctx->Unmap(copy, 0);
        }
        copy->Release();
    }
    back->Release();
    return ok;
}

static int fail(const wchar_t *what, bool quiet)
{
    fwprintf(stderr, L"frontend_test: %ls\n", what);
    if (!quiet)
        MessageBoxW(nullptr, what, L"PSO frontend test", MB_ICONERROR);
    return 1;
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR, int)
{
    std::wstring shot;
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc == 3 && !wcscmp(argv[1], L"--shot")) {
        wchar_t full[MAX_PATH];
        if (GetFullPathNameW(argv[2], MAX_PATH, full, nullptr))
            shot = full;
    }
    LocalFree(argv);
    const bool hidden = !shot.empty();

    /* The screens are found beside the exe. */
    wchar_t dir[MAX_PATH];
    GetModuleFileNameW(nullptr, dir, MAX_PATH);
    *wcsrchr(dir, L'\\') = 0;
    SetCurrentDirectoryW(dir);

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSW wc = {};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"PsoFrontendTest";
    RegisterClassW(&wc);
    /* --shot draws at 96 dpi whatever the monitor's, so its pictures compare. */
    const UINT dpi = hidden ? 96 : GetDpiForSystem();
    RECT r = { 0, 0, MulDiv(1280, dpi, 96), MulDiv(960, dpi, 96) };
    AdjustWindowRectExForDpi(&r, hidden ? WS_POPUP : WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"PSO frontend test",
                                hidden ? WS_POPUP : WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                                r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    if (!hwnd)
        return fail(L"no window", hidden);

    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    IDXGISwapChain *chain = nullptr;
    ID3D11RenderTargetView *rtv = nullptr;
    const D3D_FEATURE_LEVEL want = D3D_FEATURE_LEVEL_11_0;
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 1;
    sd.OutputWindow = hwnd;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                             D3D11_CREATE_DEVICE_BGRA_SUPPORT, &want, 1, D3D11_SDK_VERSION,
                                             &sd, &chain, &dev, nullptr, &ctx)))
        return fail(L"no D3D11 device", hidden);

    int rc = 0;
    {
        SystemInterface_Win32 system;
        RenderInterface_DX11 render(dev);
        TextInputMethodEditor_Win32 ime;
        MenuListener listener;
        Rml::ElementDocument *doc = nullptr;
        UINT width = 0, height = 0;
        int frames = 0;

        system.SetWindow(hwnd);
        Rml::SetSystemInterface(&system);
        Rml::SetRenderInterface(&render);
        Rml::SetTextInputHandler(&ime);
        Rml::Initialise();
        s_ime = &ime;

        const bool fonts = Rml::LoadFontFace("ui/LatoLatin-Regular.ttf")
                           && Rml::LoadFontFace("ui/LatoLatin-Bold.ttf");
        s_context = Rml::CreateContext("main", Rml::Vector2i(1, 1));
        if (fonts && s_context)
            doc = s_context->LoadDocument("ui/launch.rml");
        if (!doc) {
            rc = fail(L"could not load the screen or its fonts from ui\\", hidden);
            s_running = false;
        } else {
            doc->GetElementById("menu")->AddEventListener(Rml::EventId::Click, &listener);
            doc->Show();
            if (!hidden)
                ShowWindow(hwnd, SW_SHOW);
        }

        while (s_running) {
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (!s_running)
                break;
            RECT c;
            GetClientRect(hwnd, &c);
            if (c.right <= 0 || c.bottom <= 0) {        /* minimised */
                Sleep(16);
                continue;
            }
            if (!rtv || (UINT)c.right != width || (UINT)c.bottom != height) {
                ID3D11Texture2D *back = nullptr;
                width = (UINT)c.right;
                height = (UINT)c.bottom;
                ctx->OMSetRenderTargets(0, nullptr, nullptr);
                if (rtv)
                    rtv->Release();
                rtv = nullptr;
                if (FAILED(chain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0))
                    || FAILED(chain->GetBuffer(0, IID_PPV_ARGS(&back)))
                    || FAILED(dev->CreateRenderTargetView(back, nullptr, &rtv))) {
                    rc = fail(L"could not size the swap chain", hidden);
                    break;
                }
                back->Release();
                render.SetViewport((int)width, (int)height);
                s_context->SetDimensions(Rml::Vector2i((int)width, (int)height));
            }
            s_context->SetDensityIndependentPixelRatio(hidden ? 1.0f : (float)GetDpiForWindow(hwnd) / 96.0f);
            if (!hidden)
                poll_pad();
            s_context->Update();

            render.BeginFrame();
            render.Clear(rtv);
            s_context->Render();
            render.EndFrame(rtv);

            /* Half a second in, the focus transition has finished. */
            if (hidden && ++frames == 30) {
                if (!save_shot(dev, ctx, chain, shot.c_str()))
                    rc = fail(L"could not save the picture", hidden);
                break;
            }
            /* Present returns at once when nothing is visible. */
            if (chain->Present(1, 0) != S_OK || hidden)
                Sleep(16);
        }
        s_context = nullptr;
        Rml::Shutdown();
    }

    if (rtv)
        rtv->Release();
    chain->Release();
    ctx->Release();
    dev->Release();
    return rc;
}
