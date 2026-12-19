/* HLSL generators shared by the renderers (nv2a_hlsl.c). */
#ifndef PSO_NV2A_HLSL_H
#define PSO_NV2A_HLSL_H

#include <stddef.h>
#include <stdint.h>
#include "nv2a_backend.h"
#include "nv2a_vsh_interp.h"

/* In a PshKey's wbuf_mode: read the clip distances (TEXCOORD8) and discard. */
#define PSH_CLIP 4u

/* A specialized register-combiner pixel shader's inputs. */
typedef struct {
    uint32_t n_stages, flags;
    uint32_t cw[8][4];
    uint32_t final0, final1, stage_program;
    uint32_t stage_valid, cube_mask, clip_plane_mode, alpha_kill;
    uint32_t alpha_func, wbuf_mode;
} PshKey;

/* cbuffer C (b0) of every shader: viewport, texture/alpha-test and W-buffer terms. */
typedef struct { float vp[4]; float tx[4]; float wd[4]; } Consts;

/* cbuffer F (b1) of the full-pipeline pixel shaders: combiner stages, final
 * combiner, fog colour, texture stages. */
typedef struct {
    uint32_t cw[8][4];
    float    fac0[8][4], fac1[8][4];
    uint32_t fin[4];
    float    fc0[4], fc1[4];
    float    fogc[4];
    uint32_t stg[4];
    float    tsc[4][4];
} FullConsts;

/* cbuffer P (b2) of the vertex-program shaders (nv2a_hlsl_prog). */
typedef struct {
    float c[NV2A_VSH_CONSTANTS][4];
    float pa[4];                /* aa_sx, aa_sy, near z, clip at near z */
    float pf[4];                /* fog enable, mode, param 0, param 1 */
    float cf[4];                /* oFog before the program writes it (carry_fog) */
} ProgConsts;

/* cbuffer FFP (b2) of the fixed-function vertex shader (nv2a_hlsl_ffp). */
typedef struct {
    float    composite[4][4];
    float    mv[4][4];
    float    inv_mv[4][4];
    float    tex_mat[16][4];
    float    tg_plane[12][4];
    float    vp_off[4];
    float    pa[4];
    float    pf[4];
    float    fog_plane[4];
    float    scene_amb[4];
    float    mat_emiss[4];
    uint32_t flags[4];
    uint32_t tg_mode[4][4];
    float    light_amb[8][4];
    float    light_dif[8][4];
    float    light_pos[8][4];
    float    light_att[8][4];
} FfpConsts;

/* The fixed shaders: vs, ps_tex, ps_col and their W-buffer variants. */
extern const char nv2a_hlsl_fixed[];
/* The full-pipeline uber-shader (vs, ps, ps_w, ps_wv), with or without perspective-correct colours. */
const char *nv2a_hlsl_full(void);
/* Colours and fog interpolated with the perspective (RECOMP_GPUBE_PERSP_COLOR, default on). */
int nv2a_hlsl_persp_color(void);
/* Each writes a shader's source into buf and returns its length, 0 if it did not fit. */
size_t nv2a_hlsl_prog(const Nv2aProgramBatch *pb, char *buf, size_t cap);
size_t nv2a_hlsl_psh(const PshKey *k, char *buf, size_t cap);
size_t nv2a_hlsl_ffp(char *buf, size_t cap);

#endif
