#if defined(_MSC_VER)
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "controls.h"
#include "gamertags.h"
#include "ini.h"
#include "settings.h"

#if !defined(_WIN32)
#define _putenv_s(name, value) setenv(name, value, 1)
#endif

static const SettingChoice s_off_on[] = { { "0", "Off" }, { "1", "On" }, { 0 } };
/* As the Xbox numbers them. */
static const SettingChoice s_languages[] = {
    { "1", "English" }, { "2", "Japanese" }, { "3", "German" }, { "4", "French" }, { "5", "Spanish" }, { 0 }
};
static const SettingChoice s_scales[] = {
    { "1", "640 x 480" }, { "2", "1280 x 960" }, { "3", "1920 x 1440" }, { "4", "2560 x 1920" },
    { "5", "3200 x 2400" }, { "6", "3840 x 2880" }, { "7", "4480 x 3360" }, { "8", "5120 x 3840" }, { 0 }
};
static const SettingChoice s_aspects[] = {
    { "4:3", "4:3 (Original)" },
    { "16:9", "16:9 (Widescreen)" },
    { "16:10", "16:10" },
    { "21:9", "21:9 (Ultrawide)" },
    { "window", "Match window" },
    { 0 }
};
static const SettingChoice s_filters[] = { { "linear", "Smooth" }, { "point", "Sharp" }, { 0 } };
static const SettingChoice s_internal_scales[] = {
    { "1", "1x (640 x 480)" },
    { "2", "2x (1280 x 960)" },
    { "3", "3x (1920 x 1440)" },
    { "4", "4x (2560 x 1920)" },
    { "5", "5x (3200 x 2400)" },
    { "6", "6x (3840 x 2880)" },
    { "window", "Match window" },
    { 0 }
};
static const SettingChoice s_frame_rates[] = {
    { "30", "30 FPS (Original)" },
    { "60", "60 FPS (Interpolated)" },
    { "120", "120 FPS (Interpolated)" },
    { "monitor", "Match monitor (Interpolated)" },
    { 0 }
};
static const SettingChoice s_aniso[] = {
    { "1", "Off" }, { "2", "2x" }, { "4", "4x" }, { "8", "8x" }, { "16", "16x" }, { 0 }
};

static const SettingChoice s_draw_distances[] = {
    { "1", "Original" }, { "1.5", "1.5x" }, { "2", "2x" }, { "3", "3x" }, { 0 }
};

static const SettingChoice s_hud_fonts[] = { { "original", "Original" }, { "clean", "Clean" }, { 0 } };

/* Each preset is a choice of SET_PRESET, and a column of s_preset_values. */
static const SettingChoice s_cameras[] = { { "off", "Off" }, { "hybrid", "Hybrid" }, { "manual", "Manual" }, { 0 } };

static const SettingChoice s_mouse_speeds[] = {
    { "off", "Off" }, { "slow", "Slow" }, { "medium", "Medium" }, { "fast", "Fast" }, { 0 }
};

static const SettingChoice s_presets[] = { { "pure", "Pure (Original)" }, { "enhanced", "Enhanced" }, { 0 } };
#define PRESET_COUNT 2
static const struct {
    int setting;
    const char *value[PRESET_COUNT];
} s_preset_values[] = {
    { SET_ASPECT_RATIO,   { "4:3", "window" } },
    { SET_INTERNAL_SCALE, { "1", "window" } },
    { SET_FRAME_RATE,     { "30", "monitor" } },
    { SET_ANISOTROPY,     { "1", "16" } },
    { SET_HUD_FONT,       { "original", "clean" } },
    { SET_ANALOG_MOVE,    { "0", "1" } },
    { SET_ANALOG_CAMERA,  { "off", "hybrid" } },
};
#define PRESET_VALUES (int)(sizeof s_preset_values / sizeof s_preset_values[0])

