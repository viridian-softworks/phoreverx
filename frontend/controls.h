/* Which key or button plays each control of an Xbox controller.
 *
 * A layout gives every control its keys (LAYOUT_KEYBOARD) or its buttons on a
 * real pad (LAYOUT_PAD), and is a section of pso.ini. Today every pad shares
 * one. To give players their own, add layouts here ("Controller 2"), and choose
 * between them where a port's input is read (host_win32.c) and on the screen
 * (Frontend::column). Plain C, so any host can use it. */
#ifndef PSO_CONTROLS_H
#define PSO_CONTROLS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The first eight are in the order of wButtons' bits, the next eight of
 * bAnalogButtons. */
enum {
    CTL_UP, CTL_DOWN, CTL_LEFT, CTL_RIGHT, CTL_START, CTL_BACK, CTL_LEFT_THUMB, CTL_RIGHT_THUMB,
    CTL_A, CTL_B, CTL_X, CTL_Y, CTL_BLACK, CTL_WHITE, CTL_LEFT_TRIGGER, CTL_RIGHT_TRIGGER,
    CTL_LS_UP, CTL_LS_DOWN, CTL_LS_LEFT, CTL_LS_RIGHT, CTL_RS_UP, CTL_RS_DOWN, CTL_RS_LEFT, CTL_RS_RIGHT,
    CONTROL_COUNT
};
extern const char *const g_control_labels[CONTROL_COUNT];

/* A code is what is pressed: on the keyboard a Windows virtual key (mouse
 * buttons too), on a pad 1 + the control in the same place, with the shoulders
 * as Black and White. 0 is nothing. */
#define KEY_CODES 256
#define PAD_CODES (CONTROL_COUNT + 1)
#define PAD_CODE(control) ((control) + 1)

/* How far each code is pressed. Keys and buttons are PRESS_FULL or 0. */
#define PRESS_FULL 32768

enum { LAYOUT_KEYBOARD, LAYOUT_PAD, LAYOUT_COUNT };
#define LAYOUT_SLOTS 2

typedef struct Layout {
    uint8_t code[CONTROL_COUNT][LAYOUT_SLOTS];
} Layout;

/* Back to the defaults, without saving. */
void layout_defaults(int layout);
int layout_save(int layout);            /* 0 if pso.ini can't be written */

/* An entry of pso.ini. 0 if it isn't a layout's. */
int layout_read(const char *section, const char *key, const char *value);

/* What a control is played with, "W, Numpad 8". Returns buf. */
const char *layout_text(int layout, int control, char *buf, int size);

/* Whether a code can be bound: it has a name and nothing else uses it. */
int layout_can_bind(int layout, int code);

/* Play a control with code. What had the code before takes what the control
 * had. 0 if it could not be saved; it holds until the program ends. */
int layout_bind(int layout, int control, int code);

/* Raise out[] to how far each control is pressed, given every code. */
void layout_resolve(int layout, const int *pressed, int out[CONTROL_COUNT]);

/* A pad's codes, from XInput's XINPUT_GAMEPAD. */
void pad_pressed(int pressed[PAD_CODES], unsigned buttons, int lt, int rt, int lx, int ly, int rx, int ry);

#ifdef __cplusplus
}
#endif
#endif
