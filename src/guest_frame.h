/* PSO's finished frames, for the window to show. */
#ifndef PSO_GUEST_FRAME_H
#define PSO_GUEST_FRAME_H

#include <stdint.h>
#include <wchar.h>

/* Keep frames from now on. Without it (a headless run) they are dropped. */
void guest_frame_enable(void);

/* Optional high-res frame provider (e.g. from the GPU backend).
 * Returns 1 if it filled *buf (growing *buf/*cap if needed) with *out_w x *out_h
 * 0xAARRGGBB pixels; 0 to fall back to guest memory. */
typedef int (*GuestFrameProvider)(uint32_t fb_va, uint32_t pitch,
                                  uint32_t **buf, uint32_t *cap,
                                  uint32_t *out_w, uint32_t *out_h);
void guest_frame_set_provider(GuestFrameProvider provider);

/* Desired internal render size (0,0 = unset; falls back to env/1x). */
void guest_frame_set_target_size(uint32_t w, uint32_t h);
int  guest_frame_get_target_size(uint32_t *w, uint32_t *h);

/* Desired display aspect ratio (e.g. 16.0f/9.0f; <= 0 resets to env/default 4:3). */
void  guest_frame_set_aspect(float aspect);
float guest_frame_get_aspect(void);

/* The newest frame with the video overlay over it, 0xAARRGGBB.
 * Returns 0 until the game has shown one, -1 if dst_pixels < (*w)*(*h),
 * or 1 on success. Window thread only. */
int guest_frame_copy(uint32_t *dst, uint32_t dst_pixels, uint32_t *w, uint32_t *h);

/* "<game> | FPS: n | draws: n", the rate since the last call. */
void guest_frame_title(wchar_t *out, int max);

#endif
