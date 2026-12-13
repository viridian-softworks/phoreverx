/* PSO's finished frames, for the window to show. */
#ifndef PSO_GUEST_FRAME_H
#define PSO_GUEST_FRAME_H

#include <stdint.h>
#include <wchar.h>

/* Keep frames from now on. Without it (a headless run) they are dropped. */
void guest_frame_enable(void);

/* The newest frame with the video overlay over it, 640x480 0xAARRGGBB.
 * 0 until the game has shown one. Window thread only. */
int guest_frame_copy(uint32_t *dst);

/* "<game> | FPS: n | draws: n", the rate since the last call. */
void guest_frame_title(wchar_t *out, int max);

#endif
