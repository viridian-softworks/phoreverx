/**
 * POSIX host (Linux): the process entry point and the fault handler, as
 * host_win32.c is for Windows (sdk/docs/runtime/README.md, "POSIX hosts").
 *
 * With RECOMP_FB_WINDOW set the window is ours (frontend/window_sdl.cpp): the
 * launch, settings, controls and gamertags screens over the guest's frame,
 * which the SDK's flip hands over (fb_present_sdl.c). The pads and keyboard
 * go through the controls screen's layouts, as in host_win32.c.
 * RECOMP_FRONTEND=0 keeps the SDK's plain SDL window instead. Settings come
 * from pso.ini (frontend/settings.c), which the environment overrides.
 */

#include <SDL.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <ucontext.h>
#include <wchar.h>

#include "kernel/xbox_memory_layout.h"   /* xbox_PosixMmioFault */
#include "video/video_player.h"          /* xbox_HostWindowMain, xbox_FramebufferWindow* */
#include "input/keyboard.h"
#include "input/keyboard_sdl.h"
#include "input/xinput_xbox.h"
#include "usb/usb_gamepad.h"
#include "platform/recomp_exit_hook.h"

#include "analog_camera.h"
#include "analog_move.h"
#include "controls.h"
#include "guest_frame.h"
#include "host.h"
#include "settings.h"
#include "window.h"

/* Trapped hardware registers (APU, AC'97, USB OHCI) fault here and are
 * emulated; anything else is a crash, reported by the default action. */
static void on_fault(int sig, siginfo_t *si, void *uc)
{
    if (xbox_PosixMmioFault(uc, (uintptr_t)si->si_addr))
        return;
    fprintf(stderr, "[HOST] signal %d at %p\n", sig, si->si_addr);
    signal(sig, SIG_DFL);
}

/* guest_frame.c's, which this host does not build: the widescreen hack's
 * display aspect. The SDL window shows 4:3. */
float guest_frame_get_aspect(void)
{
    return 4.0f / 3.0f;
}

/* pso.ini [Input] RightStickCamera, as host_win32.c reads it. */
static int camera_mode(void)
{
    const char *v = setting_value(SET_ANALOG_CAMERA);
    return (*v | 32) == 'h' ? ANALOG_CAMERA_HYBRID : (*v | 32) == 'm' ? ANALOG_CAMERA_MANUAL : ANALOG_CAMERA_OFF;
}

/* ── Our window (frontend/window_sdl.cpp) ─────────────────────────────── */

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

/* A screen has the input: the game sees pads nobody touches. */
static volatile int s_blocked;

/* Mouselook ([Input] MouseCamera), as host_win32.c's: while the game has the
 * window and no screen is up, SDL's relative mode hides the cursor and holds
 * it, and the mouse's movement turns the camera (analog_camera.c). Esc (the
 * settings screen) or another window lets the mouse go; moving it over the
 * window or clicking takes it back. All on the window's thread. */
static int s_mouse_held;
static double s_mouse_rest;             /* the turn not yet passed on, under a yaw unit */

static double mouse_speed(void)         /* yaw units a count, 0: off */
{
    const char *v = setting_value(SET_MOUSE_CAMERA);
    const double degrees = (*v | 32) == 's' ? 0.04 : (*v | 32) == 'm' ? 0.08 : (*v | 32) == 'f' ? 0.15 : 0.0;
    return degrees * 65536.0 / 360.0;
}

static void mouse_release(void)
{
    if (s_mouse_held) {
        s_mouse_held = 0;
        SDL_SetRelativeMouseMode(SDL_FALSE);
    }
}

static void mouse_take(Uint32 window_id)
{
    SDL_Window *w = SDL_GetWindowFromID(window_id);

    if (s_mouse_held || s_blocked || mouse_speed() == 0.0 || !w
            || !(SDL_GetWindowFlags(w) & SDL_WINDOW_INPUT_FOCUS))
        return;
    if (SDL_SetRelativeMouseMode(SDL_TRUE) == 0) {
        s_mouse_held = 1;
        s_mouse_rest = 0.0;
    }
}

