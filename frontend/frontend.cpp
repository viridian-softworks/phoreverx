#include "RmlUi_Include_Windows.h"
#include <RmlUi/Core.h>
#include "RmlUi_Platform_Win32.h"
#include "RmlUi_Renderer_DX11.h"
#include <xinput.h>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "controls.h"
#include "frontend.h"
#include "settings.h"
#include "setup_run.h"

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
static void open_controls();

class MenuListener : public Rml::EventListener {
    void ProcessEvent(Rml::Event &event) override
    {
        const Rml::String &id = event.GetTargetElement()->GetId();
        if (id == "play")
            s_action = FRONTEND_PLAY;
        else if (id == "settings")
            frontend_open_settings();
        else if (id == "controls")
            open_controls();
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
static void close_controls();
static void close_settings();

/* A row's button has the focus; Left and Right change its value. */
class SettingsKeys : public Rml::EventListener {
    void ProcessEvent(Rml::Event &event) override;
};

struct Row {
    Rml::String section, label, value;
    bool restart;
};

class ControlsKeys : public Rml::EventListener {
    void ProcessEvent(Rml::Event &event) override;
};

/* Controls screen: a block is one part of the pad, a cell one layout's answer
 * for one control. */
struct Cell {
    Rml::String text;
    bool waiting;               /* for the key or button to put there */
};
struct Control {
    int control;
    Rml::String label;
    std::vector<Cell> cells;
};
struct Block {
    Rml::String title;
    std::vector<Control> rows;
};

struct Frontend {
    UiFiles files;
    SystemInterface_Win32 system;
    RenderInterface_DX11 render;
    TextInputMethodEditor_Win32 ime;
    MenuListener menu;
    HoverListener hover;
    SettingsKeys keys;
    ControlsKeys controls_keys;
    Rml::Context *context = nullptr;
    Rml::ElementDocument *launch = nullptr, *settings = nullptr, *controls = nullptr;
    Rml::ElementDocument *setup = nullptr;      /* only in the setup program, which has no others */

    Rml::DataModelHandle model;
    std::vector<Row> rows;
    Rml::String help;
    int row = -1;               /* the one with the focus */
    Rml::Element *focus = nullptr;  /* the button that has it, or had it last */
    bool ingame = false;
    bool exiting = false;       /* Exit game has been pressed once */

    Rml::DataModelHandle controls_model;
    /* The layouts on the screen, from the right: a cell floats that way. With
     * layouts of their own, players would be chosen by changing these. */
    int column[2] = { LAYOUT_PAD, LAYOUT_KEYBOARD };
    std::vector<Rml::String> columns{ "Controller", "Keyboard" };
    std::vector<Block> blocks;
    Rml::String controls_help;
    bool from_settings = false;
    int waiting = -1, waiting_column = 0;   /* the control to be bound */
    DWORD waiting_since = 0;
    bool released = false;      /* the pads, since the wait began */

    Rml::DataModelHandle setup_model;
    Rml::String setup_state, setup_text;
    int setup_percent = 0;
    HWND hwnd = nullptr;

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
    m.Bind("exiting", &s_ui->exiting);
    m.BindEventCallback("focus", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &args) {
        s_ui->exiting = false;
        s_ui->model.DirtyVariable("exiting");
        s_ui->row = args[0].Get<int>();
        set_help(s_ui->row < 0 ? "" : g_settings[s_ui->row].help);
    });
    m.BindEventCallback("step", [](Rml::DataModelHandle, Rml::Event &event, const Rml::VariantList &args) {
        step(args[0].Get<int>(), args[1].Get<int>());
        event.StopPropagation();        /* an arrow is inside its row */
    });
    /* Twice, as the game loses what it has not saved. */
    m.BindEventCallback("exit", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        if (s_ui->exiting)
            s_action = FRONTEND_QUIT;
        s_ui->exiting = true;
        s_ui->model.DirtyVariable("exiting");
        set_help("Anything you haven't saved will be lost.");
    });
    m.BindEventCallback("controls", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        open_controls();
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

/* ── Controls screen ───────────────────────────────────────── */

#define WAIT_MS 5000            /* a pad alone has no other way to cancel */

static const char s_controls_help[] = "Choose a box to change it.";

static void set_controls_help(const char *text)
{
    s_ui->controls_help = text;
    s_ui->controls_model.DirtyVariable("help");
}

static int waiting_layout()
{
    return s_ui->waiting < 0 ? -1 : s_ui->column[s_ui->waiting_column];
}

static void stop_waiting()
{
    s_ui->waiting = -1;
    set_controls_help(s_controls_help);
}

static void saved(bool ok)
{
    set_controls_help(ok ? s_controls_help : "Could not save pso.ini: this holds only until the program ends.");
}

/* The key or button came. One with no name (Esc among them) is not an answer. */
static void bind(int code)
{
    const int layout = waiting_layout();

    if (!layout_can_bind(layout, code))
        return;
    const int control = s_ui->waiting;
    s_ui->waiting = -1;
    saved(layout_bind(layout, control, code) != 0);
}

static bool bind_controls()
{
    static const struct { const char *title; std::vector<int> controls; } blocks[] = {
        { "Buttons", { CTL_A, CTL_B, CTL_X, CTL_Y, CTL_BLACK, CTL_WHITE, CTL_LEFT_TRIGGER, CTL_RIGHT_TRIGGER,
                       CTL_START, CTL_BACK, CTL_LEFT_THUMB, CTL_RIGHT_THUMB } },
        { "D-pad", { CTL_UP, CTL_DOWN, CTL_LEFT, CTL_RIGHT } },
        { "Left stick", { CTL_LS_UP, CTL_LS_DOWN, CTL_LS_LEFT, CTL_LS_RIGHT } },
        { "Right stick", { CTL_RS_UP, CTL_RS_DOWN, CTL_RS_LEFT, CTL_RS_RIGHT } },
    };
    Rml::DataModelConstructor m = s_ui->context->CreateDataModel("controls");
    if (!m)
        return false;
    for (const auto &b : blocks) {
        s_ui->blocks.push_back({ b.title, {} });
        for (int c : b.controls)
            s_ui->blocks.back().rows.push_back({ c, g_control_labels[c], std::vector<Cell>(s_ui->columns.size()) });
    }
    if (auto cell = m.RegisterStruct<Cell>()) {
        cell.RegisterMember("text", &Cell::text);
        cell.RegisterMember("waiting", &Cell::waiting);
    }
    m.RegisterArray<std::vector<Cell>>();
    if (auto row = m.RegisterStruct<Control>()) {
        row.RegisterMember("control", &Control::control);
        row.RegisterMember("label", &Control::label);
        row.RegisterMember("cells", &Control::cells);
    }
    m.RegisterArray<std::vector<Control>>();
    if (auto block = m.RegisterStruct<Block>()) {
        block.RegisterMember("title", &Block::title);
        block.RegisterMember("rows", &Block::rows);
    }
    m.RegisterArray<std::vector<Block>>();
    m.RegisterArray<std::vector<Rml::String>>();
    m.Bind("blocks", &s_ui->blocks);
    m.Bind("columns", &s_ui->columns);
    m.Bind("help", &s_ui->controls_help);
    m.Bind("ingame", &s_ui->ingame);
    m.BindEventCallback("bind", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &args) {
        s_ui->waiting = args[0].Get<int>();
        s_ui->waiting_column = args[1].Get<int>();
        s_ui->waiting_since = GetTickCount();
        s_ui->released = false;
        set_controls_help(waiting_layout() == LAYOUT_KEYBOARD
            ? "Press the new key or mouse button. Esc cancels."
            : "Press the new button, trigger or stick. Esc cancels, or wait.");
    });
    m.BindEventCallback("reset", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        bool ok = true;
        for (int layout : s_ui->column) {
            layout_defaults(layout);
            ok = layout_save(layout) && ok;
        }
        saved(ok);
    });
    m.BindEventCallback("back", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        close_controls();
    });
    s_ui->controls_model = m.GetModelHandle();
    return true;
}

