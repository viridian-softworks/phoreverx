#include "RmlUi_Include_Windows.h"
#include <RmlUi/Core.h>
#include "RmlUi_Platform_Win32.h"
#include "RmlUi_Renderer_DX11.h"
#include <xinput.h>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "frontend.h"
#include "settings.h"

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
        else if (id == "settings")
            frontend_open_settings();
        else if (id == "quit")
            s_action = FRONTEND_QUIT;
    }
};

/* The mouse moves the focus, as the pad does. */
class HoverListener : public Rml::EventListener {
    void ProcessEvent(Rml::Event &event) override
    {
        for (Rml::Element *e = event.GetTargetElement(); e; e = e->GetParentNode())
            if (e->GetTagName() == "button") {
                if (!e->IsPseudoClassSet("focus"))
                    e->Focus();
                return;
            }
    }
};

static void step(int setting, int by);
static void close_settings();

/* A row's button has the focus; Left and Right change its value. */
class SettingsKeys : public Rml::EventListener {
    void ProcessEvent(Rml::Event &event) override;
};

struct Row {
    Rml::String section, label, value;
    bool restart;
};

struct Frontend {
    UiFiles files;
    SystemInterface_Win32 system;
    RenderInterface_DX11 render;
    TextInputMethodEditor_Win32 ime;
    MenuListener menu;
    HoverListener hover;
    SettingsKeys keys;
    Rml::Context *context = nullptr;
    Rml::ElementDocument *launch = nullptr, *settings = nullptr;

    Rml::DataModelHandle model;
    std::vector<Row> rows;
    Rml::String help;
    int row = -1;               /* the one with the focus */
    bool ingame = false;

    explicit Frontend(ID3D11Device *dev) : render(dev) {}
};
static std::unique_ptr<Frontend> s_ui;

/* ── Settings screen ───────────────────────────────────────── */

void SettingsKeys::ProcessEvent(Rml::Event &event)
{
    switch (event.GetParameter<int>("key_identifier", 0)) {
    case Rml::Input::KI_LEFT:   step(s_ui->row, -1); break;
    case Rml::Input::KI_RIGHT:  step(s_ui->row, 1); break;
    case Rml::Input::KI_ESCAPE: close_settings(); break;
    default: break;
    }
}

static int choice(int setting)
{
    const SettingChoice *c = g_settings[setting].choices;
    for (int i = 0; c[i].value; i++)
        if (!_stricmp(c[i].value, setting_value(setting)))
            return i;
    return -1;                  /* typed into pso.ini by hand */
}

static void set_help(const char *text)
{
    s_ui->help = text;
    s_ui->model.DirtyVariable("help");
}

/* To the next choice or the one before, round the ends. */
static void step(int setting, int by)
{
    if (setting < 0)
        return;
    const SettingChoice *c = g_settings[setting].choices;
    const int now = choice(setting);
    int count = 0;
    while (c[count].value)
        count++;
    const int next = now < 0 ? 0 : (now + by + count) % count;
    if (!setting_change(setting, c[next].value))
        set_help("Could not save pso.ini: this holds only until the program ends.");
}

static bool bind_settings()
{
    Rml::DataModelConstructor m = s_ui->context->CreateDataModel("settings");
    if (!m)
        return false;
    for (const Setting &s : g_settings) {
        const bool first = s_ui->rows.empty() || strcmp(s.section, (&s)[-1].section);
        s_ui->rows.push_back({ first ? s.section : "", s.label, "", s.restart != 0 });
    }
    if (auto row = m.RegisterStruct<Row>()) {
        row.RegisterMember("section", &Row::section);
        row.RegisterMember("label", &Row::label);
        row.RegisterMember("value", &Row::value);
        row.RegisterMember("restart", &Row::restart);
    }
    m.RegisterArray<std::vector<Row>>();
    m.Bind("rows", &s_ui->rows);
    m.Bind("help", &s_ui->help);
    m.Bind("ingame", &s_ui->ingame);
    m.BindEventCallback("focus", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &args) {
        s_ui->row = args[0].Get<int>();
        set_help(s_ui->row < 0 ? "" : g_settings[s_ui->row].help);
    });
    m.BindEventCallback("step", [](Rml::DataModelHandle, Rml::Event &event, const Rml::VariantList &args) {
        step(args[0].Get<int>(), args[1].Get<int>());
        event.StopPropagation();        /* an arrow is inside its row */
    });
    m.BindEventCallback("back", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        close_settings();
    });
    s_ui->model = m.GetModelHandle();
    return true;
}

/* The values can change behind the screen's back too: F11 is one of them. */
static void refresh_rows()
{
    for (int i = 0; i < SETTING_COUNT; i++) {
        const int c = choice(i);
        const char *name = c < 0 ? setting_value(i) : g_settings[i].choices[c].name;
        if (s_ui->rows[i].value != name) {
            s_ui->rows[i].value = name;
            s_ui->model.DirtyVariable("rows");
        }
    }
}

