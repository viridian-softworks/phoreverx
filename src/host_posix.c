/**
 * POSIX host (Linux): the process entry point and the fault handler, as
 * host_win32.c is for Windows (sdk/docs/runtime/README.md, "POSIX hosts").
 *
 * The window is the SDK's SDL one (fb_present_sdl.c), which shows the frame in
 * guest memory; our Windows window and its screens (frontend/, guest_frame.c)
 * are not built here. Settings come from pso.ini (frontend/settings.c), which
 * the environment overrides, as on Windows; it is edited by hand here.
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>

#include "kernel/xbox_memory_layout.h"   /* xbox_PosixMmioFault */
#include "video/video_player.h"          /* xbox_HostWindowMain */

#include "analog_camera.h"
#include "analog_move.h"
#include "guest_frame.h"
#include "host.h"
#include "settings.h"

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

int main(int argc, char **argv)
{
    struct sigaction sa;

    (void)argc;
    (void)argv;
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    settings_load();
    settings_export();
    analog_move_enable(*setting_value(SET_ANALOG_MOVE) != '0');
    analog_camera_mode(camera_mode());
    pso_set_defaults();

    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    /* With RECOMP_FB_WINDOW set, opens the window on this thread and runs the
     * game on another; otherwise runs the game here. */
    return xbox_HostWindowMain(pso_boot);
}
