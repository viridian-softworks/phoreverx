#if defined(_WIN32)
#include "RmlUi_Include_Windows.h"
#include <RmlUi/Core.h>
#include "RmlUi_Platform_Win32.h"
#include "RmlUi_Renderer_DX11.h"
#include <xinput.h>
#include <shobjidl.h>
#else
/* Linux: SDL2 and OpenGL 3.3 (window_sdl.cpp). The pads come from the game
 * (WindowGame.read_pad) as XInput's buttons. */
#include <RmlUi/Core.h>
#include "RmlUi_Platform_SDL.h"
#include "RmlUi_Renderer_GL3.h"
#include <strings.h>
#include <unistd.h>
#include "input/keyboard_sdl.h"     /* the SDK's SDL keys as the VK codes pso.ini binds */
#define _stricmp strcasecmp
typedef uint16_t WORD;
#define XUSER_MAX_COUNT 4
#define XINPUT_GAMEPAD_DPAD_UP 0x0001
#define XINPUT_GAMEPAD_DPAD_DOWN 0x0002
#define XINPUT_GAMEPAD_DPAD_LEFT 0x0004
#define XINPUT_GAMEPAD_DPAD_RIGHT 0x0008
#define XINPUT_GAMEPAD_START 0x0010
#define XINPUT_GAMEPAD_LEFT_THUMB 0x0040
#define XINPUT_GAMEPAD_RIGHT_THUMB 0x0080
#define XINPUT_GAMEPAD_A 0x1000
#define XINPUT_GAMEPAD_B 0x2000
#endif
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "controls.h"
#include "frontend.h"
#include "../rooms/rooms.h"
#include "gamertags.h"
#include "savesync.h"
#include "settings.h"
#if defined(_WIN32)
#include "setup_run.h"
#endif

/* The screens and fonts are beside the exe, wherever the game is run from. */
#if !defined(_WIN32)
class UiFiles : public Rml::FileInterface {
    std::string dir;
public:
    /* In an Android app the exe is Android's own: there the screens are in the
     * working folder, where the app unpacks them. */
#if !defined(__ANDROID__)
    UiFiles()
    {
        char exe[4096];
        const ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        if (n > 0) {
            exe[n] = 0;
            dir = exe;
            dir.resize(dir.find_last_of('/') + 1);
        }
    }
#endif
    Rml::FileHandle Open(const Rml::String &path) override
    {
        return (Rml::FileHandle)fopen((dir + path).c_str(), "rb");
    }
    void Close(Rml::FileHandle f) override { fclose((FILE *)f); }
    size_t Read(void *to, size_t n, Rml::FileHandle f) override { return fread(to, 1, n, (FILE *)f); }
    bool Seek(Rml::FileHandle f, long to, int origin) override { return fseek((FILE *)f, to, origin) == 0; }
    size_t Tell(Rml::FileHandle f) override { return (size_t)ftell((FILE *)f); }
};

static uint32_t ticks() { return SDL_GetTicks(); }
#else
static uint32_t ticks() { return GetTickCount(); }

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
#endif

/* What this platform's window doesn't do yet: the settings screen shows it
 * grayed out, and its value can't be changed there. On Linux: the FPS
 * counter (the frame rate is in the title bar). */
static bool unsupported(int setting)
{
#if defined(_WIN32)
    (void)setting;
    return false;
#else
    switch (setting) {
    case SET_SHOW_FPS:
#if defined(__ANDROID__)
    case SET_FULLSCREEN:            /* always */
    case SET_WINDOW_SCALE:
#endif
        return true;
    default:
        return false;
    }
#endif
}

static const char s_not_here[] = " Not available on Linux yet.";
#if defined(__ANDROID__)
static const bool s_hide_unsupported = true;      /* they make no sense there */
#else
static const bool s_hide_unsupported = false;
#endif

static FrontendAction s_action;
static void open_controls();
static void open_gamertags(bool create);
static void open_saves();
static void open_friends();

static const RoomsApi *s_rooms;         /* or NULL: none in this program */

static void play()
{
    if (!gamertag_count())
        open_gamertags(true);           /* PSO needs an account to put GAME DATA in */
    else
        s_action = FRONTEND_PLAY;
}

class MenuListener : public Rml::EventListener {
    void ProcessEvent(Rml::Event &event) override
    {
        const Rml::String &id = event.GetTargetElement()->GetId();
        if (id == "play")
            play();
        else if (id == "friends")
            open_friends();
        else if (id == "saves")
            open_saves();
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
    bool unsupported;           /* grayed out, or hidden on Android: see unsupported() */
};

class ControlsKeys : public Rml::EventListener {
    void ProcessEvent(Rml::Event &event) override;
};

class GamertagsKeys : public Rml::EventListener {
    void ProcessEvent(Rml::Event &event) override;
};

class SavesKeys : public Rml::EventListener {
    void ProcessEvent(Rml::Event &event) override;
};

class FriendsKeys : public Rml::EventListener {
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
#if defined(_WIN32)
    SystemInterface_Win32 system;
    RenderInterface_DX11 render;
    TextInputMethodEditor_Win32 ime;
#else
    SystemInterface_SDL system;
    RenderInterface_GL3 render;
    TextInputMethodEditor_SDL ime;
#endif
    MenuListener menu;
    HoverListener hover;
    SettingsKeys keys;
    ControlsKeys controls_keys;
    GamertagsKeys gamertags_keys;
    SavesKeys saves_keys;
    FriendsKeys friends_keys;
    Rml::Context *context = nullptr;
    Rml::ElementDocument *launch = nullptr, *settings = nullptr, *controls = nullptr, *gamertags = nullptr;
    Rml::ElementDocument *saves = nullptr, *friends = nullptr;
    Rml::ElementDocument *setup = nullptr;      /* only in the setup program, which has no others */

    Rml::DataModelHandle model;
    std::vector<Row> rows;
    Rml::String help;
    int row = -1;               /* the one with the focus */
    Rml::Element *focus = nullptr;  /* the button that has it, or had it last */
    bool ingame = false;
    bool in_session = false;    /* active gameplay session (not title/main menus) */
    bool paused = false;
    bool confirm_exit = false;  /* Exit game confirmation popup is up */
    Rml::String last_saved;
    uint32_t last_saved_at = 0;
    Rml::String settings_focus; /* what to focus once the settings screen has changed */
    bool hide_unsupported = s_hide_unsupported;

