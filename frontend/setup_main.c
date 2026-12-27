/* PhoreverX Setup: builds the game from the player's own disc image.
 *
 *     phoreverx_setup                     choose the disc image on the screen
 *     phoreverx_setup --iso pso.iso       start with this one
 *     phoreverx_setup --shot out.bmp      save the first screen without showing it
 */
#include "window.h"
#include <shellapi.h>
#include <wchar.h>

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    WindowOptions o = { 0 };
    int argc = 0, i;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    (void)inst; (void)prev; (void)cmd; (void)show;
    o.setup = 1;
    for (i = 1; i + 1 < argc; i += 2)
        if (!wcscmp(argv[i], L"--iso"))
            o.setup_iso = argv[i + 1];
        else if (!wcscmp(argv[i], L"--shot"))
            o.shot = argv[i + 1];
    return window_main(NULL, &o);
}