static void refresh_controls()
{
    char text[64];

    if (s_ui->waiting >= 0 && GetTickCount() - s_ui->waiting_since >= WAIT_MS)
        stop_waiting();
    for (Block &b : s_ui->blocks)
        for (Control &r : b.rows)
            for (size_t i = 0; i < r.cells.size(); i++) {
                const bool waiting = r.control == s_ui->waiting && (int)i == s_ui->waiting_column;
                const char *now = waiting ? "Press..." : layout_text(s_ui->column[i], r.control, text, sizeof text);
                if (r.cells[i].text != now || r.cells[i].waiting != waiting) {
                    r.cells[i] = { now, waiting };
                    s_ui->controls_model.DirtyVariable("blocks");
                }
            }
}

static void open_controls()
{
    s_ui->from_settings = s_ui->settings->IsVisible();
    s_ui->launch->Hide();
    s_ui->settings->Hide();
    s_ui->controls->Show();
    stop_waiting();
    if (Rml::Element *first = s_ui->controls->QuerySelector("button.cell"))
        first->Focus();
}

static void close_controls()
{
    Rml::ElementDocument *to = s_ui->from_settings ? s_ui->settings : s_ui->launch;

    s_ui->controls->Hide();
    to->Show();
    to->GetElementById("controls")->Focus();
}

void ControlsKeys::ProcessEvent(Rml::Event &event)
{
    if (event.GetParameter<int>("key_identifier", 0) == Rml::Input::KI_ESCAPE)
        close_controls();
}

