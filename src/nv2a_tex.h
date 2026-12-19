/* Texture helpers shared by the renderers (nv2a_tex.c). */
#ifndef PSO_NV2A_TEX_H
#define PSO_NV2A_TEX_H

#include <stddef.h>
#include <stdint.h>
#include "nv2a_backend.h"

uint32_t nv2a_tex_texel_bytes(uint32_t fmt);
/* Swizzled and compressed textures are addressed in [0,1], linear ones in texels. */
int nv2a_tex_normalized(const Nv2aTexture *t);
uint32_t nv2a_tex_pitch(const Nv2aTexture *t);
uint32_t nv2a_tex_level_bytes(uint32_t color, uint32_t w, uint32_t h);
uint32_t nv2a_tex_bytes(const Nv2aTexture *t);
/* Mip chains on (RECOMP_GPUBE_MIPMAPS, default on). */
int nv2a_tex_mips_on(void);
uint32_t nv2a_tex_mip_dim(uint32_t d, uint32_t level);
uint32_t nv2a_tex_levels(const Nv2aTexture *t);
uint32_t nv2a_tex_bytes_all(const Nv2aTexture *t);
uint64_t nv2a_tex_hash_bytes(uint64_t h, uint32_t va, uint32_t bytes);
uint64_t nv2a_tex_hash(const Nv2aTexture *t, uint32_t face_stride);
int nv2a_tex_guest_range_ok(uint32_t va, uint32_t bytes);
int nv2a_tex_range_ok(const Nv2aTexture *t);
/* One level of one face to 0xAARRGGBB, width*height entries, in a buffer reused
   by the next call; NULL if the format is not supported. */
const uint32_t *nv2a_tex_decode(const Nv2aTexture *t);
/* RECOMP_GPUBE_TEXCHECK: how many decodes were checked and how many differed. */
void nv2a_tex_check_report(void);

#endif
