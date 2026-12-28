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

/* Optional zero-copy GPU shared-texture provider. */
typedef struct GuestSharedFrame {
    uintptr_t handle;      /* OS GPU shared texture handle (Win32 DXGI HANDLE), 0 if none */
    uint32_t  w, h;
    uint64_t  generation;  /* bumped whenever producer recreates shared textures */
} GuestSharedFrame;

typedef int (*GuestSharedProvider)(uint32_t fb_va, uint32_t pitch, GuestSharedFrame *out);
void guest_frame_set_shared_provider(GuestSharedProvider provider);
int  guest_frame_acquire_shared(GuestSharedFrame *out);
void guest_frame_disable_shared(void);

typedef int (*GuestInterpRenderer)(GuestSharedFrame *out);
void guest_frame_set_interp(int fps);   /* what the window shows a second, or 0 for off (1: on, rate unknown) */
int  guest_frame_get_interp(void);
int  guest_frame_interp_fps(void);
void guest_frame_set_interp_renderer(GuestInterpRenderer fn);
int  guest_frame_render_interp(GuestSharedFrame *out);

/* In-between frames as pixels (the Vulkan renderer's, for the Linux window):
 * 1 if it filled *buf (growing it) with *out_w x *out_h 0xAARRGGBB pixels; 2
 * to go on showing the last ones; 0 to show the newest frame (guest_frame_copy)
 * instead. Window thread only. */
typedef int (*GuestInterpPixels)(uint32_t **buf, uint32_t *cap, uint32_t *out_w, uint32_t *out_h);
void guest_frame_set_interp_pixels(GuestInterpPixels fn);
int  guest_frame_render_interp_pixels(uint32_t **buf, uint32_t *cap, uint32_t *out_w, uint32_t *out_h);

/* Desired internal render size (0,0 = unset; falls back to env/1x). */
void guest_frame_set_target_size(uint32_t w, uint32_t h);
int  guest_frame_get_target_size(uint32_t *w, uint32_t *h);

/* Desired display aspect ratio (e.g. 16.0f/9.0f; <= 0 resets to env/default 4:3). */
void  guest_frame_set_aspect(float aspect);
float guest_frame_get_aspect(void);

/* The HUD at the screen's edges at widescreen (pso.ini [Display] HudEdges): 1 on. */
void guest_frame_set_hud_edges(int on);
int  guest_frame_get_hud_edges(void);
/* How much further objects are drawn (pso.ini [Graphics] DrawDistance): 1 as on the Xbox. */
void  guest_frame_set_draw_distance(float scale);
float guest_frame_get_draw_distance(void);

/* The newest frame with the video overlay over it, 0xAARRGGBB.
 * Returns 0 until the game has shown one, -1 if dst_pixels < (*w)*(*h),
 * 1 on success, or 2 if unchanged since last copy (caller can reuse its
 * existing GPU texture without UpdateSubresource). Window thread only. */
int guest_frame_copy(uint32_t *dst, uint32_t dst_pixels, uint32_t *w, uint32_t *h);

/* Smoothed game flip rate and last frame's draw count. Returns 1 once flips
 * have occurred. */
int guest_frame_stats(float *out_fps, uint32_t *out_draws);

/* "<game> | FPS: n | draws: n", the rate since the last call. */
void guest_frame_title(wchar_t *out, int max);

#endif
