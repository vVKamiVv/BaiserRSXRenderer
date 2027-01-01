/* SPDX-License-Identifier: MPL-2.0 */
/* The HLSL emitter: a decoded program (program.h) and the draw state that changes its shader, to HLSL 2021 text that
 * dxc.h compiles to DXIL and SPIR-V. SDL3's register spaces and the Vulkan bindings are in the text, so the counts in
 * brr_hlsl fill SDL_GPUShaderCreateInfo and nothing reads the compiled shader back.
 * Pure C11: no SDL, no guest memory, no mutable static state, so any thread may call it. */
#ifndef BRR_HLSL_H
#define BRR_HLSL_H

#include "program.h"

/* Unsettled facts about values, which decoding a program does not depend on; facts about encodings are in brr_policy.
 * Defaults and evidence are in brr_hlsl_policy_default (src/hlsl.c). */
typedef struct brr_hlsl_policy {
    uint8_t fp_alias;      /* 1: H(2k) and H(2k+1) are the halves of R(k); 0: separate registers */
    uint8_t fp16_trunc;    /* 1: fp16 drops the extra mantissa bits, 65536 and up is Inf; 0: only clamps to +-65504 */
    uint8_t fp_fx_steps;   /* 1: fx12 and fx9 round to 1/1024 and 1/256; 0: only clamp */
    uint8_t fp_sat_first;  /* 1: a source's saturate modifier applies before its abs; 0: after it */
    uint8_t fp_cc_clamped; /* 1: CC takes the result after scale, saturate and precision; 0: before them */
    uint8_t fp_loop_init;  /* 1: aL = init + iteration * increment; 0: aL = iteration */
    uint8_t fp_nrm_z;      /* 1: NRM's w is its z; 0: 1.0 */
    uint8_t vp_mul_zero;   /* 1: vertex 0 * x = 0, Inf and NaN included; 0: IEEE */
    uint8_t vp_arl_trunc;  /* 1: ARL truncates; 0: floors */
} brr_hlsl_policy;
extern const brr_hlsl_policy brr_hlsl_policy_default;

enum { BRR_DIM_2D, BRR_DIM_1D, BRR_DIM_3D, BRR_DIM_CUBE };
/* FOG_MODE (0x08CC) values (envytools rnndb, RPCS3 gcm_enums.h) */
enum { BRR_FOG_LINEAR = 0x2601, BRR_FOG_EXP = 0x0800, BRR_FOG_EXP2 = 0x0801, BRR_FOG_EXP_ABS = 0x0802,
       BRR_FOG_EXP2_ABS = 0x0803, BRR_FOG_LINEAR_ABS = 0x0804 };
#define BRR_FS_CONTROL_MASK 0x4Eu /* the SHADER_CONTROL bits below: 0x40 fp32 colour outputs, 0x0E depth output */

/* The draw state a shader's text depends on. A vertex program uses tex_dim only. */
typedef struct brr_hlsl_key {
    uint8_t control;      /* SHADER_CONTROL & BRR_FS_CONTROL_MASK */
    uint8_t ncolor;       /* colour targets, 0-4 */
    uint8_t two_side;     /* back faces read BFC0/BFC1 as COL0/COL1 */
    uint8_t tex_dim[16];  /* BRR_DIM_* by unit */
    uint16_t shadow;      /* bit per unit: a depth texture that compares; its sampler's compare_op runs as
                             "reference OP stored", the reverse of the RSX's zfunc. Ignored on 3D units */
    uint16_t texcoord_2d; /* bit n: TEX_COORD_CONTROL[n] bit 0, f[TEXn].zw reads (0, clip w) */
    uint16_t fog_mode;    /* BRR_FOG_*; others count as linear */
} brr_hlsl_key;

/* Uniform buffer 0 of each stage. The buffers after it hold the constants, 256 float4 each: c[0..511] for a vertex
 * program that reads any, the inline constants in order for a fragment program. brr_hlsl.nuniform counts them all. */
#define BRR_HLSL_CBUF      256u /* 4 KiB: all of a uniform buffer that SDL's Vulkan backend lets a shader read */
#define BRR_HLSL_VS_CONSTS 512u
#define BRR_HLSL_FS_CONSTS 768u /* SDL has four uniform buffers a stage */
typedef struct brr_vs_state {
    float pos_scale[4], pos_offset[4]; /* clip xyz = o[HPOS].xyz * scale + o[HPOS].w * offset */
    uint32_t branch_bits, pad[3];      /* TRANSFORM_BRANCH_BITS */
} brr_vs_state;
typedef struct brr_fs_state {
    float wpos[4]; /* f[WPOS].xy = host pixel xy * wpos.xy + wpos.zw */
    float fog[4];  /* FOG_PARAMS 0 and 1, then unused */
} brr_fs_state;

typedef struct brr_hlsl {
    char* text; /* NUL-terminated, entry point "main" */
    size_t len;
    uint32_t nsampler, nuniform;
    uint8_t unit[16]; /* texture unit of sampler slot i */
} brr_hlsl;
enum {
    BRR_HLSL_OK = 0,
    BRR_HLSL_REFUSED = -1,  /* flagged INDIRECT, UNKNOWN, INVALID or UNSTRUCTURED */
    BRR_HLSL_TOO_LONG = -2, /* over BRR_HLSL_MAX_INS instructions or BRR_HLSL_FS_CONSTS inline constants */
    BRR_HLSL_NO_MEMORY = -3,
};
/* The most a vertex program decodes to: a vector op, a scalar op and END in every slot. shortcut: this caps the text,
 * not the time DXC takes (dxc.h); raise it for fragment programs when a game has a longer one. */
#define BRR_HLSL_MAX_INS (3 * BRR_VP_SLOTS)
/* Instructions one vertex or pixel runs before its jumps and loops stop, so that every program ends: the limit of
 * NV_vertex_program2 and NV_fragment_program2. A large draw at the limit can still take seconds. */
#define BRR_HLSL_MAX_STEPS 65536u

/* The disk cache must check the same bindings and refusals without generating shader text. */
int brr_hlsl_layout(brr_hlsl* out, const brr_prog* p);

/* Vertex inputs v[n] arrive as attribute location n. Both stages declare the same 15 varyings, so any vertex shader
 * goes with any fragment shader. On error *out is zeroed. */
int brr_hlsl_emit(brr_hlsl* out, const brr_prog* p, const brr_hlsl_key* key, const brr_hlsl_policy* policy);
void brr_hlsl_free(brr_hlsl* h);

#endif /* BRR_HLSL_H */