    Rml::DataModelHandle controls_model;
    /* The layouts on the screen, from the right: a cell floats that way. With
     * layouts of their own, players would be chosen by changing these. */
    int column[2] = { LAYOUT_PAD, LAYOUT_KEYBOARD };
    std::vector<Rml::String> columns{ "Controller", "Keyboard" };
    std::vector<Block> blocks;
    Rml::String controls_help;
    bool from_settings = false;
    int waiting = -1, waiting_column = 0;   /* the control to be bound */
    uint32_t waiting_since = 0;
    bool released = false;      /* the pads, since the wait began */

    Rml::DataModelHandle tags_model;
    std::vector<Rml::String> tags;
    Rml::String tags_help;
    int tags_max = GAMERTAG_MAX;
    bool creating = false;      /* the form for a new one is up */
    int deleting = -1;          /* the gamertag whose Delete has been pressed once */
    bool asked = false;         /* by Play: one made, the game starts */
    Rml::String tags_focus;     /* what to focus once the screen has changed */

    Rml::DataModelHandle saves_model;
    Rml::String saves_mode = "main";     /* or browse, confirm, ask */
    Rml::String saves_help, folder;
    Rml::String save_text;              /* what save this device has */
#if defined(__ANDROID__)
    bool can_sync = false;              /* it needs lasting access to a folder there */
#else
    bool can_sync = true;
#endif
    Rml::String importing, warning;     /* the save to be confirmed */
    bool own_save_folder = false;       /* pso.ini has one, from before the sync folder */
    std::vector<Rml::String> choices;
    std::filesystem::path here;         /* the folder being browsed */
    Rml::String here_text;
    std::vector<Rml::String> dirs, zips;
    int browsing = 0;                   /* for which Ask */
    bool play_next = false;             /* --play: the game starts once the question is answered */
    bool started = false;               /* the game has the save now */
    Rml::String saves_focus;

    Rml::DataModelHandle friends_model;
    Rml::String friends_mode = "main";  /* or download, code, room */
    Rml::String friends_help, friends_focus;
    bool has_rooms = false, can_host = false;
    RoomStatus room = {};
    bool room_ready = false;            /* PSO can go online in it */
    Rml::String room_code, room_text;
    std::vector<Rml::String> people, code_keys;
    bool leaving = false;               /* Leave has been pressed once */

    Rml::DataModelHandle setup_model;
    Rml::String setup_state, setup_text;
    int setup_percent = 0;
#if defined(_WIN32)
    HWND hwnd = nullptr;

    explicit Frontend(ID3D11Device *dev) : render(dev) {}
#else
    SDL_Window *window = nullptr;
    int (*read_pad)(int port, WindowPad *pad) = nullptr;

    explicit Frontend(SDL_Window *w) : system(w), window(w) {}
#endif
};
static std::unique_ptr<Frontend> s_ui;

/* ── Settings screen ───────────────────────────────────────── */

static void cancel_exit_confirm()
{
    s_ui->confirm_exit = false;
    s_ui->focus = nullptr;
    s_ui->settings_focus = "#exit";
    s_ui->model.DirtyVariable("confirm_exit");
}

void SettingsKeys::ProcessEvent(Rml::Event &event)
{
    switch (event.GetParameter<int>("key_identifier", 0)) {
    case Rml::Input::KI_LEFT:
        if (!s_ui->confirm_exit)
            step(s_ui->row, -1);
        break;
    case Rml::Input::KI_RIGHT:
        if (!s_ui->confirm_exit)
            step(s_ui->row, 1);
        break;
    case Rml::Input::KI_ESCAPE:
        if (s_ui->confirm_exit)
            cancel_exit_confirm();
        else
            close_settings();
        break;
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
    if (setting < 0 || unsupported(setting))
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

enum Ask { ASK_SYNC_FOLDER, ASK_EXPORT, ASK_IMPORT };

#if defined(_WIN32)
/* Windows' own pickers. UTF-8; empty if nothing was chosen. name: ASK_EXPORT's, to begin with. */
static Rml::String ask_path(Ask what, const Rml::String &name)
{
    static const COMDLG_FILTERSPEC zips[] = { { L"PhoreverX saves (*.zip)", L"*.zip" } };
    Rml::String path;
    IFileDialog *dialog = nullptr;
    IShellItem *item = nullptr, *start = nullptr;
    PWSTR chosen = nullptr;
    DWORD options = 0;

    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(CoCreateInstance(what == ASK_EXPORT ? CLSID_FileSaveDialog : CLSID_FileOpenDialog, nullptr,
                                   CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        dialog->GetOptions(&options);
        if (what == ASK_SYNC_FOLDER) {
            dialog->SetTitle(L"Choose a folder that your devices keep in sync");
            dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
            if (SUCCEEDED(SHCreateItemFromParsingName(RmlWin32::ConvertToUTF16(sync_folder()).c_str(), nullptr,
                                                      IID_PPV_ARGS(&start)))) {
                dialog->SetFolder(start);
                start->Release();
            }
        } else {
            dialog->SetTitle(what == ASK_EXPORT ? L"Export your save" : L"Choose a save to import");
            dialog->SetOptions(options | FOS_FORCEFILESYSTEM);
            dialog->SetFileTypes(1, zips);
            dialog->SetDefaultExtension(L"zip");
            dialog->SetFileName(RmlWin32::ConvertToUTF16(name).c_str());
        }
        if (SUCCEEDED(dialog->Show(s_ui->hwnd)) && SUCCEEDED(dialog->GetResult(&item))) {
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &chosen))) {
                path = RmlWin32::ConvertToUTF8(chosen);
                CoTaskMemFree(chosen);
            }
            item->Release();
        }
        dialog->Release();
    }
    if (SUCCEEDED(com))
        CoUninitialize();
    return path;
}
#endif

static bool bind_settings()
{
    Rml::DataModelConstructor m = s_ui->context->CreateDataModel("settings");
    if (!m)
        return false;
    for (const Setting &s : g_settings) {
        const bool first = s_ui->rows.empty() || strcmp(s.section, (&s)[-1].section);
        s_ui->rows.push_back({ first ? s.section : "", s.label, "", s.restart != 0,
                               unsupported((int)(&s - g_settings)) });
    }
    if (auto row = m.RegisterStruct<Row>()) {
        row.RegisterMember("section", &Row::section);
        row.RegisterMember("label", &Row::label);
        row.RegisterMember("value", &Row::value);
        row.RegisterMember("restart", &Row::restart);
        row.RegisterMember("unsupported", &Row::unsupported);
    }
    m.RegisterArray<std::vector<Row>>();
    m.Bind("rows", &s_ui->rows);
    m.Bind("help", &s_ui->help);
    m.Bind("ingame", &s_ui->ingame);
    m.Bind("paused", &s_ui->paused);
    m.Bind("confirm_exit", &s_ui->confirm_exit);
    m.Bind("last_saved", &s_ui->last_saved);
    m.Bind("hide_unsupported", &s_ui->hide_unsupported);
    m.Bind("rooms", &s_ui->has_rooms);
    m.BindEventCallback("focus", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &args) {
        s_ui->row = args[0].Get<int>();
        if (s_ui->row < 0)
            set_help("");
        else if (unsupported(s_ui->row))
            set_help((Rml::String(g_settings[s_ui->row].help) + s_not_here).c_str());
        else
            set_help(g_settings[s_ui->row].help);
    });
    m.BindEventCallback("step", [](Rml::DataModelHandle, Rml::Event &event, const Rml::VariantList &args) {
        step(args[0].Get<int>(), args[1].Get<int>());
        event.StopPropagation();        /* an arrow is inside its row */
    });
    /* At title/main menus exit immediately; mid-session ask first. */
    m.BindEventCallback("exit", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        if (!s_ui->in_session) {
            s_action = FRONTEND_QUIT;
            return;
        }
        s_ui->confirm_exit = true;
        s_ui->last_saved_at = ticks();
        s_ui->last_saved = save_last_saved_text();
        s_ui->focus = nullptr;
        s_ui->settings_focus = "#exit_back";
        s_ui->model.DirtyVariable("confirm_exit");
        s_ui->model.DirtyVariable("last_saved");
    });
    m.BindEventCallback("exit_back", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        close_settings();
    });
    m.BindEventCallback("exit_quit", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        s_action = FRONTEND_QUIT;
    });
    m.BindEventCallback("controls", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        open_controls();
    });
    m.BindEventCallback("friends", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        open_friends();
    });
    m.BindEventCallback("gamertags", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        open_gamertags(false);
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
    if (s_ui->confirm_exit && ticks() - s_ui->last_saved_at >= 1000) {
        s_ui->last_saved_at = ticks();
        const Rml::String text = save_last_saved_text();
        if (s_ui->last_saved != text) {
            s_ui->last_saved = text;
            s_ui->model.DirtyVariable("last_saved");
        }
    }
}

