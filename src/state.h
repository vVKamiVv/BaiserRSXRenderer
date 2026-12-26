/* SPDX-License-Identifier: MPL-2.0 */
/* The fixed-function draw state in the RSX's registers as SDL3's: what a pipeline is made from, and what is set for
 * each draw. Reads registers only. */
#ifndef BRR_STATE_H
#define BRR_STATE_H

#include "hlsl.h"
#include "rsx_dispatch.h"

#include <SDL3/SDL.h>

/* Zeroed before it is filled, so two can be compared byte by byte. */
typedef struct brr_draw_state {
    SDL_GPURasterizerState raster;
    SDL_GPUDepthStencilState zs;
    SDL_GPUColorTargetBlendState blend[4]; /* by the order of a draw's targets: surface B alone uses the first */
} brr_draw_state;

typedef struct brr_draw_view {
    uint32_t x0, y0, x1, y1; /* the pixels a draw may touch, in samples; empty when x1 <= x0 or y1 <= y0 */
    float min_depth, max_depth;
    SDL_FColor blend_constant;
    uint8_t stencil_ref;
    int cull_all; /* both faces are culled: polygons draw nothing */
    brr_vs_state vs;
    brr_fs_state fs;
} brr_draw_view;

/* `polygons` is 0 for points and lines, which are neither culled nor offset. */
void brr_draw_state_get(brr_draw_state* s, const rsx_dispatch* rsx, int polygons);
/* For a draw into targets of w x h samples on surface `sf`. */
void brr_draw_view_get(brr_draw_view* v, const rsx_dispatch* rsx, const rsx_dsp_surface* sf, uint32_t w, uint32_t h);

#endif /* BRR_STATE_H */