/* While a cell waits, every key and mouse button is its answer. */
static bool waiting_message(UINT m, WPARAM w)
{
    const bool keyboard = waiting_layout() == LAYOUT_KEYBOARD;
    int button = 0;

    switch (m) {
    case WM_KEYDOWN:
        if (w == VK_ESCAPE)
            stop_waiting();
        else if (keyboard)
            bind((int)w);
        return true;
    case WM_LBUTTONDOWN: button = VK_LBUTTON; break;
    case WM_RBUTTONDOWN: button = VK_RBUTTON; break;
    case WM_MBUTTONDOWN: button = VK_MBUTTON; break;
    case WM_XBUTTONDOWN: button = HIWORD(w) == XBUTTON1 ? VK_XBUTTON1 : VK_XBUTTON2; break;
    default: return false;
    }
    if (keyboard)
        bind(button);
    else
        stop_waiting();
    return true;
}

/* The same for the pads, once the press that chose the cell is over. */
static void waiting_pads(const int *pressed)
{
    int code = 0;

    for (int i = 1; i < PAD_CODES; i++)
        if (pressed[i] >= PRESS_FULL / 2 && pressed[i] > pressed[code])
            code = i;
    if (!code)
        s_ui->released = true;
    else if (s_ui->released && waiting_layout() == LAYOUT_PAD)
        bind(code);
    else if (s_ui->released && code == PAD_CODE(CTL_B))
        stop_waiting();
}

/* ── Setup screen ──────────────────────────────────────────── */

static bool bind_setup()
{
    Rml::DataModelConstructor m = s_ui->context->CreateDataModel("setup");
    if (!m)
        return false;
    m.Bind("state", &s_ui->setup_state);
    m.Bind("text", &s_ui->setup_text);
    m.Bind("percent", &s_ui->setup_percent);
    m.BindEventCallback("choose", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        const std::wstring iso = setup_ask_iso(s_ui->hwnd);
        if (!iso.empty())
            setup_start(iso.c_str());
    });
    m.BindEventCallback("cancel", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        setup_cancel();
    });
    m.BindEventCallback("log", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        setup_open_log();
    });
    m.BindEventCallback("play", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        if (setup_play())
            s_action = FRONTEND_QUIT;
    });
    m.BindEventCallback("quit", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        s_action = FRONTEND_QUIT;
    });
    s_ui->setup_model = m.GetModelHandle();
    return true;
}

static void refresh_setup()
{
    static const struct { const char *name, *button; } states[] = {
        { "choose", "choose" }, { "working", "cancel" }, { "failed", "again" }, { "done", "play" },
    };
    const SetupStatus &now = setup_poll();
    const auto &state = states[now.state];

    if (s_ui->setup_text != now.text || s_ui->setup_percent != now.percent) {
        s_ui->setup_text = now.text;
        s_ui->setup_percent = now.percent;
        s_ui->setup_model.DirtyVariable("text");
        s_ui->setup_model.DirtyVariable("percent");
    }
    if (s_ui->setup_state != state.name) {
        s_ui->setup_state = state.name;
        s_ui->setup_model.DirtyVariable("state");
        s_ui->context->Update();        /* shows the buttons of this state */
        s_ui->setup->GetElementById(state.button)->Focus();
    }
}

/* ── For the window ────────────────────────────────────────── */

/* A click beside the buttons takes the focus away, and the keys and pad could
 * not bring it back. */
static void keep_focus()
{
    Rml::Element *now = s_ui->context->GetFocusElement();

    if (now && now->GetTagName() == "button")
        s_ui->focus = now;
    else if (s_ui->focus && s_ui->focus->GetOwnerDocument()->IsVisible())
        s_ui->focus->Focus();
}

bool frontend_visible()
{
    return s_ui->setup || s_ui->launch->IsVisible() || s_ui->settings->IsVisible() || s_ui->controls->IsVisible();
}

void frontend_in_game()
{
    s_ui->ingame = true;
    s_ui->model.DirtyVariable("ingame");
    s_ui->controls_model.DirtyVariable("ingame");
    s_ui->from_settings = true;     /* there is no launch screen to go back to */
    s_ui->launch->Hide();
}