void frontend_open_settings()
{
    if (s_ui->confirm_exit) {
        s_ui->confirm_exit = false;
        s_ui->focus = nullptr;
        s_ui->model.DirtyVariable("confirm_exit");
    }
    s_ui->launch->Hide();
    s_ui->settings->Show();
    s_ui->settings_focus = "button.row";
    if (Rml::Element *first = s_ui->settings->QuerySelector("button.row")) {
        first->Focus();
        s_ui->focus = first;
        s_ui->settings_focus.clear();
    }
}

static void close_settings()
{
    if (s_ui->confirm_exit) {
        s_ui->confirm_exit = false;
        s_ui->focus = nullptr;
        s_ui->model.DirtyVariable("confirm_exit");
    }
    s_ui->settings_focus.clear();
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
    m.Bind("paused", &s_ui->paused);
    m.BindEventCallback("bind", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &args) {
        s_ui->waiting = args[0].Get<int>();
        s_ui->waiting_column = args[1].Get<int>();
        s_ui->waiting_since = ticks();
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

    if (s_ui->waiting >= 0 && ticks() - s_ui->waiting_since >= WAIT_MS)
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
#if !defined(_WIN32)
static bool waiting_event(const SDL_Event &ev)
{
    const bool keyboard = waiting_layout() == LAYOUT_KEYBOARD;

    switch (ev.type) {
    case SDL_KEYDOWN:
        if (ev.key.repeat)
            return true;
        if (ev.key.keysym.sym == SDLK_ESCAPE)
            stop_waiting();
        else if (keyboard)
            bind(xbox_InputSdlKeyToVk(ev.key.keysym.sym));
        return true;
    case SDL_MOUSEBUTTONDOWN:
        if (keyboard)
            bind(xbox_InputSdlButtonToVk(ev.button.button));
        else
            stop_waiting();
        return true;
    case SDL_KEYUP:
    case SDL_TEXTINPUT:
    case SDL_MOUSEBUTTONUP:
        return true;
    default:
        return false;
    }
}
#else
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
#endif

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

/* ── Gamertags screen ──────────────────────────────────────── */

static void set_tags_help(const char *text)
{
    s_ui->tags_help = text;
    s_ui->tags_model.DirtyVariable("help");
}

static void refresh_tags()
{
    s_ui->tags.clear();
    for (int i = 0; i < gamertag_count(); i++)
        s_ui->tags.push_back(gamertag_get(i)->name);
    s_ui->tags_model.DirtyVariable("tags");
}

/* The list, or the form for a new one. The focus moves once the screen has
 * changed: before, what is to have it may be hidden or not made yet. */
static void show_form(bool creating)
{
    s_ui->creating = creating;
    s_ui->deleting = -1;
    s_ui->tags_model.DirtyVariable("creating");
    s_ui->tags_model.DirtyVariable("deleting");
    if (creating)
        s_ui->gamertags->GetElementById("name")->SetAttribute("value", "");
    s_ui->tags_focus = creating ? "#name" : gamertag_count() ? "button.tag" : "#create";
    set_tags_help("");
}

static void open_gamertags(bool create)
{
    s_ui->asked = create;
    s_ui->launch->Hide();
    s_ui->settings->Hide();
    refresh_tags();
    show_form(create);
    s_ui->gamertags->Show();
}

static void close_gamertags()
{
    Rml::ElementDocument *to = s_ui->asked ? s_ui->launch : s_ui->settings;

    s_ui->gamertags->Hide();
    to->Show();
    to->GetElementById(s_ui->asked ? "play" : "gamertags")->Focus();
}

static void create()
{
    const Rml::String name = s_ui->gamertags->GetElementById("name")->GetAttribute<Rml::String>("value", "");
    const char *wrong = gamertag_add(name.c_str());

    if (wrong) {
        set_tags_help(wrong);
        return;
    }
    refresh_tags();
    if (s_ui->asked) {
        close_gamertags();
        s_action = FRONTEND_PLAY;
    } else {
        show_form(false);
    }
}

static void cancel()
{
    if (s_ui->asked)
        close_gamertags();
    else
        show_form(false);
}

void GamertagsKeys::ProcessEvent(Rml::Event &event)
{
    if (event.GetParameter<int>("key_identifier", 0) == Rml::Input::KI_ESCAPE) {
        if (s_ui->creating)
            cancel();
        else
            close_gamertags();
    }
}

static bool bind_gamertags()
{
    Rml::DataModelConstructor m = s_ui->context->CreateDataModel("gamertags");
    if (!m)
        return false;
    m.RegisterArray<std::vector<Rml::String>>();
    m.Bind("tags", &s_ui->tags);
    m.Bind("max", &s_ui->tags_max);
    m.Bind("help", &s_ui->tags_help);
    m.Bind("creating", &s_ui->creating);
    m.Bind("deleting", &s_ui->deleting);
    m.BindEventCallback("focus", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &args) {
        const int i = args[0].Get<int>();
        if (i != s_ui->deleting) {
            s_ui->deleting = -1;
            s_ui->tags_model.DirtyVariable("deleting");
        }
        if (!s_ui->creating)            /* the form's help says what was wrong */
            set_tags_help(i >= 0 ? "Press a gamertag to delete it." : "");
    });
    /* Twice, as there is no undoing it. */
    m.BindEventCallback("pick", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &args) {
        const int i = args[0].Get<int>();
        if (i != s_ui->deleting) {
            s_ui->deleting = i;
            s_ui->tags_model.DirtyVariable("deleting");
            set_tags_help("Its GAME DATA stays in the game's list, but can't be played. A gamertag made again "
                          "with the same name is a different account.");
        } else if (!gamertag_delete(i)) {
            set_tags_help("Could not save gamertags.ini in the save folder.");
        } else {
            refresh_tags();
            show_form(false);
        }
    });
    m.BindEventCallback("create", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        show_form(true);
    });
    m.BindEventCallback("back", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        close_gamertags();
    });
    m.BindEventCallback("ok", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        create();
    });
    m.BindEventCallback("cancel", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        cancel();
    });
    /* Enter in the box. */
    m.BindEventCallback("typed", [](Rml::DataModelHandle, Rml::Event &event, const Rml::VariantList &) {
        if (event.GetParameter<bool>("linebreak", false))
            create();
    });
    s_ui->tags_model = m.GetModelHandle();
    return true;
}

