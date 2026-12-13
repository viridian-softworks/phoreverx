/* The RmlUi screens, drawn into whatever render target the window gives. */
#ifndef PSO_FRONTEND_H
#define PSO_FRONTEND_H

#include <windows.h>
#include <d3d11.h>

enum FrontendAction { FRONTEND_NONE, FRONTEND_PLAY, FRONTEND_QUIT };

bool frontend_init(HWND hwnd, ID3D11Device *dev);
void frontend_shutdown();

/* True when the screens used the message. */
bool frontend_message(HWND h, UINT m, WPARAM w, LPARAM l);

/* Reads the pads; call once a frame while the window has the focus. */
void frontend_poll_pads();

/* What was chosen since the last call. */
FrontendAction frontend_action();

/* The line at the bottom of the launch screen. */
void frontend_status(const char *text);

void frontend_draw(ID3D11RenderTargetView *rtv, int width, int height, float dpi_scale);

#endif