static int game_input(const SDL_Event *ev)
{
    /* Keys and mouse buttons into the table read_pad reads; a lost focus
     * lets them all go. */
    xbox_InputSdlEvent(ev);
    switch (ev->type) {
    case SDL_MOUSEMOTION:
        if (s_mouse_held && mouse_speed() == 0.0) {
            mouse_release();                    /* turned off in the settings */
        } else if (s_mouse_held) {
            const double turn = ev->motion.xrel * mouse_speed() + s_mouse_rest;
            const int32_t whole = (int32_t)turn;
            s_mouse_rest = turn - whole;
            if (whole)
                analog_camera_mouse(whole);
        } else {
            mouse_take(ev->motion.windowID);
        }
        return 1;
    case SDL_MOUSEBUTTONDOWN:
        mouse_take(ev->button.windowID);
        return 1;
    case SDL_WINDOWEVENT:
        if (ev->window.event == SDL_WINDOWEVENT_FOCUS_LOST
                || ev->window.event == SDL_WINDOWEVENT_MINIMIZED)
            mouse_release();
        return 0;
    default:
        return 1;
    }
}

static SHORT stick(int v)
{
    return (SHORT)(v > 32767 ? 32767 : v);
}

/* An SDL pad as XInput's buttons, for the layouts (controls.c) and the screens:
 * A, B, X, Y, then black and white as the shoulders, as the SDK maps them. */
static void to_xinput(const XBOX_GAMEPAD *g, WindowPad *p)
{
    static const unsigned bits[6] = { 0x1000, 0x2000, 0x4000, 0x8000, 0x0100, 0x0200 };
    int i;

    p->buttons = g->wButtons & 0xFFu;           /* D-pad, Start, Back, thumbs: the same bits */
    for (i = XBOX_BUTTON_A; i <= XBOX_BUTTON_WHITE; i++)
        if (g->bAnalogButtons[i] >= 128)
            p->buttons |= bits[i];
    p->lt = g->bAnalogButtons[XBOX_BUTTON_LTRIGGER];
    p->rt = g->bAnalogButtons[XBOX_BUTTON_RTRIGGER];
    p->lx = g->sThumbLX;
    p->ly = g->sThumbLY;
    p->rx = g->sThumbRX;
    p->ry = g->sThumbRY;
}

/* For the screens to move with. */
static int screen_pad(int port, WindowPad *p)
{
    XBOX_INPUT_STATE st;

    if (xbox_InputGetPadState((DWORD)port, &st) != ERROR_SUCCESS)
        return 0;
    to_xinput(&st.Gamepad, p);
    return 1;
}

/* A port's pad, through the player's layouts, as host_win32.c's read_pad. Port
 * n is SDL's pad n, and the keyboard plays on the first. */
static DWORD read_pad(DWORD port, XBOX_INPUT_STATE *state)
{
    const int keyboard = port == 0 && *setting_value(SET_KEYBOARD) != '0';
    static DWORD packet;
    XBOX_INPUT_STATE pad;
    XBOX_GAMEPAD *g = &state->Gamepad;
    int in[CONTROL_COUNT] = { 0 }, c;
    const DWORD result = xbox_InputGetPadState(port, &pad);

    analog_move_enable(*setting_value(SET_ANALOG_MOVE) != '0');     /* as the settings change */
    analog_camera_mode(camera_mode());
    memset(state, 0, sizeof *state);
    state->dwPacketNumber = ++packet;
    if (result == ERROR_SUCCESS) {
        WindowPad p;
        int pressed[PAD_CODES];

        to_xinput(&pad.Gamepad, &p);
        pad_pressed(pressed, p.buttons, p.lt, p.rt, p.lx, p.ly, p.rx, p.ry);
        layout_resolve(LAYOUT_PAD, pressed, in);
    }
    if (keyboard) {
        int pressed[KEY_CODES];

        for (c = 0; c < KEY_CODES; c++)
            pressed[c] = xbox_FramebufferKeyDown(c) ? PRESS_FULL : 0;
        layout_resolve(LAYOUT_KEYBOARD, pressed, in);
    }
    if (!s_blocked) {
        for (c = CTL_UP; c <= CTL_RIGHT_THUMB; c++)
            if (in[c] >= PRESS_FULL / 2)
                g->wButtons |= (WORD)(1 << c);
        for (c = CTL_A; c <= CTL_WHITE; c++)
            g->bAnalogButtons[c - CTL_A] = in[c] >= PRESS_FULL / 2 ? 255 : 0;
        for (c = CTL_LEFT_TRIGGER; c <= CTL_RIGHT_TRIGGER; c++)
            g->bAnalogButtons[c - CTL_A] = (BYTE)(in[c] >= 255 * 128 ? 255 : in[c] / 128);
        g->sThumbLX = stick(in[CTL_LS_RIGHT] - in[CTL_LS_LEFT]);
        g->sThumbLY = stick(in[CTL_LS_UP] - in[CTL_LS_DOWN]);
        g->sThumbRX = stick(in[CTL_RS_RIGHT] - in[CTL_RS_LEFT]);
        g->sThumbRY = stick(in[CTL_RS_UP] - in[CTL_RS_DOWN]);
    }
    return keyboard ? ERROR_SUCCESS : result;
}