/* ── Saves screen ────────────────────────────────────── */

static void saves_show(const char *mode, const char *focus, const Rml::String &help)
{
    s_ui->saves_mode = mode;
    s_ui->saves_help = help;
    s_ui->folder = sync_folder();
    s_ui->own_save_folder = save_folder_chosen() != 0;
    s_ui->save_text = save_about();
    s_ui->saves_focus = focus;
    s_ui->saves_model.DirtyAllVariables();
}

static void open_saves()
{
    if (s_ui->started)                  /* the game is about to read the save */
        return;
    s_ui->launch->Hide();
    s_ui->saves->Show();
    saves_show("main", "#export", "");
}

static void ask_which_save()
{
    s_ui->choices.assign(sync_choices().begin(), sync_choices().end());
    s_ui->launch->Hide();
    s_ui->saves->Show();
    saves_show("ask", "button.choice", "");
}

/* Off the question, to the launch screen or, with --play, into the game. */
static void answered(const Rml::String &message)
{
    s_ui->saves->Hide();
    s_ui->launch->Show();
    s_ui->launch->GetElementById("play")->Focus();
    frontend_status(Rml::StringUtilities::EncodeRml(message).c_str());
    if (s_ui->play_next)
        s_action = FRONTEND_PLAY;
}

static void sync_with(const Rml::String &path)
{
    std::string message;

    if (path.empty())
        return;
    if (const char *wrong = sync_folder_wrong(path.c_str())) {
        saves_show(s_ui->saves_mode.c_str(), "", wrong);
        return;
    }
    if (!sync_folder_set(path.c_str())) {
        saves_show("main", "#choose", "Could not save pso.ini.");
        return;
    }
    const SyncResult r = sync_start(message);
    gamertags_load();
    if (r == SYNC_ASK)
        ask_which_save();
    else
        saves_show("main", "#back", message);
}

/* The save here is a different one now, or has a new snapshot: the sync folder gets it. */
static void save_changed(const Rml::String &message)
{
    std::string synced;

    gamertags_load();
    if (*sync_folder()) {
        const SyncResult r = sync_start(synced);
        gamertags_load();
        if (r == SYNC_ASK) {
            ask_which_save();
            return;
        }
    }
    saves_show("main", "#back", synced.empty() ? message : message + " " + synced);
}

static void export_to(const Rml::String &path)
{
    std::string message;

    if (path.empty())
        return;
    if (save_export(path, message))
        save_changed(message);
    else
        saves_show("main", "#export", message);
}

static void import_from(const Rml::String &path)
{
    std::string message;

    if (path.empty())
        return;
    if (save_import_check(path, s_ui->importing, s_ui->warning, message))
        saves_show("confirm", "#keep", "");
    else
        saves_show("main", "#import", message);
}

#if defined(__ANDROID__)
/* Android's file picker, through Game.java: it copies the file from or to one in
 * the working folder. The screens may be made anew before it answers. */
