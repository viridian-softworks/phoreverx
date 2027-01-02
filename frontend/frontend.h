/* The RmlUi screens, drawn into whatever render target the window gives. */
#ifndef PSO_FRONTEND_H
#define PSO_FRONTEND_H

#if defined(_WIN32)
#include <windows.h>
#include <d3d11.h>
#else
#include <SDL.h>
#include "window.h"
#endif

enum FrontendAction { FRONTEND_NONE, FRONTEND_PLAY, FRONTEND_QUIT };

/* setup: the setup program's screen instead of the game's. */
#if defined(_WIN32)
bool frontend_init(HWND hwnd, ID3D11Device *dev, bool setup);
#else
/* With the window's OpenGL 3.3 context current. No setup program here. */
bool frontend_init(SDL_Window *window, int (*read_pad)(int port, WindowPad *pad));
#endif
void frontend_shutdown();

/* Before frontend_init: the rooms (rooms/rooms.h), for a program that has them. */
struct RoomsApi;
void frontend_rooms(const RoomsApi *api);

/* True when the screens used the message. While the controls screen waits for a
 * key, that is every key and mouse button. */
#if defined(_WIN32)
bool frontend_message(HWND h, UINT m, WPARAM w, LPARAM l);
#else
bool frontend_event(SDL_Event &ev);
#endif

/* Reads the pads; call once a frame while the window has the focus. They move
 * around the screens, and both stick clicks (L3+R3) open the settings over the game.
 * True while any button is held. */
bool frontend_poll_pads();

/* Whether a screen is up, and so has the input. */
bool frontend_visible();

/* The game has its first picture: the launch screen goes for good, and the
 * settings are drawn over the game from now on. */
void frontend_in_game();
void frontend_open_settings();
void frontend_paused(bool on);      /* the screens say that the game is paused */
void frontend_in_session(bool on);  /* whether the player is in an active gameplay session */
#if !defined(_WIN32)
bool frontend_at_launch();          /* the launch screen is up */
#endif

/* Once, before the game starts: the sync folder (savesync.h). play: --play. True if
 * it has a question for the player; then FRONTEND_PLAY follows the answer. */
bool frontend_sync(bool play);

/* What was chosen since the last call. */
FrontendAction frontend_action();

/* The line at the bottom of the launch screen. */
void frontend_status(const char *text);

#if defined(_WIN32)
void frontend_draw(ID3D11RenderTargetView *rtv, int width, int height);
#else
void frontend_draw(int width, int height);     /* into the bound framebuffer */
#endif

#endif
