/*
 * analog_move.h -- the optional analog movement (pso.ini [Input] AnalogMovement).
 *
 * The Xbox port zeroes each stick axis under half tilt as it reads the pad
 * (0x00308D70), so a full tilt within 30 degrees of up, down, left or right
 * moves straight that way, and the slow walk under half tilt can't be reached.
 * The movement itself is analog: update_controllers (0x002D9800) turns the
 * sticks into an angle (atan2 and the camera's yaw) and a strength, which the
 * player follows unrounded. With the option on, that angle and strength come
 * from the raw stick, with one round dead zone instead. Everything else the
 * game takes from the stick (its axes, the stick's button bits for menus) stays
 * as the game makes it.
 */
#ifndef PSO_ANALOG_MOVE_H
#define PSO_ANALOG_MOVE_H

#include <stdint.h>

/* The host, from any thread: the option is on or off. */
void analog_move_enable(int on);

/* The game's thread, from the wrappers in recomp_manual.c. */
void analog_move_read(uint32_t handle, uint32_t state, uint32_t result);   /* after XInputGetState */
void analog_move_before_update(void);                                      /* update_controllers */
void analog_move_after_update(void);

/* The right stick's x for pad context 0-3, -1 to 1 past the same round dead zone, from the
 * last pad read. For the right-stick camera (analog_camera.c). */
double analog_move_right_x(int context);

#endif