extern "C" void android_pick(int import, const char *name);    /* host_android.c */
extern "C" int android_picked(void);        /* 0: no answer yet, 1: copied, 2: cancelled, 3: failed */
#define EXPORT_FILE "export.zip"
#define IMPORT_FILE "import.zip"
static Ask s_picking;

static void ask_file(Ask what)
{
    std::string message;

    s_picking = what;
    if (what == ASK_IMPORT)
        android_pick(1, "");
    else if (save_export(EXPORT_FILE, message))
        android_pick(0, save_export_name().c_str());
    else
        saves_show("main", "#export", message);
}

static void poll_picker()
{
    const int answer = android_picked();

    if (!answer)
        return;
    s_ui->launch->Hide();
    s_ui->saves->Show();
    if (answer == 3)
        saves_show("main", "#export", "That didn't work: the file could not be copied. Your save hasn't changed.");
    else if (answer == 2)
        saves_show("main", "#export", "");
    else if (s_picking == ASK_IMPORT)
        import_from(IMPORT_FILE);
    else
        saves_show("main", "#back", "Your save was exported.");
    remove(EXPORT_FILE);
    remove(IMPORT_FILE);
}
#elif defined(_WIN32)
static void ask_file(Ask what)
{
    const Rml::String path = ask_path(what, what == ASK_EXPORT ? save_export_name() : "");

    if (what == ASK_EXPORT)
        export_to(path);
    else if (what == ASK_IMPORT)
        import_from(path);
    else
        sync_with(path);
}
#else
/* Linux has no file picker that is always there, least of all in the Deck's
 * Game Mode: this one works with a pad too. */
static void browse(const std::filesystem::path &to)
{
    std::error_code ec;
    std::vector<Rml::String> dirs, zips;
    const auto by_name = [](const Rml::String &a, const Rml::String &b) { return _stricmp(a.c_str(), b.c_str()) < 0; };

    for (std::filesystem::directory_iterator i(to, ec), end; !ec && i != end; i.increment(ec)) {
        std::error_code not_dir;
        const std::string name = i->path().filename().string();
        if (name[0] == '.')
            continue;
        if (i->is_directory(not_dir))
            dirs.push_back(name);
        else if (s_ui->browsing == ASK_IMPORT && i->path().extension() == ".zip")
            zips.push_back(name);
    }
    if (ec) {
        saves_show("browse", "", "That folder can't be opened.");
        return;
    }
    std::sort(dirs.begin(), dirs.end(), by_name);
    std::sort(zips.begin(), zips.end(), by_name);
    s_ui->here = to;
    s_ui->here_text = to.string();
    s_ui->dirs = dirs;
    s_ui->zips = zips;
    saves_show("browse", s_ui->browsing == ASK_IMPORT ? "#up" : "#use",
               s_ui->browsing == ASK_IMPORT && zips.empty() ? "There are no zip files in this folder." : "");
}

static void ask_file(Ask what)
{
    const char *home = getenv("HOME");
    std::error_code ec;
    std::filesystem::path from = what == ASK_SYNC_FOLDER ? sync_folder() : "";

    s_ui->browsing = what;
    if (!std::filesystem::is_directory(from, ec))
        from = home && *home ? home : "/";
    browse(from);
}
#endif

static void saves_back()
{
    if (s_ui->saves_mode == "ask") {
        answered("Not synced. You'll be asked again next time.");
    } else if (s_ui->saves_mode != "main") {
        saves_show("main", "#export", "");
    } else {
        s_ui->saves->Hide();
        s_ui->launch->Show();
        s_ui->launch->GetElementById("saves")->Focus();
    }
}

void SavesKeys::ProcessEvent(Rml::Event &event)
{
    if (event.GetParameter<int>("key_identifier", 0) == Rml::Input::KI_ESCAPE)
        saves_back();
}

static bool bind_saves()
{
    Rml::DataModelConstructor m = s_ui->context->CreateDataModel("saves");
    if (!m)
        return false;
    m.Bind("mode", &s_ui->saves_mode);
    m.Bind("help", &s_ui->saves_help);
    m.Bind("folder", &s_ui->folder);
    m.Bind("own_save_folder", &s_ui->own_save_folder);
    m.Bind("choices", &s_ui->choices);
    m.Bind("here", &s_ui->here_text);
    m.Bind("dirs", &s_ui->dirs);
    m.Bind("zips", &s_ui->zips);
    m.Bind("browsing", &s_ui->browsing);
    m.Bind("save", &s_ui->save_text);
    m.Bind("can_sync", &s_ui->can_sync);
    m.Bind("importing", &s_ui->importing);
    m.Bind("warning", &s_ui->warning);
    m.BindEventCallback("choose", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        ask_file(ASK_SYNC_FOLDER);
    });
    m.BindEventCallback("export", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        ask_file(ASK_EXPORT);
    });
    m.BindEventCallback("import", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        ask_file(ASK_IMPORT);
    });
    m.BindEventCallback("replace", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        std::string message;
        if (save_import(message))
            save_changed(message);
        else
            saves_show("main", "#import", message);
    });
    m.BindEventCallback("off", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        const bool ok = sync_folder_set("") != 0;
        saves_show("main", "#choose", ok ? "Sync is off. Your save stays on this device; the snapshots in the folder stay too."
                                        : "Could not save pso.ini.");
    });
    m.BindEventCallback("focus_usual", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        s_ui->saves_help = "The game plays from " + Rml::String(save_folder()) + ", which you chose before. This copies the "
                          "save to " + save_folder_usual() + " and plays from there.";
        s_ui->saves_model.DirtyVariable("help");
    });
    m.BindEventCallback("usual", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        std::string message;
        saves_to_usual_folder(message);
        saves_show("main", "#back", message);
    });
    /* The browser's; saves.rml names them on every platform. */
#if defined(_WIN32) || defined(__ANDROID__)
    for (const char *name : { "use", "up", "enter", "file" })
        m.BindEventCallback(name, [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {});
#else
    m.BindEventCallback("use", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        if (s_ui->browsing == ASK_EXPORT)
            export_to(s_ui->here.string());
        else
            sync_with(s_ui->here.string());
    });
    m.BindEventCallback("up", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        browse(s_ui->here.parent_path());
    });
    m.BindEventCallback("enter", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &args) {
        browse(s_ui->here / s_ui->dirs[args[0].Get<int>()]);
    });
    m.BindEventCallback("file", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &args) {
        import_from((s_ui->here / s_ui->zips[args[0].Get<int>()]).string());
    });