static void block_input(int on)
{
    __atomic_store_n(&s_blocked, on, __ATOMIC_SEQ_CST);
    xbox_InputKeysClear();
    if (on)
        mouse_release();
}

static void game_closing(void)
{
    recomp_exit_hook_run("window");
}

/* When the game last opened, made or deleted anything of its saves, as in
 * host_win32.c: a save is many steps, so "recently" is what counts. */
#define SAVE_QUIET_MS 2000
static volatile uint32_t s_save_touched;

static void watch_path(const char *xbox_path)
{
    const char *p;
    for (p = xbox_path; *p; p++)
        if (!strncasecmp(p, "\\UDATA", 6)) {
            __atomic_store_n(&s_save_touched, now_ms() | 1, __ATOMIC_RELAXED);
            return;
        }
}

static int game_saving(void)
{
    const uint32_t t = __atomic_load_n(&s_save_touched, __ATOMIC_RELAXED);
    return t && now_ms() - t < SAVE_QUIET_MS;
}

/* "<XBE title> | FPS: n", as the SDK's window shows it; asked once a second. */
static void game_title(wchar_t *out, int max)
{
    static uint64_t flips_then;
    static uint32_t then;
    const uint32_t now = now_ms();
    uint32_t draws;
    const uint64_t flips = xbox_FramebufferWindowFlips(&draws);
    const double fps = then && now != then ? (double)(flips - flips_then) * 1000.0 / (double)(now - then) : 0.0;

    swprintf(out, (size_t)max, L"%s | FPS: %.1f", xbox_FramebufferWindowTitle(), fps);
    flips_then = flips;
    then = now;
}

static int run_window(int skip_launch)
{
    static WindowGame game;
    WindowOptions o = { 0 };

    game.run = pso_boot;
    game.input = game_input;
    game.block_input = block_input;
    game.title = game_title;
    game.closing = game_closing;
    game.saving = game_saving;
    game.read_pad = screen_pad;
    o.skip_launch = skip_launch;
    usb_gamepad_set_source(read_pad);
    return window_main(&game, &o);
}

static int env_on(const char *name)
{
    const char *e = getenv(name);
    return e && *e && *e != '0';
}

int main(int argc, char **argv)
{
    struct sigaction sa;
    int play = 0, i;

    for (i = 1; i < argc; i++)
        play |= !strcmp(argv[i], "--play");
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    settings_load();
    settings_export();
    analog_move_enable(*setting_value(SET_ANALOG_MOVE) != '0');
    analog_camera_mode(camera_mode());
    pso_set_defaults();
    {
        extern void (*g_xbox_path_hook)(const char *xbox_path);
        g_xbox_path_hook = watch_path;
    }

    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    /* With RECOMP_FB_WINDOW set, opens the window on this thread and runs the
     * game on another (--play: at once, without the launch screen); otherwise
     * runs the game here. */
    if (getenv("RECOMP_FB_WINDOW") && !env_on("RECOMP_HEADLESS")
            && (!getenv("RECOMP_FRONTEND") || env_on("RECOMP_FRONTEND")))
        return run_window(play);
    return xbox_HostWindowMain(pso_boot);
}