bool frontend_init(HWND hwnd, ID3D11Device *dev, bool setup)
{
    s_ui = std::make_unique<Frontend>(dev);
    s_ui->hwnd = hwnd;
    s_ui->system.SetWindow(hwnd);
    Rml::SetFileInterface(&s_ui->files);
    Rml::SetSystemInterface(&s_ui->system);
    Rml::SetRenderInterface(&s_ui->render);
    Rml::SetTextInputHandler(&s_ui->ime);
    Rml::Initialise();
    if (Rml::LoadFontFace("ui/LatoLatin-Regular.ttf") && Rml::LoadFontFace("ui/LatoLatin-Bold.ttf"))
        s_ui->context = Rml::CreateContext("main", Rml::Vector2i(1, 1));
    if (setup) {
        if (s_ui->context && bind_setup())
            s_ui->setup = s_ui->context->LoadDocument("ui/setup.rml");
        if (!s_ui->setup) {
            frontend_shutdown();
            return false;
        }
        s_ui->setup->AddEventListener(Rml::EventId::Mousemove, &s_ui->hover);
        s_ui->setup->Show();
        return true;
    }
    if (s_ui->context && bind_settings() && bind_controls()) {
        s_ui->launch = s_ui->context->LoadDocument("ui/launch.rml");
        s_ui->settings = s_ui->context->LoadDocument("ui/settings.rml");
        s_ui->controls = s_ui->context->LoadDocument("ui/controls.rml");
    }
    if (!s_ui->launch || !s_ui->settings || !s_ui->controls) {
        frontend_shutdown();
        return false;
    }
    s_ui->launch->AddEventListener(Rml::EventId::Click, &s_ui->menu);
    s_ui->launch->AddEventListener(Rml::EventId::Mousemove, &s_ui->hover);
    s_ui->settings->AddEventListener(Rml::EventId::Mousemove, &s_ui->hover);
    s_ui->settings->AddEventListener(Rml::EventId::Keydown, &s_ui->keys);
    s_ui->controls->AddEventListener(Rml::EventId::Mousemove, &s_ui->hover);
    s_ui->controls->AddEventListener(Rml::EventId::Keydown, &s_ui->controls_keys);
    s_ui->context->Update();    /* makes the rows */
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
    if (!s_ui)
        return false;
    /* A held key's repeats move the focus, but press nothing. */
    if (m == WM_KEYDOWN && (l & (1 << 30)) && !(w >= VK_LEFT && w <= VK_DOWN && s_ui->waiting < 0))
        return true;
    if (s_ui->waiting >= 0 && waiting_message(m, w))
        return true;
    return !RmlWin32::WindowProcedure(s_ui->context, s_ui->ime, h, m, w, l);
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
        { XINPUT_GAMEPAD_START, Rml::Input::KI_RETURN },
        { XINPUT_GAMEPAD_B, Rml::Input::KI_ESCAPE },
    };
    static WORD last;
    static int absent[XUSER_MAX_COUNT];
    WORD now = 0;
    int codes[PAD_CODES] = {};

    for (DWORD i = 0; i < XUSER_MAX_COUNT; i++) {
        XINPUT_STATE st = {};
        int one[PAD_CODES];
        /* Asking for a pad that isn't there is slow: once a second or so. */
        if (absent[i] && absent[i]--)
            continue;
        if (XInputGetState(i, &st) != ERROR_SUCCESS) {
            absent[i] = 60;
            continue;
        }
        const XINPUT_GAMEPAD &g = st.Gamepad;
        now |= g.wButtons;
        pad_pressed(one, g.wButtons, g.bLeftTrigger, g.bRightTrigger, g.sThumbLX, g.sThumbLY, g.sThumbRX, g.sThumbRY);
        for (int c = 0; c < PAD_CODES; c++)
            codes[c] = Rml::Math::Max(codes[c], one[c]);
    }
    /* Sticks and triggers count as held too; the left stick is the D-pad. */
    bool held = now != 0;
    for (int code : codes)
        held = held || code >= PRESS_FULL / 2;
    for (int c = 0; c < 4; c++)
        if (codes[PAD_CODE(CTL_LS_UP + c)] >= PRESS_FULL / 2)
            now |= (WORD)(XINPUT_GAMEPAD_DPAD_UP << c);
    const WORD pressed = now & ~last;
    /* Both stick clicks, in either order. */
    const WORD chord = XINPUT_GAMEPAD_LEFT_THUMB | XINPUT_GAMEPAD_RIGHT_THUMB;
    const bool toggle = (now & chord) == chord && (pressed & chord);
    last = now;

    if (s_ui->waiting >= 0) {
        waiting_pads(codes);
        return held;
    }
    const auto press = [](Rml::Input::KeyIdentifier key) {
        s_ui->context->ProcessKeyDown(key, 0);
        s_ui->context->ProcessKeyUp(key, 0);
    };
    if (!frontend_visible()) {
        if (toggle)
            frontend_open_settings();
    } else if (toggle) {
        press(Rml::Input::KI_ESCAPE);
    } else {
        for (const auto &m : map)
            if (pressed & m.button)
                press(m.key);
    }
    return held;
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
    keep_focus();
    if (s_ui->setup) {
        refresh_setup();
    } else {
        refresh_rows();
        refresh_controls();
    }
    s_ui->context->Update();
    s_ui->render.BeginFrame();
    s_ui->context->Render();
    s_ui->render.EndFrame(rtv);
}