#endif
    m.BindEventCallback("pick", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &args) {
        std::string message;
        sync_choose(args[0].Get<int>(), message);
        gamertags_load();
        answered(message);
    });
    m.BindEventCallback("back", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        saves_back();
    });
    s_ui->saves_model = m.GetModelHandle();
    return true;
}

bool frontend_sync(bool play)
{
    std::string message;
    const SyncResult r = sync_start(message);

    gamertags_load();
    s_ui->play_next = play;
    if (r == SYNC_ASK) {
        ask_which_save();
        return true;
    }
    s_ui->started = play;
    frontend_status(Rml::StringUtilities::EncodeRml(message).c_str());
    return false;
}

/* ── Friends screen: rooms (rooms/rooms.h) ─────────────────── */

static const char s_code_letters[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";

void frontend_rooms(const RoomsApi *api) { s_rooms = api; }

static void friends_show(const char *mode, const char *focus, const char *help = "")
{
    s_ui->friends_mode = mode;
    s_ui->friends_help = help;
    s_ui->friends_focus = focus;
    s_ui->leaving = false;
    s_ui->friends_model.DirtyAllVariables();
}

/* What to press next, in each state of a room. */
static const char *room_focus()
{
    const RoomStatus &r = s_ui->room;

    if (r.state == ROOM_FAILED)
        return "#roomback";
    if (!s_ui->room_ready)
        return "#leave";
    return !s_ui->ingame ? "#go" : r.hosting ? "#copy" : "#roomback";
}

/* The room's state, which changes by itself. */
static void refresh_friends()
{
    RoomStatus now;

    if (!s_rooms)
        return;
    s_rooms->status(&now);
    if (!memcmp(&now, &s_ui->room, sizeof now))
        return;
    const bool moved = now.state != s_ui->room.state;
    s_ui->room = now;
    s_ui->room_ready = now.hosting ? now.state == ROOM_WAITING : now.state == ROOM_LINKED;
    s_ui->room_code = Rml::String(now.code, strnlen(now.code, 4)) + "-" + (strlen(now.code) > 4 ? now.code + 4 : "");
    s_ui->room_text = now.text;
    s_ui->people.clear();
    if (now.hosting)
        for (int i = 0; i < now.friends; i++)
            s_ui->people.push_back(now.names[i]);
    s_ui->friends_model.DirtyAllVariables();
    if (moved && s_ui->friends_mode == "room") {
        if (now.state == ROOM_OFF)
            friends_show("main", "#join");
        else
            s_ui->friends_focus = room_focus();
    }
}

static void open_friends()
{
    s_ui->launch->Hide();
    s_ui->settings->Hide();
    s_ui->friends->Show();
    refresh_friends();
    s_ui->can_host = s_rooms->server() != ROOM_SERVER_NONE;
    if (s_ui->room.state == ROOM_OFF)
        friends_show("main", s_ui->can_host ? "#host" : "#join");
    else
        friends_show("room", room_focus());
}

static void close_friends()
{
    Rml::ElementDocument *to = s_ui->ingame ? s_ui->settings : s_ui->launch;

    s_ui->friends->Hide();
    to->Show();
    to->GetElementById("friends")->Focus();
}

static const char *my_name() { return gamertag_count() ? gamertag_get(0)->name : "Player"; }

static void host_room()
{
    s_rooms->host(my_name());
    refresh_friends();
    friends_show("room", "#leave");
}

static Rml::String typed_code() { return s_ui->friends->GetElementById("code")->GetAttribute<Rml::String>("value", ""); }

static void type_code(const Rml::String &code)
{
    s_ui->friends->GetElementById("code")->SetAttribute("value", code);
}

static void join_room()
{
    char code[ROOM_CODE_LEN + 1];

    if (!s_rooms->read_code(typed_code().c_str(), code)) {
        s_ui->friends_help = "A code has 8 letters and digits, and never I, O, 0 or 1.";
        s_ui->friends_model.DirtyVariable("help");
        return;
    }
    s_rooms->join(code, my_name());
    refresh_friends();
    friends_show("room", "#leave");
}

static void friends_back()
{
    if (s_ui->friends_mode == "download")
        friends_show("main", "#host");
    else if (s_ui->friends_mode == "code")
        friends_show("main", "#join");
    else {
        if (s_ui->friends_mode == "room" && s_ui->room.state == ROOM_FAILED) {
            s_rooms->leave();
            refresh_friends();
            return;
        }
        close_friends();
    }
}

void FriendsKeys::ProcessEvent(Rml::Event &event)
{
    if (event.GetParameter<int>("key_identifier", 0) == Rml::Input::KI_ESCAPE)
        friends_back();
}

static bool bind_friends()
{
    Rml::DataModelConstructor m = s_ui->context->CreateDataModel("friends");
    if (!m)
        return false;
    for (const char *c = s_code_letters; *c; c++)
        s_ui->code_keys.push_back(Rml::String(1, *c));
    m.Bind("mode", &s_ui->friends_mode);
    m.Bind("help", &s_ui->friends_help);
    m.Bind("ingame", &s_ui->ingame);
    m.Bind("can_host", &s_ui->can_host);
    m.Bind("keys", &s_ui->code_keys);
    m.Bind("state", &s_ui->room.state);
    m.Bind("hosting", &s_ui->room.hosting);
    m.Bind("percent", &s_ui->room.percent);
    m.Bind("ready", &s_ui->room_ready);
    m.Bind("code", &s_ui->room_code);
    m.Bind("text", &s_ui->room_text);
    m.Bind("people", &s_ui->people);
    m.Bind("leaving", &s_ui->leaving);
    m.BindEventCallback("focus", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        s_ui->leaving = false;
        s_ui->friends_model.DirtyVariable("leaving");
    });
    m.BindEventCallback("host", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        if (s_rooms->server() == ROOM_SERVER_MISSING)
            friends_show("download", "#download");
        else
            host_room();
    });
    m.BindEventCallback("download", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        host_room();
    });
    m.BindEventCallback("join", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        type_code("");
#if defined(__ANDROID__)
        friends_show("code", "button.key");     /* the box would bring up the keyboard */
#else
        friends_show("code", "#code");
#endif
    });
    m.BindEventCallback("key", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &args) {
        const Rml::String code = typed_code();
        if (code.size() < ROOM_CODE_LEN)
            type_code(code + s_ui->code_keys[args[0].Get<int>()]);
        if (code.size() + 1 >= ROOM_CODE_LEN)
            s_ui->friends_focus = "#enter";
    });
    m.BindEventCallback("erase", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        const Rml::String code = typed_code();
        type_code(code.substr(0, code.empty() ? 0 : code.size() - 1));
    });
    m.BindEventCallback("enter", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        join_room();
    });
    /* Enter in the box. */
    m.BindEventCallback("typed", [](Rml::DataModelHandle, Rml::Event &event, const Rml::VariantList &) {
        if (event.GetParameter<bool>("linebreak", false))
            join_room();
    });
    m.BindEventCallback("play", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        close_friends();
        play();
    });
    m.BindEventCallback("copy", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        s_ui->system.SetClipboardText(s_ui->room_code);
        s_ui->friends_help = "Copied. Paste it in a message to your friends.";
        s_ui->friends_model.DirtyVariable("help");
    });
    /* Twice, if it cuts anybody off. */
    m.BindEventCallback("leave", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        if (!s_ui->leaving && (s_ui->room.friends || s_ui->room.state == ROOM_LINKED)) {
            s_ui->leaving = true;
            s_ui->friends_model.DirtyVariable("leaving");
            return;
        }
        s_rooms->leave();
        refresh_friends();
    });
    m.BindEventCallback("back", [](Rml::DataModelHandle, Rml::Event &, const Rml::VariantList &) {
        friends_back();
    });
    s_ui->friends_model = m.GetModelHandle();
    return true;
}

