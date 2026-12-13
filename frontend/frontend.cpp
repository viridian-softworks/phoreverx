#include "RmlUi_Include_Windows.h"
#include <RmlUi/Core.h>
#include "RmlUi_Platform_Win32.h"
#include "RmlUi_Renderer_DX11.h"
#include <xinput.h>
#include <cstdio>
#include <memory>
#include <string>

#include "frontend.h"

/* The screens and fonts are beside the exe, wherever the game is run from. */
class UiFiles : public Rml::FileInterface {
    std::wstring dir;
public:
    UiFiles()
    {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        dir = exe;
        dir.resize(dir.find_last_of(L'\\') + 1);
    }
    Rml::FileHandle Open(const Rml::String &path) override
    {
        return (Rml::FileHandle)_wfopen((dir + RmlWin32::ConvertToUTF16(path)).c_str(), L"rb");
    }
    void Close(Rml::FileHandle f) override { fclose((FILE *)f); }
    size_t Read(void *to, size_t n, Rml::FileHandle f) override { return fread(to, 1, n, (FILE *)f); }
    bool Seek(Rml::FileHandle f, long to, int origin) override { return fseek((FILE *)f, to, origin) == 0; }
    size_t Tell(Rml::FileHandle f) override { return (size_t)ftell((FILE *)f); }
};

static FrontendAction s_action;

class MenuListener : public Rml::EventListener {
    void ProcessEvent(Rml::Event &event) override
    {
        const Rml::String &id = event.GetTargetElement()->GetId();
        if (id == "play")
            s_action = FRONTEND_PLAY;
        else if (id == "quit")
            s_action = FRONTEND_QUIT;
    }
};

struct Frontend {
    UiFiles files;
    SystemInterface_Win32 system;
    RenderInterface_DX11 render;
    TextInputMethodEditor_Win32 ime;
    MenuListener menu;
    Rml::Context *context = nullptr;
    Rml::ElementDocument *launch = nullptr;

    explicit Frontend(ID3D11Device *dev) : render(dev) {}
};
static std::unique_ptr<Frontend> s_ui;

bool frontend_init(HWND hwnd, ID3D11Device *dev)
{
    s_ui = std::make_unique<Frontend>(dev);
    s_ui->system.SetWindow(hwnd);
    Rml::SetFileInterface(&s_ui->files);
    Rml::SetSystemInterface(&s_ui->system);
    Rml::SetRenderInterface(&s_ui->render);
    Rml::SetTextInputHandler(&s_ui->ime);
    Rml::Initialise();
    if (Rml::LoadFontFace("ui/LatoLatin-Regular.ttf") && Rml::LoadFontFace("ui/LatoLatin-Bold.ttf"))
        s_ui->context = Rml::CreateContext("main", Rml::Vector2i(1, 1));
    if (s_ui->context)
        s_ui->launch = s_ui->context->LoadDocument("ui/launch.rml");
    if (!s_ui->launch) {
        frontend_shutdown();
        return false;
    }
    s_ui->launch->AddEventListener(Rml::EventId::Click, &s_ui->menu);
    s_ui->launch->Show();
    return true;
}

void frontend_shutdown()
{
    if (!s_ui)
        return;
    Rml::Shutdown();
    s_ui.reset();
}

bool frontend_message(HWND h, UINT m, WPARAM w, LPARAM l)
{
    return s_ui && !RmlWin32::WindowProcedure(s_ui->context, s_ui->ime, h, m, w, l);
}

/* The pad as the keys RmlUi navigates with. */
void frontend_poll_pads()
{
    enum { UP = 1, DOWN = 2, ACCEPT = 4 };
    static const struct { int bit; Rml::Input::KeyIdentifier key; } map[] = {
        { UP, Rml::Input::KI_UP }, { DOWN, Rml::Input::KI_DOWN }, { ACCEPT, Rml::Input::KI_RETURN },
    };
    static int last;
    int now = 0;

    for (DWORD i = 0; i < XUSER_MAX_COUNT; i++) {
        XINPUT_STATE st = {};
        if (XInputGetState(i, &st) != ERROR_SUCCESS)
            continue;
        const XINPUT_GAMEPAD &g = st.Gamepad;
        if ((g.wButtons & XINPUT_GAMEPAD_DPAD_UP) || g.sThumbLY > 16000)
            now |= UP;
        if ((g.wButtons & XINPUT_GAMEPAD_DPAD_DOWN) || g.sThumbLY < -16000)
            now |= DOWN;
        if (g.wButtons & (XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_START))
            now |= ACCEPT;
    }
    for (const auto &m : map) {
        if (now & ~last & m.bit)
            s_ui->context->ProcessKeyDown(m.key, 0);
        if (last & ~now & m.bit)
            s_ui->context->ProcessKeyUp(m.key, 0);
    }
    last = now;
}

FrontendAction frontend_action()
{
    FrontendAction a = s_action;
    s_action = FRONTEND_NONE;
    return a;
}

void frontend_status(const char *text)
{
    s_ui->launch->GetElementById("status")->SetInnerRML(text);
}

void frontend_draw(ID3D11RenderTargetView *rtv, int width, int height, float dpi_scale)
{
    const Rml::Vector2i size(width, height);

    if (s_ui->context->GetDimensions() != size) {
        s_ui->render.SetViewport(width, height);
        s_ui->context->SetDimensions(size);
    }
    s_ui->context->SetDensityIndependentPixelRatio(dpi_scale);
    s_ui->context->Update();
    s_ui->render.BeginFrame();
    s_ui->context->Render();
    s_ui->render.EndFrame(rtv);
}
