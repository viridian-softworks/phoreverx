/* The launch screen without a game behind it, to check that the frontend
 * builds and draws with each compiler.
 *
 *     frontend_test                  look at it
 *     frontend_test --shot out.bmp   save its picture without showing it
 */
#include "settings.h"
#include "window.h"
#include <shellapi.h>
#include <wchar.h>

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    WindowOptions o = { 0 };
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    (void)inst; (void)prev; (void)cmd; (void)show;
    if (argc == 3 && !wcscmp(argv[1], L"--shot"))
        o.shot = argv[2];
    if (!o.shot)
        settings_load();
    return window_main(NULL, &o);
}