/* ── Setup screen ──────────────────────────────────────────── */
#if defined(_WIN32)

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
#endif

/* ── For the window ────────────────────────────────────────── */

/* A click beside the buttons takes the focus away, and the keys and pad could
 * not bring it back. */
static void keep_focus()
{
    Rml::Element *now = s_ui->context->GetFocusElement();

    if (now && (now->GetTagName() == "button" || now->GetTagName() == "input"))
        s_ui->focus = now;
    else if (s_ui->focus && s_ui->focus->GetOwnerDocument()->IsVisible())
        s_ui->focus->Focus();
}

bool frontend_visible()
{
    return s_ui->setup || s_ui->launch->IsVisible() || s_ui->settings->IsVisible() || s_ui->controls->IsVisible()
        || s_ui->gamertags->IsVisible() || s_ui->saves->IsVisible() || s_ui->friends->IsVisible();
}

#if !defined(_WIN32)
bool frontend_at_launch()
{
    return s_ui->launch->IsVisible();
}
#endif

void frontend_in_game()
{
    s_ui->ingame = true;
    s_ui->model.DirtyVariable("ingame");
    s_ui->controls_model.DirtyVariable("ingame");
    s_ui->friends_model.DirtyVariable("ingame");
    s_ui->from_settings = true;     /* there is no launch screen to go back to */
    s_ui->launch->Hide();
}

void frontend_paused(bool on)
{
    if (s_ui->paused == on)
        return;
    s_ui->paused = on;
    s_ui->model.DirtyVariable("paused");
    s_ui->controls_model.DirtyVariable("paused");
}

void frontend_in_session(bool on)
{
    if (s_ui)
        s_ui->in_session = on;
}

static bool load_screens(bool setup);

#if defined(_WIN32)
bool frontend_init(HWND hwnd, ID3D11Device *dev, bool setup)
{
    s_ui = std::make_unique<Frontend>(dev);
    s_ui->hwnd = hwnd;
    s_ui->system.SetWindow(hwnd);
    return load_screens(setup);
}
#else
bool frontend_init(SDL_Window *window, int (*read_pad)(int port, WindowPad *pad))
{
    s_ui = std::make_unique<Frontend>(window);
    s_ui->read_pad = read_pad;
    if (!s_ui->render) {            /* its shaders didn't build */
        s_ui.reset();
        return false;
    }
    return load_screens(false);
}
#endif

