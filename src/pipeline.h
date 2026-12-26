/* SPDX-License-Identifier: MPL-2.0 */
/* The shaders and pipelines draws use, each made at its first use and kept. Knows SDL's GPU API and DXC, not the
 * renderer. For one thread. */
#ifndef BRR_PIPELINE_H
#define BRR_PIPELINE_H

#include "hlsl.h"
#include "state.h"

#include <SDL3/SDL.h>

typedef struct brr_pipelines brr_pipelines;

typedef struct brr_shader {
    SDL_GPUShader* gpu; /* NULL when the program can't be drawn with; the reason has been printed */
    uint16_t inputs;    /* brr_prog.inputs */
    uint32_t nsampler, nuniform;
    uint8_t unit[16]; /* texture unit of sampler slot i */
} brr_shader;

/* Zero it before filling it: it is compared byte by byte. */
typedef struct brr_pipeline_key {
    const brr_shader *vs, *fs;
    brr_draw_state state;
    SDL_GPUTextureFormat color[4], zeta; /* zeta 0 (INVALID): no depth target */
    uint32_t ncolor;
    uint32_t corners; /* 1 points, 2 lines, 3 triangles, as lists */
} brr_pipeline_key;

brr_pipelines* brr_pipelines_open(SDL_GPUDevice* dev);
void brr_pipelines_close(brr_pipelines* c);

/* Called before a draw's first lookup: when too much is kept, drops it, with all that earlier lookups returned.
 * shortcut: everything goes at once; drop only what was not used lately when a game reaches the limits. */
void brr_pipelines_trim(brr_pipelines* c);

/* The shader for a program, compiled at its first use: the caller waits for that. Fields of `key` the program does not
 * depend on make no second shader. NULL when memory runs out. */
const brr_shader* brr_shader_get(brr_pipelines* c, const brr_prog* p, const brr_hlsl_key* key);

/* The vertex buffer, slot 0, holds a float4 for each bit of vs->inputs, lowest first. NULL when it can't be made; the
 * reason has been printed. */
SDL_GPUGraphicsPipeline* brr_pipeline_get(brr_pipelines* c, const brr_pipeline_key* key);

#endif /* BRR_PIPELINE_H */
