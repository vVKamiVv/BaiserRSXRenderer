/* SPDX-License-Identifier: MPL-2.0 */
/* Register addresses and values: Mesa's nv30 driver (src/gallium/drivers/nouveau/nv30: nv30-40_3d.xml.h, nv30_state.c).
 * The values are OpenGL's enums. */
#include "state.h"
#include "vertex.h"

#include <string.h>

static SDL_GPUCompareOp compare_op(uint32_t v)
{
    /* GL_NEVER 0x200 to GL_ALWAYS 0x207, in SDL's order; RPCS3 accepts them without the 0x200 too (gcm_enums.cpp). */
    return (SDL_GPUCompareOp)(SDL_GPU_COMPAREOP_NEVER + (v & 7u));
}

static SDL_GPUStencilOp stencil_op(uint32_t v)
{
    switch (v) {
    case 0x0000: return SDL_GPU_STENCILOP_ZERO;
    case 0x150A: return SDL_GPU_STENCILOP_INVERT;
    case 0x1E01: return SDL_GPU_STENCILOP_REPLACE;
    case 0x1E02: return SDL_GPU_STENCILOP_INCREMENT_AND_CLAMP;
    case 0x1E03: return SDL_GPU_STENCILOP_DECREMENT_AND_CLAMP;
    case 0x8507: return SDL_GPU_STENCILOP_INCREMENT_AND_WRAP;
    case 0x8508: return SDL_GPU_STENCILOP_DECREMENT_AND_WRAP;
    default: return SDL_GPU_STENCILOP_KEEP;
    }
}

static SDL_GPUBlendFactor blend_factor(uint32_t v)
{
    static const uint8_t from_300[9] = {
        SDL_GPU_BLENDFACTOR_SRC_COLOR,           SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR,
        SDL_GPU_BLENDFACTOR_SRC_ALPHA,           SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
        SDL_GPU_BLENDFACTOR_DST_ALPHA,           SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA,
        SDL_GPU_BLENDFACTOR_DST_COLOR,           SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_COLOR,
        SDL_GPU_BLENDFACTOR_SRC_ALPHA_SATURATE,
    };
    if (v >= 0x300 && v <= 0x308) return (SDL_GPUBlendFactor)from_300[v - 0x300];
    switch (v) {
    case 0: return SDL_GPU_BLENDFACTOR_ZERO;
    case 0x8001: return SDL_GPU_BLENDFACTOR_CONSTANT_COLOR;
    case 0x8002: return SDL_GPU_BLENDFACTOR_ONE_MINUS_CONSTANT_COLOR;
    /* SDL3 has no constant alpha as a factor of its own: blend_constant puts the alpha into the colour channels. */
    case 0x8003: return SDL_GPU_BLENDFACTOR_CONSTANT_COLOR;
    case 0x8004: return SDL_GPU_BLENDFACTOR_ONE_MINUS_CONSTANT_COLOR;
    default: return SDL_GPU_BLENDFACTOR_ONE;
    }
}

static SDL_GPUBlendOp blend_op(uint32_t v)
{
    switch (v) {
    case 0x8007: return SDL_GPU_BLENDOP_MIN;
    case 0x8008: return SDL_GPU_BLENDOP_MAX;
    case 0x800A: return SDL_GPU_BLENDOP_SUBTRACT;
    /* shortcut: the signed equations, 0xF005 to 0xF007, blend as the plain ones do, which clamp a negative source; do
     * them in the fragment shader when a game needs it */
    case 0xF005:
    case 0x800B: return SDL_GPU_BLENDOP_REVERSE_SUBTRACT;
    default: return SDL_GPU_BLENDOP_ADD;
    }
}

#define REG(m) rsx_dsp_reg(rsx, (m))

static void stencil_side(const rsx_dispatch* rsx, uint32_t base, SDL_GPUStencilOpState* s)
{
    s->compare_op = compare_op(REG(base + 0x08));
    s->fail_op = stencil_op(REG(base + 0x14));
    s->depth_fail_op = stencil_op(REG(base + 0x18));
    s->pass_op = stencil_op(REG(base + 0x1C));
}