static bool load_screens(bool setup)
{
    Rml::SetFileInterface(&s_ui->files);
    Rml::SetSystemInterface(&s_ui->system);
    Rml::SetRenderInterface(&s_ui->render);
    Rml::SetTextInputHandler(&s_ui->ime);
    Rml::Initialise();
    if (Rml::LoadFontFace("ui/LatoLatin-Regular.ttf") && Rml::LoadFontFace("ui/LatoLatin-Bold.ttf"))
        s_ui->context = Rml::CreateContext("main", Rml::Vector2i(1, 1));
    if (setup) {
#if defined(_WIN32)
        if (s_ui->context && bind_setup())
            s_ui->setup = s_ui->context->LoadDocument("ui/setup.rml");
        if (!s_ui->setup) {
            frontend_shutdown();
            return false;
        }
        s_ui->setup->AddEventListener(Rml::EventId::Mousemove, &s_ui->hover);
        s_ui->setup->Show();
        return true;
#else
        frontend_shutdown();
        return false;
#endif
    }
    if (s_ui->context && bind_settings() && bind_controls() && bind_gamertags() && bind_saves()
        && bind_friends()) {
        s_ui->launch = s_ui->context->LoadDocument("ui/launch.rml");
        s_ui->settings = s_ui->context->LoadDocument("ui/settings.rml");
        s_ui->controls = s_ui->context->LoadDocument("ui/controls.rml");
        s_ui->gamertags = s_ui->context->LoadDocument("ui/gamertags.rml");
        s_ui->saves = s_ui->context->LoadDocument("ui/saves.rml");
        s_ui->friends = s_ui->context->LoadDocument("ui/friends.rml");
    }
    if (!s_ui->launch || !s_ui->settings || !s_ui->controls || !s_ui->gamertags || !s_ui->saves || !s_ui->friends) {
        frontend_shutdown();
        return false;
    }
    s_ui->launch->AddEventListener(Rml::EventId::Click, &s_ui->menu);
    s_ui->launch->AddEventListener(Rml::EventId::Mousemove, &s_ui->hover);
    s_ui->settings->AddEventListener(Rml::EventId::Mousemove, &s_ui->hover);
    s_ui->settings->AddEventListener(Rml::EventId::Keydown, &s_ui->keys);
    s_ui->controls->AddEventListener(Rml::EventId::Mousemove, &s_ui->hover);
    s_ui->controls->AddEventListener(Rml::EventId::Keydown, &s_ui->controls_keys);
    s_ui->gamertags->AddEventListener(Rml::EventId::Mousemove, &s_ui->hover);
    s_ui->gamertags->AddEventListener(Rml::EventId::Keydown, &s_ui->gamertags_keys);
    s_ui->saves->AddEventListener(Rml::EventId::Mousemove, &s_ui->hover);
    s_ui->saves->AddEventListener(Rml::EventId::Keydown, &s_ui->saves_keys);
    s_ui->friends->AddEventListener(Rml::EventId::Mousemove, &s_ui->hover);
    s_ui->friends->AddEventListener(Rml::EventId::Keydown, &s_ui->friends_keys);
    s_ui->has_rooms = s_rooms != nullptr;
    if (!s_rooms)
        s_ui->launch->GetElementById("friends")->SetProperty("display", "none");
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

#if !defined(_WIN32)
bool frontend_event(SDL_Event &ev)
{
    if (!s_ui)
        return false;
    /* A held key's repeats move the focus, but press nothing; in a text box they type. */
    const Rml::Element *focus = s_ui->context->GetFocusElement();
    const bool typing = focus && focus->GetTagName() == "input";
    const SDL_Keycode key = ev.type == SDL_KEYDOWN ? ev.key.keysym.sym : 0;
    const bool arrow = key == SDLK_LEFT || key == SDLK_RIGHT || key == SDLK_UP || key == SDLK_DOWN;
    if (ev.type == SDL_KEYDOWN && ev.key.repeat && !(arrow && s_ui->waiting < 0) && !typing)
        return true;
    if (s_ui->waiting >= 0 && waiting_event(ev))
        return true;
    if (ev.type == SDL_TEXTEDITING) {
        s_ui->ime.HandleEdit(ev.edit);
        return true;
    }
    return !RmlSDL::InputEventHandler(s_ui->context, s_ui->window, ev);
}
#else
bool frontend_message(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (!s_ui)
        return false;
    /* A held key's repeats move the focus, but press nothing; in a text box they type. */
    const Rml::Element *focus = s_ui->context->GetFocusElement();
    const bool typing = focus && focus->GetTagName() == "input";
    if (m == WM_KEYDOWN && (l & (1 << 30)) && !(w >= VK_LEFT && w <= VK_DOWN && s_ui->waiting < 0) && !typing)
        return true;
    if (s_ui->waiting >= 0 && waiting_message(m, w))
        return true;
    return !RmlWin32::WindowProcedure(s_ui->context, s_ui->ime, h, m, w, l);
}
#endif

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
    WORD now = 0;
    int codes[PAD_CODES] = {};

#if !defined(_WIN32)
    for (int i = 0; i < XUSER_MAX_COUNT; i++) {
        WindowPad p;
        int one[PAD_CODES];
        if (!s_ui->read_pad || !s_ui->read_pad(i, &p))
            continue;
        now |= (WORD)p.buttons;
        pad_pressed(one, p.buttons, p.lt, p.rt, p.lx, p.ly, p.rx, p.ry);
        for (int c = 0; c < PAD_CODES; c++)
            codes[c] = Rml::Math::Max(codes[c], one[c]);
    }
#else
    static int absent[XUSER_MAX_COUNT];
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
#endif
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
    if (a == FRONTEND_PLAY)
        s_ui->started = true;
    return a;
}

void frontend_status(const char *text)
{
    s_ui->launch->GetElementById("status")->SetInnerRML(text);
}

#if defined(_WIN32)
void frontend_draw(ID3D11RenderTargetView *rtv, int width, int height)
#else
void frontend_draw(int width, int height)
#endif
{
    const Rml::Vector2i size(width, height);

    /* Every frame: RmlUi's SDL event handler sets the context's size itself on a
     * resize, so that size can't tell whether the renderer has been given it. */
    s_ui->render.SetViewport(width, height);
    s_ui->context->SetDimensions(size);
    /* Laid out for 1280x960; the screens scale with the window, as the game's
     * picture does. */
    s_ui->context->SetDensityIndependentPixelRatio(Rml::Math::Min(width / 1280.0f, height / 960.0f));
    keep_focus();
#if defined(_WIN32)
    if (s_ui->setup) {
        refresh_setup();
    } else
#endif
    {
        refresh_rows();
        refresh_controls();
        refresh_friends();
#if defined(__ANDROID__)
        poll_picker();
#endif
    }
    s_ui->context->Update();
    if (!s_ui->settings_focus.empty() && s_ui->settings->IsVisible()) {
        s_ui->focus = nullptr;
        if (Rml::Element *e = s_ui->settings->QuerySelector(s_ui->settings_focus)) {
            e->Focus();
            s_ui->focus = e;
        }
        s_ui->settings_focus.clear();
    }
    if (!s_ui->tags_focus.empty()) {
        if (Rml::Element *e = s_ui->gamertags->QuerySelector(s_ui->tags_focus))
            e->Focus();
        s_ui->tags_focus.clear();
    }
    if (!s_ui->saves_focus.empty()) {
        if (Rml::Element *e = s_ui->saves->QuerySelector(s_ui->saves_focus))
            e->Focus();
        s_ui->saves_focus.clear();
    }
    if (!s_ui->friends_focus.empty() && s_ui->friends->IsVisible()) {
        if (Rml::Element *e = s_ui->friends->QuerySelector(s_ui->friends_focus))
            e->Focus();
        s_ui->friends_focus.clear();
    }
    s_ui->render.BeginFrame();
    s_ui->context->Render();
#if defined(_WIN32)
    s_ui->render.EndFrame(rtv);
#else
    s_ui->render.EndFrame();
#endif
}
