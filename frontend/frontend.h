/* The RmlUi screens, drawn into whatever render target the window gives. */
#ifndef PSO_FRONTEND_H
#define PSO_FRONTEND_H

#include <windows.h>
#include <d3d11.h>

enum FrontendAction { FRONTEND_NONE, FRONTEND_PLAY, FRONTEND_QUIT };

/* setup: the setup program's screen instead of the game's. */
bool frontend_init(HWND hwnd, ID3D11Device *dev, bool setup);
void frontend_shutdown();

/* True when the screens used the message. While the controls screen waits for a
 * key, that is every key and mouse button. */
bool frontend_message(HWND h, UINT m, WPARAM w, LPARAM l);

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

/* What was chosen since the last call. */
FrontendAction frontend_action();

/* The line at the bottom of the launch screen. */
void frontend_status(const char *text);

void frontend_draw(ID3D11RenderTargetView *rtv, int width, int height);

#endif