const Setting g_settings[SETTING_COUNT] = {
    [SET_PRESET] = { "Enhancements", NULL, NULL, "custom", "Preset",
        "Pure is exactly as on the Xbox. Enhanced turns on widescreen, a sharper picture, a clean HUD font, smooth "
        "motion, analog movement and the right stick camera. Changing one of those makes it Custom.", 0, s_presets },
    [SET_MENU_PAUSE] = { "Enhancements", "PauseInMenu", "RECOMP_MENU_PAUSE", "0", "Pause in this menu",
        "Pauses the game while this menu is open over it. Online the game always goes on.", 0, s_off_on },
    [SET_LANGUAGE] = { "Game", "Language", "RECOMP_LANGUAGE", "1", "Language",
        "The language PSO is in. On the Xbox it was the console's.", 1, s_languages },
    [SET_FULLSCREEN] = { "Display", "Fullscreen", "RECOMP_FULLSCREEN", "0", "Fullscreen",
        "F11 and Alt+Enter switch too.", 0, s_off_on },
    [SET_WINDOW_SCALE] = { "Display", "WindowScale", "RECOMP_WINDOW_SCALE", "2", "Window size",
        "The largest that fits is used if this one doesn't.", 0, s_scales },
    [SET_ASPECT_RATIO] = { "Display", "AspectRatio", "RECOMP_DISPLAY_ASPECT", "4:3", "Aspect ratio",
        "Wider shows more of the 3D world while keeping menus at 4:3. 4:3 is as on the Xbox.", 0, s_aspects },
    /* A local switch: only this screen's picture changes. */
    [SET_HUD_EDGES] = { "Display", "HudEdges", "RECOMP_HUD_EDGES", "0", "HUD at screen edges",
        "When wider than 4:3, moves the HP box to the left edge and the radar and action palette to the right. "
        "Menus stay in the middle. Off keeps the whole HUD in the middle 4:3, as on the Xbox.", 0, s_off_on },
    [SET_VSYNC] = { "Display", "VSync", "RECOMP_PRESENT_VSYNC", "1", "VSync",
        "Waits for the monitor, so the picture doesn't tear.", 0, s_off_on },
    [SET_FILTER] = { "Display", "Filter", "RECOMP_PRESENT_FILTER", "linear", "Picture scaling",
        "How the game's 640 x 480 picture is enlarged: smoothly, or with hard pixels.", 0, s_filters },
    [SET_SHOW_FPS] = { "Display", "ShowFPS", "RECOMP_SHOW_FPS", "0", "FPS counter",
        "Shows the game's frame rate in the corner of the screen.", 0, s_off_on },
    [SET_INTERNAL_SCALE] = { "Graphics", "InternalScale", "RECOMP_GPUBE_SCALE", "1", "Internal resolution",
        "Resolution the game draws at. Higher is sharper; 1x is as on the Xbox.", 0, s_internal_scales },
    [SET_FRAME_RATE] = { "Graphics", "FrameRate", "RECOMP_FRAME_RATE", "30", "Frame rate",
        "Smooths 3D motion above 30 FPS by interpolating between game frames. 30 FPS is as on the Xbox.", 0, s_frame_rates },
    [SET_ANISOTROPY] = { "Graphics", "Anisotropy", "RECOMP_GPUBE_ANISO", "1", "Anisotropic filtering",
        "Keeps floors sharp into the distance. Off is as on the Xbox.", 1, s_aniso },
    [SET_HUD_FONT] = { "Graphics", "HudFont", "RECOMP_HUD_FONT", "original", "HUD font",
        "Letters and numbers of the HUD, names and damage. Clean draws them anew, sharp at any resolution. "
        "Original is as on the Xbox, rough edges included.", 0, s_hud_fonts },
    /* A local switch: only this screen's picture changes (pass 87). */
    [SET_DRAW_DISTANCE] = { "Graphics", "DrawDistance", "RECOMP_DRAW_DISTANCE", "1", "Object draw distance",
        "How far away enemies, boxes and other objects are drawn. Further costs some graphics speed; "
        "enemies that appear when you enter a room still appear then. Original is as on the Xbox.", 0, s_draw_distances },
    [SET_KEYBOARD] = { "Input", "Keyboard", "RECOMP_KEYBOARD", "1", "Keyboard as controller 1",
        "Lets the keyboard play as controller 1.", 0, s_off_on },
    [SET_RUMBLE] = { "Input", "Rumble", "RECOMP_RUMBLE", "1", "Rumble",
        "Lets the game shake the controller.", 1, s_off_on },
    [SET_ANALOG_MOVE] = { "Input", "AnalogMovement", "RECOMP_ANALOG_MOVEMENT", "0", "Analog movement",
        "Moves the way the stick points and walks at a light tilt, as on the GameCube. "
        "Off is as on the Xbox, which keeps to up, down, left or right near them.", 0, s_off_on },
    [SET_ANALOG_CAMERA] = { "Input", "RightStickCamera", "RECOMP_RIGHT_STICK_CAMERA", "off", "Right stick camera",
        "Turns the camera. Hybrid: it stays where you turn it until you move, then follows you again. "
        "Manual: it never follows; it moves only when you turn or reset it. Off is as on the Xbox.", 0, s_cameras },
    [SET_MOUSE_CAMERA] = { "Input", "MouseCamera", "RECOMP_MOUSE_CAMERA", "off", "Mouse camera",
        "Turns the camera with the mouse, which the game keeps hidden in its window until Esc or another "
        "window. Follows the right stick camera's Manual; otherwise as Hybrid.", 0, s_mouse_speeds },
};

static char s_value[SETTING_COUNT][32];     /* empty: the default */

/* [Online] Server: free text, so not one of the choices above. src/xnet_shim.c reads it. */
#define SERVER_ENV "PSO_SERVER"
#define SERVER_DEF "127.0.0.1:9500"
static char s_server[256];
static int s_server_read, s_server_given;
/* [Online] Relay, likewise; rooms/rooms.cpp reads it. */
#define RELAY_ENV "PSO_ROOM_RELAY"
static char s_relay[256];
static int s_relay_read;
/* [Online] Trackers, likewise: replaces rooms.cpp's own list when set. */
#define TRACKERS_ENV "PSO_ROOM_TRACKERS"
static char s_trackers[256];
static int s_trackers_read;