void frontend_open_settings()
{
    s_ui->launch->Hide();
    s_ui->settings->Show();
    if (Rml::Element *first = s_ui->settings->QuerySelector("button.row"))
        first->Focus();
}

static void close_settings()
{
    s_ui->settings->Hide();
    if (!s_ui->ingame) {
        s_ui->launch->Show();
        s_ui->launch->GetElementById("settings")->Focus();
    }
}

/* ── For the window ────────────────────────────────────────── */

bool frontend_visible()
{
    return s_ui->launch->IsVisible() || s_ui->settings->IsVisible();
}

void frontend_in_game()
{
    s_ui->ingame = true;
    s_ui->model.DirtyVariable("ingame");
    s_ui->launch->Hide();
}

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
    if (s_ui->context && bind_settings()) {
        s_ui->launch = s_ui->context->LoadDocument("ui/launch.rml");
        s_ui->settings = s_ui->context->LoadDocument("ui/settings.rml");
    }
    if (!s_ui->launch || !s_ui->settings) {
        frontend_shutdown();
        return false;
    }
    s_ui->launch->AddEventListener(Rml::EventId::Click, &s_ui->menu);
    s_ui->launch->AddEventListener(Rml::EventId::Mousemove, &s_ui->hover);
    s_ui->settings->AddEventListener(Rml::EventId::Mousemove, &s_ui->hover);
    s_ui->settings->AddEventListener(Rml::EventId::Keydown, &s_ui->keys);
    s_ui->context->Update();    /* makes the settings' rows */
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

/* The pads as the keys RmlUi navigates with. */
bool frontend_poll_pads()
{
    static const struct { WORD button; Rml::Input::KeyIdentifier key; } map[] = {
        { XINPUT_GAMEPAD_DPAD_UP, Rml::Input::KI_UP },
        { XINPUT_GAMEPAD_DPAD_DOWN, Rml::Input::KI_DOWN },
        { XINPUT_GAMEPAD_DPAD_LEFT, Rml::Input::KI_LEFT },
        { XINPUT_GAMEPAD_DPAD_RIGHT, Rml::Input::KI_RIGHT },
        { XINPUT_GAMEPAD_A, Rml::Input::KI_RETURN },
        { XINPUT_GAMEPAD_B, Rml::Input::KI_ESCAPE },
    };
    static WORD last;
    static int absent[XUSER_MAX_COUNT];
    WORD now = 0;

    for (DWORD i = 0; i < XUSER_MAX_COUNT; i++) {
        XINPUT_STATE st = {};
        /* Asking for a pad that isn't there is slow: once a second or so. */
        if (absent[i] && absent[i]--)
            continue;
        if (XInputGetState(i, &st) != ERROR_SUCCESS) {
            absent[i] = 60;
            continue;
        }
        const XINPUT_GAMEPAD &g = st.Gamepad;
        now |= g.wButtons;
        if (g.sThumbLY > 16000)
            now |= XINPUT_GAMEPAD_DPAD_UP;
        if (g.sThumbLY < -16000)
            now |= XINPUT_GAMEPAD_DPAD_DOWN;
        if (g.sThumbLX < -16000)
            now |= XINPUT_GAMEPAD_DPAD_LEFT;
        if (g.sThumbLX > 16000)
            now |= XINPUT_GAMEPAD_DPAD_RIGHT;
    }
    const WORD pressed = now & ~last;
    last = now;

    const auto press = [](Rml::Input::KeyIdentifier key) {
        s_ui->context->ProcessKeyDown(key, 0);
        s_ui->context->ProcessKeyUp(key, 0);
    };
    const bool start = pressed & XINPUT_GAMEPAD_START, back = now & XINPUT_GAMEPAD_BACK;
    if (!frontend_visible()) {
        if (start && back)
            frontend_open_settings();
    } else {
        if (start)
            press(back ? Rml::Input::KI_ESCAPE : Rml::Input::KI_RETURN);
        for (const auto &m : map)
            if (pressed & m.button)
                press(m.key);
    }
    return now != 0;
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

void frontend_draw(ID3D11RenderTargetView *rtv, int width, int height)
{
    const Rml::Vector2i size(width, height);

    if (s_ui->context->GetDimensions() != size) {
        s_ui->render.SetViewport(width, height);
        s_ui->context->SetDimensions(size);
    }
    /* Laid out for 1280x960; the screens scale with the window, as the game's
     * picture does. */
    s_ui->context->SetDensityIndependentPixelRatio(Rml::Math::Min(width / 1280.0f, height / 960.0f));
    refresh_rows();
    s_ui->context->Update();
    s_ui->render.BeginFrame();
    s_ui->context->Render();
    s_ui->render.EndFrame(rtv);
}
