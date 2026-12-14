/* Runs the guided setup (tools/setup_game.py) and follows its progress. */
#ifndef PSO_SETUP_RUN_H
#define PSO_SETUP_RUN_H

#include <windows.h>
#include <string>

enum SetupState { SETUP_CHOOSE, SETUP_WORKING, SETUP_FAILED, SETUP_DONE };

struct SetupStatus {
    SetupState state = SETUP_CHOOSE;
    int percent = 0;
    std::string text;           /* what it is doing, or what went wrong; UTF-8 */
};

/* Asks for the disc image. Empty if the player chose none. */
std::wstring setup_ask_iso(HWND owner);

void setup_start(const wchar_t *iso);

/* Ends it and everything it started. What it has finished stays on the disk. */
void setup_cancel();

/* Where it is now. Never waits; call it once a frame. */
const SetupStatus &setup_poll();

/* Starts the finished game. */
bool setup_play();
void setup_open_log();

#endif
