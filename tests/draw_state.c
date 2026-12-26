/* SPDX-License-Identifier: MPL-2.0 */
/*
 * brr_draw_state_test: the parts of a draw that need no GPU, against values worked out by hand: vertex formats,
 * primitives as lists, and the fixed-function registers as SDL3's state.
 */
#include "state.h"
#include "vertex.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int g_failures;
#define CHECK(cond)                                                  \
    do {                                                             \
        if (!(cond)) {                                               \
            g_failures++;                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                            \
    } while (0)

/* ---- vertices ------------------------------------------------------------------------------------------------- */

static void decode(uint32_t type, uint32_t size, const uint8_t* bytes, float x, float y, float z, float w)
{
    float f[4];
    brr_vertex_decode(type, size, bytes, f);
    if (f[0] != x || f[1] != y || f[2] != z || f[3] != w) {
        g_failures++;
        fprintf(stderr, "FAIL type %u size %u: (%g, %g, %g, %g), expected (%g, %g, %g, %g)\n", type, size, f[0], f[1],
                f[2], f[3], x, y, z, w);
    }
}

static void test_formats(void)
{
    static const uint8_t shorts[8] = {0x7F, 0xFF, 0x80, 0x00, 0x00, 0x00, 0xFF, 0xFF};
    static const uint8_t halves[8] = {0x3C, 0, 0xC0, 0, 0, 1, 0x7C, 0};
    static const uint8_t floats[12] = {0x3F, 0x80, 0, 0, 0xC0, 0x20, 0, 0, 0x42, 0x28, 0, 0};
    static const uint8_t bytes[4] = {255, 0, 51, 1};
    static const uint8_t packed[4] = {0x80, 0x1F, 0xFB, 0xFF}; /* x = y = 0x3FF, z = -512 */
    decode(1, 4, shorts, 1, -1, 1 / 65535.0f, -1 / 65535.0f);
    decode(2, 3, floats, 1, -2.5f, 42, 1);
    decode(3, 4, halves, 1, -2, ldexpf(1, -24), INFINITY);
    decode(4, 4, bytes, 1, 0, 0.2f, 1 / 255.0f);
    decode(5, 2, shorts, 32767, -32768, 0, 1);
    decode(6, 1, packed, 1023 * 32 / 32767.0f, 1023 * 32 / 32767.0f, -32768 / 32767.0f, 1);
    decode(7, 4, bytes, 255, 0, 51, 1);
    decode(0, 4, NULL, 0, 0, 0, 1);
    decode(2, 0, NULL, 0, 0, 0, 1);
    /* Three components of less than 32 bits take the room of four. */
    CHECK(brr_vertex_bytes(1, 3) == 8);
    CHECK(brr_vertex_bytes(2, 3) == 12);
    CHECK(brr_vertex_bytes(4, 3) == 4);
    CHECK(brr_vertex_bytes(6, 1) == 4);
    CHECK(brr_vertex_bytes(8, 4) == 0);
}

static void list(uint32_t prim, size_t n, const char* want)
{
    uint32_t v[64];
    char text[256] = "";
    int at = 0;
    const size_t count = brr_prim_list(prim, 10, n, v);
    for (size_t i = 0; i < count; i++) at += snprintf(text + at, sizeof text - (size_t)at, "%u ", v[i] - 10);
    if (strcmp(text, want)) {
        g_failures++;
        fprintf(stderr, "FAIL primitive %u of %zu vertices: %s, expected %s\n", prim, n, text, want);
    }
}

static void test_primitives(void)
{
    list(1, 3, "0 1 2 ");                      /* points */
    list(2, 5, "0 1 2 3 ");                    /* lines */
    list(3, 3, "0 1 1 2 2 0 ");                /* line loop */
    list(3, 2, "0 1 ");
    list(4, 3, "0 1 1 2 ");                    /* line strip */
    list(5, 7, "0 1 2 3 4 5 ");                /* triangles */
    list(6, 5, "0 1 2 2 1 3 2 3 4 ");          /* triangle strip */
    list(7, 4, "0 1 2 0 2 3 ");                /* triangle fan */
    list(8, 9, "0 1 2 0 2 3 4 5 6 4 6 7 ");    /* quads */
    list(9, 6, "0 1 3 0 3 2 2 3 5 2 5 4 ");    /* quad strip */
    list(9, 5, "0 1 3 0 3 2 ");
    list(10, 4, "0 1 2 0 2 3 ");               /* polygon */
    list(11, 5, "");
    uint32_t v[64];
    for (uint32_t prim = 0; prim < 12; prim++)
        for (size_t n = 0; n < 20; n++) CHECK(brr_prim_list(prim, 0, n, v) <= brr_prim_max(prim, n));
}

/* ---- registers ------------------------------------------------------------------------------------------------ */

static rsx_dispatch g_rsx;
static void set(uint32_t m, uint32_t v) { g_rsx.regs[m >> 2] = v; }
static void setf(uint32_t m, float v)
{
    uint32_t u;
    memcpy(&u, &v, 4);
    set(m, u);
}

static brr_draw_view view(uint32_t w, uint32_t h)
{
    brr_draw_view v;
    rsx_dsp_surface s;
    rsx_dsp_get_surface(&g_rsx, &s);
    brr_draw_view_get(&v, &g_rsx, &s, w, h);
    return v;
}
static brr_draw_state state(int polygons)
{
    brr_draw_state s;
    brr_draw_state_get(&s, &g_rsx, polygons);
    return s;
}

/* Where the host puts clip space (x, y, z, w) on a target of tw x th, by its own viewport transform, against the
 * window position (wx, wy) and depth `d` of the RSX's. */
static int lands(uint32_t tw, uint32_t th, float x, float y, float z, float w, float wx, float wy, float d)
{
    const brr_draw_view v = view(tw, th);
    const float c[3] = {x, y, z};
    float p[3];
    for (int i = 0; i < 3; i++) p[i] = (c[i] * v.vs.pos_scale[i] + w * v.vs.pos_offset[i]) / w;
    const float gx = (p[0] + 1) / 2 * (float)tw, gy = (1 - p[1]) / 2 * (float)th;
    const float gd = v.min_depth + p[2] * (v.max_depth - v.min_depth);
    return fabsf(gx - wx) < 1e-3f && fabsf(gy - wy) < 1e-3f && fabsf(gd - d) < 1e-6f;
}

/* A 1280x720 surface with a viewport of 640x360 at (100, 50), y up and depth 0 to 1. */
static void test_view(void)
{
    static const float translate[3] = {420, 230, 0.5f}, scale[3] = {320, -180, 0.5f};
    memset(&g_rsx, 0, sizeof g_rsx);
    set(0x0200, 1280u << 16);
    set(0x0204, 720u << 16);
    set(0x0208, 0x128);
    set(0x0A00, 640u << 16 | 100);
    set(0x0A04, 360u << 16 | 50);
    for (uint32_t i = 0; i < 3; i++) {
        setf(0x0A20 + 4 * i, translate[i]);
        setf(0x0A30 + 4 * i, scale[i]);
    }
    set(0x08C0, 4096u << 16);
    set(0x08C4, 300u << 16 | 60);
    setf(0x0398, 1);
    brr_draw_view v = view(1280, 720);
    CHECK(v.x0 == 100 && v.x1 == 740 && v.y0 == 60 && v.y1 == 360);
    CHECK(lands(1280, 720, -2, 2, -2, 2, 100, 50, 0));
    CHECK(lands(1280, 720, 3, -3, 3, 3, 740, 410, 1));
    CHECK(lands(1280, 720, 0, 0.25f, 0, 1, 420, 185, 0.5f));

    /* CLIP_MIN and CLIP_MAX move the planes, not the depths; and the target may be larger than the surface. */
    setf(0x0394, 0.25f);
    setf(0x0398, 0.75f);
    CHECK(lands(2048, 1024, 0, 0.25f, 0, 1, 420, 185, 0.5f));
    v = view(2048, 1024);
    CHECK(v.min_depth == 0.25f && v.max_depth == 0.75f);

    /* 2x2 samples: everything twice as far out, and the window position back in pixels. */
    set(0x0208, 0x4128);
    v = view(2560, 1440);
    CHECK(v.x0 == 200 && v.x1 == 1480 && v.y0 == 120 && v.y1 == 720);
    CHECK(lands(2560, 1440, 0, 0.25f, 0, 1, 840, 370, 0.5f));
    CHECK(v.fs.wpos[0] == 0.5f && v.fs.wpos[1] == 0.5f && v.fs.wpos[2] == 0 && v.fs.wpos[3] == 0);
    set(0x1D88, 1u << 16 | 1u << 12 | 720); /* SHADER_WINDOW: integer centres, y from the bottom of 720 rows */
    v = view(2560, 1440);
    CHECK(v.fs.wpos[1] == -0.5f && v.fs.wpos[2] == -0.5f && v.fs.wpos[3] == 719.5f);

    set(0x1FF8, 0x5A);      /* TRANSFORM_BRANCH_BITS */
    setf(0x08D0, 1.25f);    /* FOG_PARAMS */
    setf(0x08D4, 0.5f);
    set(0x08C4, 4096u << 16); /* now the viewport's top is the lower one */
    v = view(2560, 1440);
    CHECK(v.vs.branch_bits == 0x5A && v.fs.fog[0] == 1.25f && v.fs.fog[1] == 0.5f);
    CHECK(v.y0 == 100 && v.y1 == 820);
    v = view(640, 360); /* never past the target */
    CHECK(v.x1 == 640 && v.y1 == 360);
    set(0x0394, 0x7FC00000u); /* a NaN in CLIP_MIN */
    CHECK(view(9, 9).min_depth == 0 && view(9, 9).max_depth == 0.75f);
    setf(0x0394, 0.75f); /* the higher one first */
    setf(0x0398, 0.25f);
    CHECK(view(9, 9).min_depth == 0.25f && view(9, 9).max_depth == 0.75f);
    set(0x08C0, 10u << 16); /* the scissor ends before the viewport's rectangle begins */
    v = view(2560, 1440);
    CHECK(v.x1 <= v.x0);
}

static void test_raster(void)
{
    memset(&g_rsx, 0, sizeof g_rsx);
    set(0x1834, 0x901);
    set(0x1830, 0x405);
    CHECK(state(1).raster.cull_mode == SDL_GPU_CULLMODE_NONE);
    CHECK(state(1).raster.front_face == SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE);
    set(0x183C, 1);
    set(0x1834, 0x900);
    CHECK(state(1).raster.cull_mode == SDL_GPU_CULLMODE_BACK);
    CHECK(state(1).raster.front_face == SDL_GPU_FRONTFACE_CLOCKWISE);
    set(0x1830, 0x404);
    CHECK(state(1).raster.cull_mode == SDL_GPU_CULLMODE_FRONT);
    CHECK(state(0).raster.cull_mode == SDL_GPU_CULLMODE_NONE);
    CHECK(!view(9, 9).cull_all);
    set(0x1830, 0x408);
    CHECK(view(9, 9).cull_all);

    set(0x0A68, 1); /* POLYGON_OFFSET_FILL_ENABLE */
    setf(0x0A78, 1.5f);
    setf(0x0A7C, -4);
    CHECK(state(1).raster.enable_depth_bias && !state(0).raster.enable_depth_bias);
    CHECK(state(1).raster.depth_bias_slope_factor == 1.5f && state(1).raster.depth_bias_constant_factor == -4);
    set(0x1D78, 1); /* ZMIN_MAX_CONTROL */
    CHECK(state(1).raster.enable_depth_clip);
    set(0x1D78, 0x11);
    CHECK(!state(1).raster.enable_depth_clip);
    set(0x1D78, 0);
    CHECK(!state(1).raster.enable_depth_clip);
}

static void test_depth_stencil(void)
{
    memset(&g_rsx, 0, sizeof g_rsx);
    set(0x0A74, 1);
    set(0x0A70, 1);
    set(0x0A6C, 0x203);
    set(0x0328, 1);
    set(0x032C, 0xF0);
    set(0x0330, 0x205);
    set(0x0334, 0x5A);
    set(0x0338, 0x0F);
    set(0x033C, 0x1E00);
    set(0x0340, 0x8507);
    set(0x0344, 0x1E01);
    SDL_GPUDepthStencilState zs = state(1).zs;
    CHECK(zs.enable_depth_test && zs.enable_depth_write && zs.compare_op == SDL_GPU_COMPAREOP_LESS_OR_EQUAL);
    CHECK(zs.enable_stencil_test && zs.write_mask == 0xF0 && zs.compare_mask == 0x0F);
    CHECK(view(9, 9).stencil_ref == 0x5A);
    CHECK(zs.front_stencil_state.compare_op == SDL_GPU_COMPAREOP_NOT_EQUAL);
    CHECK(zs.front_stencil_state.fail_op == SDL_GPU_STENCILOP_KEEP);
    CHECK(zs.front_stencil_state.depth_fail_op == SDL_GPU_STENCILOP_INCREMENT_AND_WRAP);
    CHECK(zs.front_stencil_state.pass_op == SDL_GPU_STENCILOP_REPLACE);
    CHECK(!memcmp(&zs.front_stencil_state, &zs.back_stencil_state, sizeof zs.back_stencil_state));
    set(0x0348, 1); /* TWO_SIDED_STENCIL_TEST_ENABLE */
    set(0x0350, 0x207);
    set(0x035C, 0);
    set(0x0360, 0x150A);
    set(0x0364, 0x1E03);
    zs = state(1).zs;
    CHECK(zs.front_stencil_state.compare_op == SDL_GPU_COMPAREOP_NOT_EQUAL);
    CHECK(zs.back_stencil_state.compare_op == SDL_GPU_COMPAREOP_ALWAYS);
    CHECK(zs.back_stencil_state.fail_op == SDL_GPU_STENCILOP_ZERO);
    CHECK(zs.back_stencil_state.depth_fail_op == SDL_GPU_STENCILOP_INVERT);
    CHECK(zs.back_stencil_state.pass_op == SDL_GPU_STENCILOP_DECREMENT_AND_CLAMP);
}

/* Colours: source alpha and one minus source alpha, subtracted; alphas: one and zero, added. */
static void test_blend(void)
{
    memset(&g_rsx, 0, sizeof g_rsx);
    set(0x0310, 1);
    set(0x0314, 1u << 16 | 0x302);
    set(0x0318, 0x303);
    set(0x0320, 0x8006u << 16 | 0x800A);
    set(0x036C, 2);          /* blending on surface B, not on C and D */
    set(0x0324, 0x01000100); /* alpha and green of A */
    set(0x0370, 0x0420);     /* red of B, green of C, nothing of D */
    set(0x031C, 0x80FF0033);
    const brr_draw_state s = state(1);
    CHECK(s.blend[0].enable_blend && s.blend[1].enable_blend && !s.blend[2].enable_blend && !s.blend[3].enable_blend);
    CHECK(s.blend[0].src_color_blendfactor == SDL_GPU_BLENDFACTOR_SRC_ALPHA);
    CHECK(s.blend[0].dst_color_blendfactor == SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA);
    CHECK(s.blend[0].src_alpha_blendfactor == SDL_GPU_BLENDFACTOR_ONE);
    CHECK(s.blend[0].dst_alpha_blendfactor == SDL_GPU_BLENDFACTOR_ZERO);
    CHECK(s.blend[0].color_blend_op == SDL_GPU_BLENDOP_SUBTRACT);
    CHECK(s.blend[0].alpha_blend_op == SDL_GPU_BLENDOP_ADD);
    CHECK(s.blend[0].color_write_mask == (SDL_GPU_COLORCOMPONENT_A | SDL_GPU_COLORCOMPONENT_G));
    CHECK(s.blend[1].color_write_mask == SDL_GPU_COLORCOMPONENT_R);
    CHECK(s.blend[2].color_write_mask == SDL_GPU_COLORCOMPONENT_G);
    CHECK(s.blend[3].color_write_mask == 0);
    SDL_FColor k = view(9, 9).blend_constant;
    CHECK(k.r == 1 && k.g == 0 && k.b == 0.2f && k.a == 128 / 255.0f);
    set(0x0314, 0x8003); /* constant alpha */
    k = view(9, 9).blend_constant;
    CHECK(k.r == 128 / 255.0f && k.b == 128 / 255.0f);
    set(0x0318, 0x8002); /* with one minus constant colour: the colour wins */
    CHECK(view(9, 9).blend_constant.r == 1);
    set(0x0318, 0);
    set(0x0314, 0x8001);
    set(0x0208, 11); /* F_W16Z16Y16X16 */
    set(0x031C, 0x38003C00);
    set(0x037C, 0x34004000);
    k = view(9, 9).blend_constant;
    CHECK(k.r == 1 && k.g == 0.5f && k.b == 2 && k.a == 0.25f);
}

/* Every value a blend factor, a blend equation, a comparison and a stencil operation can take. */
static void test_enums(void)
{
    static const struct { uint32_t rsx; SDL_GPUBlendFactor sdl; } factors[] = {
        {0, SDL_GPU_BLENDFACTOR_ZERO},
        {1, SDL_GPU_BLENDFACTOR_ONE},
        {0x300, SDL_GPU_BLENDFACTOR_SRC_COLOR},
        {0x301, SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR},
        {0x302, SDL_GPU_BLENDFACTOR_SRC_ALPHA},
        {0x303, SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA},
        {0x304, SDL_GPU_BLENDFACTOR_DST_ALPHA},
        {0x305, SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA},
        {0x306, SDL_GPU_BLENDFACTOR_DST_COLOR},
        {0x307, SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_COLOR},
        {0x308, SDL_GPU_BLENDFACTOR_SRC_ALPHA_SATURATE},
        {0x8001, SDL_GPU_BLENDFACTOR_CONSTANT_COLOR},
        {0x8002, SDL_GPU_BLENDFACTOR_ONE_MINUS_CONSTANT_COLOR},
        {0x8003, SDL_GPU_BLENDFACTOR_CONSTANT_COLOR},
        {0x8004, SDL_GPU_BLENDFACTOR_ONE_MINUS_CONSTANT_COLOR},
    };
    static const struct { uint32_t rsx; SDL_GPUBlendOp sdl; } equations[] = {
        {0x8006, SDL_GPU_BLENDOP_ADD},      {0x8007, SDL_GPU_BLENDOP_MIN},
        {0x8008, SDL_GPU_BLENDOP_MAX},      {0x800A, SDL_GPU_BLENDOP_SUBTRACT},
        {0xF006, SDL_GPU_BLENDOP_ADD},      {0x800B, SDL_GPU_BLENDOP_REVERSE_SUBTRACT},
        {0xF007, SDL_GPU_BLENDOP_ADD},      {0xF005, SDL_GPU_BLENDOP_REVERSE_SUBTRACT},
    };
    static const struct { uint32_t rsx; SDL_GPUStencilOp sdl; } stencil[] = {
        {0, SDL_GPU_STENCILOP_ZERO},
        {0x1E00, SDL_GPU_STENCILOP_KEEP},
        {0x1E01, SDL_GPU_STENCILOP_REPLACE},
        {0x1E02, SDL_GPU_STENCILOP_INCREMENT_AND_CLAMP},
        {0x1E03, SDL_GPU_STENCILOP_DECREMENT_AND_CLAMP},
        {0x150A, SDL_GPU_STENCILOP_INVERT},
        {0x8507, SDL_GPU_STENCILOP_INCREMENT_AND_WRAP},
        {0x8508, SDL_GPU_STENCILOP_DECREMENT_AND_WRAP},
    };
    static const SDL_GPUCompareOp compares[8] = {
        SDL_GPU_COMPAREOP_NEVER,   SDL_GPU_COMPAREOP_LESS,      SDL_GPU_COMPAREOP_EQUAL,
        SDL_GPU_COMPAREOP_LESS_OR_EQUAL, SDL_GPU_COMPAREOP_GREATER, SDL_GPU_COMPAREOP_NOT_EQUAL,
        SDL_GPU_COMPAREOP_GREATER_OR_EQUAL, SDL_GPU_COMPAREOP_ALWAYS,
    };
    memset(&g_rsx, 0, sizeof g_rsx);
    set(0x0310, 1);
    for (size_t i = 0; i < sizeof factors / sizeof *factors; i++) {
        set(0x0314, factors[i].rsx << 16);
        set(0x0318, factors[i].rsx);
        const brr_draw_state s = state(1);
        const SDL_GPUColorTargetBlendState b = s.blend[0];
        CHECK(b.src_alpha_blendfactor == factors[i].sdl && b.dst_color_blendfactor == factors[i].sdl);
        CHECK(b.src_color_blendfactor == SDL_GPU_BLENDFACTOR_ZERO);
    }
    for (size_t i = 0; i < sizeof equations / sizeof *equations; i++) {
        set(0x0320, equations[i].rsx);
        const brr_draw_state s = state(1);
        CHECK(s.blend[0].color_blend_op == equations[i].sdl);
    }
    set(0x0328, 1);
    for (size_t i = 0; i < sizeof stencil / sizeof *stencil; i++) {
        set(0x033C, stencil[i].rsx);
        CHECK(state(1).zs.front_stencil_state.fail_op == stencil[i].sdl);
    }
    set(0x0A74, 1);
    for (uint32_t i = 0; i < 8; i++) {
        set(0x0A6C, 0x200 + i);
        CHECK(state(1).zs.compare_op == compares[i]);
    }
}

int main(void)
{
    test_formats();
    test_primitives();
    test_view();
    test_raster();
    test_depth_stencil();
    test_blend();
    test_enums();
    if (g_failures) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("all draw state checks passed\n");
    return 0;
}
