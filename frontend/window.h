/* The game's window: the launch screen, then the game's picture. Nothing here
 * knows the SDK, so frontend_test can build it without any game code. */
#ifndef PSO_WINDOW_H
#define PSO_WINDOW_H

#if defined(_WIN32)
#include <windows.h>
#else
#include <wchar.h>
union SDL_Event;
#endif
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GAME_W 640
#define GAME_H 480

/* What the window needs from the game. All of it may be called only from the
 * window's thread, except run, which gets a thread of its own. */
/* A pad as XInput's XINPUT_GAMEPAD gives it, for the screens. The Windows
 * window asks XInput itself; the SDL one asks the game (read_pad). */
typedef struct WindowPad {
    unsigned buttons;           /* XINPUT_GAMEPAD_* bits */
    int lt, rt;                 /* 0..255 */
    int lx, ly, rx, ry;         /* -32768..32767, up positive */
} WindowPad;

typedef struct WindowGame {
    int  (*run)(void);                      /* the whole game; NULL: none here */
    int  (*copy_frame)(uint32_t *bgra, uint32_t cap_pixels, uint32_t *w, uint32_t *h);
                                            /* 0: no picture yet; -1: cap too small (*w/*h set); 1: ok; 2: unchanged */
#if defined(_WIN32)
    int  (*input)(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT *result);
                                            /* 1: the message was the game's */
#else
    int  (*input)(const union SDL_Event *ev);   /* SDL window (window_sdl.cpp): 1: the event was the game's */
#endif
    void (*block_input)(int on);            /* the screens have the input */
    void (*title)(wchar_t *out, int max);   /* asked once a second */
    void (*closing)(void);                  /* just before the process ends */
    int  (*saving)(void);                   /* 1 while the game is at its saves: closing
                                               now could leave them half written */
    void (*set_resolution)(uint32_t w, uint32_t h);
                                            /* optional: desired internal render size */
    void (*set_aspect)(float aspect);       /* optional: desired display aspect ratio */
    int  (*acquire_shared)(uintptr_t *handle, uint32_t *w, uint32_t *h, uint64_t *generation);
                                            /* optional: zero-copy GPU shared texture */
    void (*disable_shared)(void);           /* optional: disable shared path on failure */
    int  (*stats)(float *fps, uint32_t *draws);
                                            /* optional: smoothed game FPS and draw count */
    void (*set_interp)(int fps);            /* optional: >30fps frame interpolation, and the rate
                                               shown (0: off, 1: on, rate unknown) */
    int  (*render_interp)(uintptr_t *handle, uint32_t *w, uint32_t *h, uint64_t *generation);
                                            /* optional: render/acquire interpolated shared frame */
    int  (*typing)(void);                   /* optional: 1 while the keys type into the game,
                                               which then has Esc too */
    int  (*pause)(int on);                  /* optional: a screen is up over the game, which stands still
                                               if it can; 1 while it does (never online) */
    const struct RoomsApi *rooms;           /* optional: rooms/rooms.h */
    int  (*in_session)(void);               /* optional: 1 while in an active gameplay session */
#if !defined(_WIN32)
    int  (*read_pad)(int port, struct WindowPad *pad);
                                            /* a pad for the screens to move with; 0: none there */
    void (*hold)(int on);                   /* optional: the app is in the background: the game stands still */
    void (*game_started)(void);             /* optional: on this thread, once the game's is made */
    int  (*interp_pixels)(uint32_t **buf, uint32_t *cap, uint32_t *w, uint32_t *h);
                                            /* optional: an in-between frame as 0xAARRGGBB pixels
                                               (realloc'd into *buf); 0: show the newest frame */
#endif
} WindowGame;

typedef struct WindowOptions {
    int skip_launch;            /* start the game at once */
    const wchar_t *shot;        /* save the first screen here, unseen, and quit */
    int setup;                  /* the setup screen, instead of the launch screen */
    const wchar_t *setup_iso;   /* the disc image to start the setup with, or NULL */
} WindowOptions;

/* Runs the window on the calling thread until it closes or the game returns,
 * and returns the exit code. The display settings are settings.h's, followed as
 * they change. Closing it while the game runs ends the process:
 * the game has no way to stop. */
int window_main(const WindowGame *game, const WindowOptions *options);

#ifdef __cplusplus
}
#endif
#endif