static int server_read(const char *section, const char *key, const char *value)
{
    if (!ini_same(section, "Online"))
        return 0;
    if (ini_same(key, "Relay")) {
        snprintf(s_relay, sizeof s_relay, "%s", value);
        s_relay_read = 1;
        return 1;
    }
    if (ini_same(key, "Trackers")) {
        snprintf(s_trackers, sizeof s_trackers, "%s", value);
        s_trackers_read = 1;
        return 1;
    }
    if (!ini_same(key, "Server"))
        return 0;
    snprintf(s_server, sizeof s_server, "%s", value);
    s_server_read = 1;
    return 1;
}

/* The preset every one of its settings matches, or "Custom". */
static const char *preset_now(void)
{
    int p, i;

    for (p = 0; p < PRESET_COUNT; p++) {
        for (i = 0; i < PRESET_VALUES; i++)
            if (!ini_same(setting_value(s_preset_values[i].setting), s_preset_values[i].value[p]))
                break;
        if (i == PRESET_VALUES)
            return s_presets[p].value;
    }
    return "Custom";
}

const char *setting_value(int i)
{
    if (i == SET_PRESET)
        return preset_now();
    return *s_value[i] ? s_value[i] : g_settings[i].def;
}

static int save(int i)
{
    const SettingChoice *c;
    char comment[400];
    int n;

    if (!g_settings[i].key)
        return 1;
    n = snprintf(comment, sizeof comment, "%s\n", g_settings[i].help);
    for (c = g_settings[i].choices; c->value; c++)
        n += snprintf(comment + n, sizeof comment - n, "%s%s = %s",
                      c == g_settings[i].choices ? "" : ", ", c->value, c->name);
    return ini_write(g_settings[i].section, g_settings[i].key, setting_value(i), comment);
}

static void read_entry(const char *section, const char *key, const char *value)
{
    int i;

    if (layout_read(section, key, value) || save_folder_read(section, key, value) ||
        server_read(section, key, value))
        return;
    for (i = 0; i < SETTING_COUNT; i++)
        if (g_settings[i].key && ini_same(section, g_settings[i].section) && ini_same(key, g_settings[i].key)) {
            if (!getenv(g_settings[i].env))
                snprintf(s_value[i], sizeof s_value[i], "%s", value);
            return;
        }
    fprintf(stderr, "[SETTINGS] %s: unknown setting [%s] %s\n", INI_FILE, section, key);
}

void settings_load(void)
{
    int i;

    for (i = 0; i < LAYOUT_COUNT; i++)
        layout_defaults(i);
    s_server_given = getenv(SERVER_ENV) != NULL;
    if (!ini_read(read_entry))
        for (i = 0; i < SETTING_COUNT && save(i); i++)
            ;
    if (!s_server_read) {
        snprintf(s_server, sizeof s_server, "%s", SERVER_DEF);
        ini_write("Online", "Server", SERVER_DEF,
                  "The PSO server ONLINE GAME connects to: host or host:port (port 9500 if left out). "
                  "In a friend's room it is that room's instead.");
    }
    if (!s_relay_read)
        ini_write("Online", "Relay", "",
                  "For rooms, if your network and a friend's can't be joined directly: a TURN server of your own, as "
                  "turn:user:password@host:port. One of the two needs it.");
    if (!s_trackers_read)
        ini_write("Online", "Trackers", "",
                  "For rooms: the WebTorrent trackers (wss://...) that bring friends together, separated by spaces. "
                  "Empty uses the built-in ones. Friends must share at least one, so change it only together.");
    for (i = 0; i < SETTING_COUNT; i++) {
        const char *e = g_settings[i].env ? getenv(g_settings[i].env) : NULL;
        if (e)
            snprintf(s_value[i], sizeof s_value[i], "%s", e);
    }
    gamertags_load();
}

void settings_export(void)
{
    int i;
    for (i = 0; i < SETTING_COUNT; i++)
        if (g_settings[i].env)
            _putenv_s(g_settings[i].env, setting_value(i));
    if (!s_server_given && *s_server)
        _putenv_s(SERVER_ENV, s_server);
    if (!getenv(RELAY_ENV) && *s_relay)
        _putenv_s(RELAY_ENV, s_relay);
    if (!getenv(TRACKERS_ENV) && *s_trackers)
        _putenv_s(TRACKERS_ENV, s_trackers);
    gamertags_export();
}

int setting_change(int setting, const char *value)
{
    if (setting == SET_PRESET) {
        int p, i, saved = 1;
        for (p = 0; p < PRESET_COUNT; p++)
            if (ini_same(value, s_presets[p].value))
                for (i = 0; i < PRESET_VALUES; i++)
                    saved &= setting_change(s_preset_values[i].setting, s_preset_values[i].value[p]);
        return saved;
    }
    snprintf(s_value[setting], sizeof s_value[setting], "%s", value);
    return save(setting);
}
