/* The game's window: the launch screen, then the game's picture. Nothing here
 * knows the SDK, so frontend_test can build it without any game code. */
#ifndef PSO_WINDOW_H
#define PSO_WINDOW_H

#include <windows.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GAME_W 640
#define GAME_H 480

/* What the window needs from the game. All of it may be called only from the
 * window's thread, except run, which gets a thread of its own. */
typedef struct WindowGame {
    int  (*run)(void);                      /* the whole game; NULL: none here */
    int  (*copy_frame)(uint32_t *bgra);     /* GAME_W x GAME_H; 0: no picture yet */
    int  (*input)(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT *result);
                                            /* 1: the message was the game's */
    void (*title)(wchar_t *out, int max);   /* asked once a second */
    void (*closing)(void);                  /* just before the process ends */
} WindowGame;

typedef struct WindowOptions {
    int scale;                  /* times GAME_W x GAME_H, less if it won't fit */
    int fullscreen;             /* start borderless; F11 or Alt+Enter switch */
    int vsync;
    int sharp;                  /* scale with hard pixels, not smoothly */
    int skip_launch;            /* start the game at once */
    const wchar_t *shot;        /* save the launch screen here, unseen, and quit */
} WindowOptions;

/* Runs the window on the calling thread until it closes or the game returns,
 * and returns the exit code. Closing it while the game runs ends the process:
 * the game has no way to stop. */
int window_main(const WindowGame *game, const WindowOptions *options);

#ifdef __cplusplus
}
#endif
#endif