static float reg_float(const rsx_dispatch* rsx, uint32_t method)
{
    const uint32_t bits = REG(method);
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

/* 0 to 1; a register may hold a NaN, which is 0 here */
static float reg_unit(const rsx_dispatch* rsx, uint32_t method)
{
    const float f = reg_float(rsx, method);
    return f > 0.0f ? SDL_min(f, 1.0f) : 0.0f;
}

static SDL_FColor blend_constant(const rsx_dispatch* rsx, uint32_t color_format)
{
    const uint32_t argb = REG(0x031C), src = REG(0x0314) & 0xFFFFu, dst = REG(0x0318) & 0xFFFFu;
    SDL_FColor c = {(float)(argb >> 16 & 0xFFu) / 255.0f, (float)(argb >> 8 & 0xFFu) / 255.0f,
                    (float)(argb & 0xFFu) / 255.0f, (float)(argb >> 24) / 255.0f};
    if (color_format == RSX_SURFACE_FMT_F_W16Z16Y16X16) {
        /* Four halves there, blue and alpha in a register of their own (Mesa's nv30_state_validate.c). */
        const uint32_t ba = REG(0x037C);
        c = (SDL_FColor){brr_from_half(argb & 0xFFFFu), brr_from_half(argb >> 16), brr_from_half(ba & 0xFFFFu),
                         brr_from_half(ba >> 16)};
    }
    /* shortcut: a draw that multiplies one colour by the constant's colour and the other by its alpha takes the colour
     * for both; do that blend in the fragment shader when a game needs it */
    const int colour = src == 0x8001 || src == 0x8002 || dst == 0x8001 || dst == 0x8002;
    const int alpha = src == 0x8003 || src == 0x8004 || dst == 0x8003 || dst == 0x8004;
    if (alpha && !colour) c.r = c.g = c.b = c.a;
    return c;
}

void brr_draw_state_get(brr_draw_state* s, const rsx_dispatch* rsx, int polygons)
{
    memset(s, 0, sizeof *s);

    /* A draw's pixels land where the RSX puts them, so a winding means the same on the host. */
    s->raster.front_face = REG(0x1834) == 0x900 ? SDL_GPU_FRONTFACE_CLOCKWISE : SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    if (polygons && REG(0x183C) & 1u)
        s->raster.cull_mode = REG(0x1830) == 0x404 ? SDL_GPU_CULLMODE_FRONT : SDL_GPU_CULLMODE_BACK;
    /* ZMIN_MAX_CONTROL: bit 0 clips at the near and far planes, bit 4 clamps the depth (RPCS3, rsx_decode.h). */
    s->raster.enable_depth_clip = (REG(0x1D78) & 0x11u) == 1u;
    if (polygons && REG(0x0A68) & 1u) {
        /* A unit is 2^-24 of the depth range for Z24S8: Mesa's nv30 driver writes twice OpenGL's units, which are 2^-23
         * there. For Z16 it is taken to be the format's smallest step too, 2^-16. */
        s->raster.enable_depth_bias = true;
        s->raster.depth_bias_slope_factor = reg_float(rsx, 0x0A78);
        s->raster.depth_bias_constant_factor = reg_float(rsx, 0x0A7C);
    }

    s->zs.enable_depth_test = REG(0x0A74) & 1u;
    s->zs.enable_depth_write = REG(0x0A70) & 1u;
    s->zs.compare_op = compare_op(REG(0x0A6C));
    s->zs.enable_stencil_test = REG(0x0328) & 1u;
    s->zs.compare_mask = (Uint8)REG(0x0338);
    s->zs.write_mask = (Uint8)REG(0x032C);
    stencil_side(rsx, 0x0328, &s->zs.front_stencil_state);
    stencil_side(rsx, REG(0x0348) & 1u ? 0x0348 : 0x0328, &s->zs.back_stencil_state);

    /* The first target has its own enable and mask; the others share a register each, a bit and a nibble apiece. */
    const uint32_t src = REG(0x0314), dst = REG(0x0318), eqn = REG(0x0320), mrt = REG(0x036C), mrt_mask = REG(0x0370);
    const uint32_t mask_a = REG(0x0324);
    for (uint32_t i = 0; i < 4; i++) {
        SDL_GPUColorTargetBlendState* b = &s->blend[i];
        const uint32_t m = mrt_mask >> (4 * i);
        b->enable_blend = i ? mrt >> i & 1u : REG(0x0310) & 1u;
        if (b->enable_blend) {
            b->src_color_blendfactor = blend_factor(src & 0xFFFFu);
            b->dst_color_blendfactor = blend_factor(dst & 0xFFFFu);
            b->color_blend_op = blend_op(eqn & 0xFFFFu);
            b->src_alpha_blendfactor = blend_factor(src >> 16);
            b->dst_alpha_blendfactor = blend_factor(dst >> 16);
            b->alpha_blend_op = blend_op(eqn >> 16);
        }
        b->enable_color_write_mask = true;
        const uint32_t r = i ? m >> 1 : mask_a >> 16, g = i ? m >> 2 : mask_a >> 8, bl = i ? m >> 3 : mask_a;
        const uint32_t a = i ? m : mask_a >> 24;
        b->color_write_mask = (SDL_GPUColorComponentFlags)((r & 1u) * SDL_GPU_COLORCOMPONENT_R |
                                                           (g & 1u) * SDL_GPU_COLORCOMPONENT_G |
                                                           (bl & 1u) * SDL_GPU_COLORCOMPONENT_B |
                                                           (a & 1u) * SDL_GPU_COLORCOMPONENT_A);
    }
}

void brr_draw_view_get(brr_draw_view* v, const rsx_dispatch* rsx, const rsx_dsp_surface* sf, uint32_t w, uint32_t h)
{
    memset(v, 0, sizeof *v);
    rsx_dsp_viewport vp;
    rsx_dsp_get_viewport(rsx, &vp);
    const uint32_t sh = REG(0x08C0), sv = REG(0x08C4);
    /* A draw is cut to the viewport's rectangle too, which a clear is not (RPCS3, RSXGraphEngine.cpp). */
    v->x0 = SDL_max(sf->clip_x, SDL_max(sh & 0xFFFFu, vp.x) * sf->aa_sx);
    v->y0 = SDL_max(sf->clip_y, SDL_max(sv & 0xFFFFu, vp.y) * sf->aa_sy);
    v->x1 = SDL_min(sf->clip_x + sf->clip_w, SDL_min((sh & 0xFFFFu) + (sh >> 16), vp.x + vp.w) * sf->aa_sx);
    v->y1 = SDL_min(sf->clip_y + sf->clip_h, SDL_min((sv & 0xFFFFu) + (sv >> 16), vp.y + vp.h) * sf->aa_sy);
    v->x1 = SDL_min(v->x1, w);
    v->y1 = SDL_min(v->y1, h);

    v->cull_all = (REG(0x183C) & 1u) && REG(0x1830) == 0x408;
    v->blend_constant = blend_constant(rsx, sf->color_format);
    /* shortcut: SDL3 has one stencil reference and one pair of masks for both faces, so the back faces of two-sided
     * stencil use the front's; draw front and back faces apart when a game sets them differently */
    v->stencil_ref = (uint8_t)REG(0x0334);

    /* Window x = clip x / w * scale + translate, from the surface's top left corner with y down; the host's viewport is
     * the whole target, with y up. */
    const float sx = 2.0f * (float)sf->aa_sx / (float)w, sy = 2.0f * (float)sf->aa_sy / (float)h;
    v->vs.pos_scale[0] = vp.scale[0] * sx;
    v->vs.pos_scale[1] = -vp.scale[1] * sy;
    v->vs.pos_offset[0] = vp.translate[0] * sx - 1.0f;
    v->vs.pos_offset[1] = 1.0f - vp.translate[1] * sy;
    /* The host maps its depth, 0 to 1, to min_depth to max_depth, and clips there. */
    const float clip_min = reg_unit(rsx, 0x0394), clip_max = reg_unit(rsx, 0x0398);
    v->min_depth = SDL_min(clip_min, clip_max); /* either may be the lower one (RPCS3, RSXVertexPrologue.glsl) */
    v->max_depth = SDL_max(clip_min, clip_max);
    const float range = v->max_depth - v->min_depth;
    if (range > 0.0f) {
        v->vs.pos_scale[2] = vp.scale[2] / range;
        v->vs.pos_offset[2] = (vp.translate[2] - v->min_depth) / range;
    } /* else every depth is min_depth */
    v->vs.branch_bits = REG(0x1FF8);

    /* SHADER_WINDOW: height in bits 0-11, origin in 12-15 (0 top), pixel centre in 16-19 (1 integer). */
    const uint32_t win = REG(0x1D88);
    const int bottom = (win >> 12 & 0xFu) == 1u;
    const float centre = (win >> 16 & 0xFu) == 1u ? -0.5f : 0.0f;
    v->fs.wpos[0] = 1.0f / (float)sf->aa_sx;
    v->fs.wpos[1] = (bottom ? -1.0f : 1.0f) / (float)sf->aa_sy;
    v->fs.wpos[2] = centre;
    v->fs.wpos[3] = (bottom ? (float)(win & 0xFFFu) : 0.0f) + centre;
    v->fs.fog[0] = reg_float(rsx, 0x08D0);
    v->fs.fog[1] = reg_float(rsx, 0x08D4);
}
