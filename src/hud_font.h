/* The clean HUD font (pso.ini [Graphics] HudFont): the sheet with the letters of the HUD drawn anew,
 * at the resolution the game is drawn at. For both renderers. */
#ifndef PSO_HUD_FONT_H
#define PSO_HUD_FONT_H

#include <stdint.h>
#include "nv2a_backend.h"

/* On or off, as the setting changes. */
void hud_font_enable(int on);

/* How many times its size to draw t at, for a picture `scale` times the title's:
 * 0 if t is not the HUD's letters or the setting is off, else 1 to 8. */
uint32_t hud_font_scale(const Nv2aTexture *t, float scale);

/* The sheet at n times its size, 0xAARRGGBB, in a buffer reused by the next call. NULL without memory. */
const uint32_t *hud_font_draw(const Nv2aTexture *t, uint32_t n);

#endif
