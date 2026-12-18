/*
 * analog_camera.h -- the optional right-stick camera (pso.ini [Input] RightStickCamera).
 *
 * PSO's field camera (TCameraFollow, one per view) keeps its direction as one
 * 16-bit yaw. While the player moves it eases that yaw back behind them, and
 * the camera-reset trigger snaps it there. (Its swing-back after 250 idle
 * frames never happens: nothing counts them.) The stock Xbox game reads
 * nothing from the right stick in the field. With the option on, the right
 * stick turns the yaw:
 *   hybrid  the camera follows as usual except while the stick turns it, so it
 *           stays where it was turned while the player stands, and swings back
 *           behind them once they move;
 *   manual  it moves only when the stick turns it or the reset trigger snaps it.
 * The mouse turns it too (mouselook, host_win32.c), following the same mode;
 * with the stick off it acts as hybrid.
 */
#ifndef PSO_ANALOG_CAMERA_H
#define PSO_ANALOG_CAMERA_H

#include <stdint.h>

enum { ANALOG_CAMERA_OFF, ANALOG_CAMERA_HYBRID, ANALOG_CAMERA_MANUAL };

/* The host, from any thread. */
void analog_camera_mode(int mode);
void analog_camera_mouse(int32_t yaw);      /* add a turn, in yaw units (65536 a circle); + is right */

/* The game's thread, from the wrappers in recomp_manual.c. */
void analog_camera_before_run(uint32_t camera);                 /* TCameraFollow::run_task */
void analog_camera_after_follow(uint32_t camera, uint32_t yaw); /* update_follow_motion_state;
                                                                   yaw: the camera's before it */

#endif
