/* SPDX-License-Identifier: MPL-2.0 */
/*
 * brr_draw_test: draws through the renderer's hooks, with guest memory in this process and no game.
 *
 * Every picture is worked out here from the draw's own numbers, in pixels: the viewport maps clip space to window space
 * one to one unless a test says otherwise. The programs only copy, add or fetch a texture, so what is tested is the way
 * there: vertex sources and primitives, constants, and the fixed-function state.
 */
#include "brr/brr.h"
#include "brr/capture.h"
#include "rsx_tiling.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MEM_SIZE 0x200000u
#define LOCAL RSX_RAW_LOCATION_LOCAL
#define MAIN  RSX_RAW_LOCATION_MAIN

/* Places in local memory. */
#define FP_AT    0x01000u
#define VERTS_AT 0x02000u
#define INDEX_AT 0x08000u
#define ZETA_AT  0x10000u
#define COLOR_AT 0x20000u /* surface i at COLOR_AT + i * 0x10000 */
#define LONG_AT  0x90000u /* a long fragment program */
enum { W = 32, H = 32 };

enum { POINTS = 1, LINES, LINE_LOOP, LINE_STRIP, TRIANGLES, TRIANGLE_STRIP, TRIANGLE_FAN, QUADS, QUAD_STRIP, POLYGON };
enum { FLOAT = 2, UNORM8 = 4 };
enum { LONG = 300 }; /* constants in it: more than a uniform block of 256 holds */

static uint8_t g_mem[2][MEM_SIZE];
static int g_failures;
static brr* r;
static uint32_t want[H][W]; /* the picture, A8R8G8B8 */

#define CHECK(cond, ...)                                         \
    do {                                                         \
        if (!(cond)) {                                           \
            g_failures++;                                        \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                        \
            fputc('\n', stderr);                                 \
        }                                                        \
    } while (0)

static uint8_t* guest(void* user, uint32_t loc, uint32_t off, uint32_t size)
{
    (void)user;
    return size && loc <= MAIN && (uint64_t)off + size <= MEM_SIZE ? g_mem[loc] + off : NULL;
}

static void method(uint32_t m, uint32_t arg) { brr_hooks(r)->method(brr_hooks(r)->user, m, arg); }

static uint32_t bits(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}
static void methodf(uint32_t m, float f) { method(m, bits(f)); }

static void put32(uint32_t loc, uint32_t off, uint32_t v)
{
    for (int i = 0; i < 4; i++) g_mem[loc][off + i] = (uint8_t)(v >> (24 - 8 * i));
}
static uint32_t get32(uint32_t loc, uint32_t off)
{
    const uint8_t* p = g_mem[loc] + off;
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* ---- programs: MOV, ADD and texture fetches, in the encodings tests/hlsl.c writes ------------------------------ */

/* o[HPOS] = v[0]; o[COL0] = v[3] */
static const uint32_t k_vp_pass[2][4] = {
    {0x401F9C6Cu, 0x0040000Du, 0x8106C083u, 0x6041FF80u},
    {0x401F9C6Cu, 0x0040030Du, 0x8106C083u, 0x6041FF85u},
};
/* o[HPOS] = v[0] + c[300]; o[COL0] = c[5] */
static const uint32_t k_vp_const[2][4] = {
    {0x401F9C6Cu, 0x00D2C00Du, 0x8106C083u, 0x6061FF80u},
    {0x401F9C6Cu, 0x0040500Du, 0x8186C083u, 0x6041FF85u},
};
/* R0 = COL0 */
static const uint32_t k_fp_colour[1][4] = {{0x01003E01u, 0x1C9DC801u, 0, 0}};
/* H0 = COL0 */
static const uint32_t k_fp_half[1][4] = {{0x01003E81u, 0x1C9DC801u, 0, 0}};
/* R0 = the constant in the slot after */
static const uint32_t k_fp_const[1][4] = {{0x01001E01u, 0x1C9DC802u, 0, 0}};
/* R0 = COL0; R2 = COL0.yxzw; R3 = COL0.zzzw; R4 = COL0.xxxx */
static const uint32_t k_fp_mrt[4][4] = {
    {0x01003E00u, 0x1C9DC801u, 0, 0},
    {0x01003E04u, 0x1C9DC201u, 0, 0},
    {0x01003E06u, 0x1C9DD401u, 0, 0},
    {0x01003E09u, 0x1C9C0001u, 0, 0},
};
/* R0 = WPOS */
static const uint32_t k_fp_wpos[1][4] = {{0x01001E01u, 0x1C9DC801u, 0, 0}};

/* R0 = TEX(f[TEX0]), unit 3 */
static const uint32_t k_fp_tex[1][4] = {{0x17069E01u, 0x1C9DC801u, 0, 0}};
/* o[HPOS] = v[0]; R1 = TXL(v[0]), unit 2; o[COL0] = R1 */
static const uint32_t k_vp_tex[3][4] = {
    {0x401F9C6Cu, 0x0040000Du, 0x8106C083u, 0x6041FF80u},
    {0x00009C6Cu, 0x0640000Du, 0x81000203u, 0x6041FFFCu},
    {0x401F9C6Cu, 0x0040000Du, 0x8286C083u, 0x6041FF85u},
};

/* o[HPOS] = v[0]; o[COL0] = v[3]; o[BFC0] = v[4]; o[FOGC] = v[5]; o[TEX0] = v[8] */
static const uint32_t k_vp_all[5][4] = {
    {0x401F9C6Cu, 0x0040000Du, 0x8106C083u, 0x6041FF80u}, {0x401F9C6Cu, 0x0040030Du, 0x8106C083u, 0x6041FF84u},
    {0x401F9C6Cu, 0x0040040Du, 0x8106C083u, 0x6041FF8Cu}, {0x401F9C6Cu, 0x0040050Du, 0x8106C083u, 0x6041FF94u},
    {0x401F9C6Cu, 0x0040080Du, 0x8106C083u, 0x6041FF9Du},
};
/* R0 = FOGC; R0 = TEX0 */
static const uint32_t k_fp_fog[1][4] = {{0x01007E01u, 0x1C9DC801u, 0, 0}};
static const uint32_t k_fp_coord[1][4] = {{0x01009E01u, 0x1C9DC801u, 0, 0}};

static void use_vp(const uint32_t (*w)[4], uint32_t n)
{
    method(0x1E9C, 0); /* VP_UPLOAD_FROM_ID */
    for (uint32_t i = 0; i < 4 * n; i++) method(0x0B80 + 4 * i, w[i / 4][i % 4]);
    method(0x1EA0, 0); /* VP_START_FROM_ID */
}

/* A slot in guest memory: each word's halves swapped. */
static void put_fp(uint32_t off, const uint32_t (*w)[4], uint32_t n)
{
    for (uint32_t i = 0; i < 4 * n; i++) put32(LOCAL, off + 4 * i, w[i / 4][i % 4] << 16 | w[i / 4][i % 4] >> 16);
}
static void use_fp(const uint32_t (*w)[4], uint32_t n)
{
    put_fp(FP_AT, w, n);
    method(0x08E4, FP_AT | 1); /* SHADER_PROGRAM, local */
}

/* ---- the picture ---------------------------------------------------------------------------------------------- */

static void surface(uint32_t targets, uint32_t zfmt)
{
    static const uint32_t dma[4] = {0x0194, 0x018C, 0x01B4, 0x01B8}, off[4] = {0x0210, 0x0218, 0x0288, 0x028C},
                          pitch[4] = {0x020C, 0x021C, 0x0280, 0x0284};
    for (uint32_t i = 0; i < 4; i++) {
        method(dma[i], 0xFEED0000u);
        method(off[i], COLOR_AT + i * 0x10000u);
        method(pitch[i], W * 4);
    }
    method(0x0198, 0xFEED0000u); /* DMA_ZETA */
    method(0x0214, ZETA_AT);
    method(0x022C, W * 4);
    method(0x0220, targets); /* COLOR_TARGET */
    method(0x0200, W << 16); /* CLIP_H */
    method(0x0204, H << 16); /* CLIP_V */
    method(0x0208, 8u | zfmt << 5 | 1u << 8);
    method(0x08C0, 4095u << 16); /* SCISSOR_H */
    method(0x08C4, 4095u << 16);
}

static void clear(uint32_t argb)
{
    method(0x1D90, argb);
    method(0x1D94, 0xF0);
    for (int i = 0; i < W * H; i++) want[0][i] = argb;
}

static const char* g_capture;

/* A renderer with an A8R8G8B8 target cleared to a colour no test draws, and the copying programs. */
static void open_renderer(void)
{
    brr_desc d;
    memset(&d, 0, sizeof d);
    memset(g_mem, 0, sizeof g_mem);
    d.headless = 1;
    d.capture_path = g_capture;
    d.shader_cache_dir = "";
    d.guest = guest;
    r = brr_create(&d);
    if (!r) {
        fprintf(stderr, "no renderer\n");
        exit(1);
    }
    surface(1, 2);
    clear(0x20406080u);
    use_vp(k_vp_pass, 2);
    use_fp(k_fp_colour, 1);
    method(0x1D60, 0x40); /* SHADER_CONTROL: the outputs are R registers */
    for (uint32_t i = 0; i < 4; i++) {
        methodf(0x0A20 + 4 * i, 0.0f);              /* VIEWPORT_TRANSLATE */
        methodf(0x0A30 + 4 * i, i < 3 ? 1.0f : 0.0f); /* VIEWPORT_SCALE */
    }
}

static void label(void) { brr_hooks(r)->sync(brr_hooks(r)->user, RSX_RAW_SYNC_SEMAPHORE_RELEASE, 0); }

static int near8(uint32_t a, uint32_t b, int tol)
{
    for (int s = 0; s < 32; s += 8)
        if (abs((int)(a >> s & 0xFF) - (int)(b >> s & 0xFF)) > tol) return 0;
    return 1;
}

/* Surface i in guest memory against `want`. */
static void check_surface(const char* what, uint32_t i, int tol)
{
    label();
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) {
            const uint32_t got = get32(LOCAL, COLOR_AT + i * 0x10000u + (y * W + x) * 4);
            if (!near8(got, want[y][x], tol)) {
                CHECK(0, "%s: surface %u (%u, %u) is %08X, expected %08X", what, i, x, y, got, want[y][x]);
                return;
            }
        }
}
static void check(const char* what) { check_surface(what, 0, 0); }

static void want_rect(int x0, int y0, int x1, int y1, uint32_t argb)
{
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) want[y][x] = argb;
}

/* ---- vertices ------------------------------------------------------------------------------------------------- */

static void array(uint32_t attr, uint32_t type, uint32_t size, uint32_t stride, uint32_t freq, uint32_t loc,
                  uint32_t off)
{
    method(0x1740 + 4 * attr, type | size << 4 | stride << 8 | freq << 16);
    method(0x1680 + 4 * attr, off | loc << 31);
}
static void no_array(uint32_t attr) { method(0x1740 + 4 * attr, FLOAT); }

/* The current value of an attribute, for all vertices when it has no array. */
static void value(uint32_t attr, float x, float y, float z, float w)
{
    const float v[4] = {x, y, z, w};
    for (uint32_t i = 0; i < 4; i++) methodf(0x1C00 + 16 * attr + 4 * i, v[i]);
}
static void colour(uint32_t argb)
{
    value(3, (float)(argb >> 16 & 0xFF) / 255, (float)(argb >> 8 & 0xFF) / 255, (float)(argb & 0xFF) / 255,
          (float)(argb >> 24) / 255);
}

static void draw_arrays(uint32_t prim, uint32_t first, uint32_t count)
{
    method(0x1808, prim);
    for (; count; first += 256, count -= count > 256 ? 256 : count)
        method(0x1814, first | ((count > 256 ? 256 : count) - 1) << 24);
    method(0x1808, 0);
}

static void vertex(uint32_t at, uint32_t i, float x, float y, float z)
{
    put32(LOCAL, at + 12 * i, bits(x));
    put32(LOCAL, at + 12 * i + 4, bits(y));
    put32(LOCAL, at + 12 * i + 8, bits(z));
}

/* A rectangle in one colour. Each has its own vertices: a draw reads them at its end. */
static void rect(float x0, float y0, float x1, float y1, float z, uint32_t argb)
{
    vertex(VERTS_AT, 0, x0, y0, z);
    vertex(VERTS_AT, 1, x0, y1, z);
    vertex(VERTS_AT, 2, x1, y1, z);
    vertex(VERTS_AT, 3, x1, y0, z);
    array(0, FLOAT, 3, 12, 0, LOCAL, VERTS_AT);
    no_array(3);
    colour(argb);
    draw_arrays(QUADS, 0, 4);
}

/* ---- tests ---------------------------------------------------------------------------------------------------- */

/* The same rectangle from every primitive and every source of vertices, each in a colour of its own. */
static void test_sources(void)
{
    /* Its corners, 0 top left, 1 bottom left, 2 bottom right, 3 top right, as each primitive wants them. */
    static const struct { const char* name; uint32_t prim, n, corner[6]; } prims[] = {
        {"triangles", TRIANGLES, 6, {0, 1, 2, 0, 2, 3}}, {"strip", TRIANGLE_STRIP, 4, {0, 1, 3, 2}},
        {"fan", TRIANGLE_FAN, 4, {0, 1, 2, 3}},          {"quads", QUADS, 4, {0, 1, 2, 3}},
        {"quad strip", QUAD_STRIP, 4, {0, 1, 3, 2}},     {"polygon", POLYGON, 4, {0, 1, 2, 3}},
    };
    static const char* const sources[] = {"arrays", "16-bit indices", "32-bit indices", "inline", "immediate"};
    static const float xy[4][2] = {{4, 6}, {4, 25}, {20, 25}, {20, 6}};
    open_renderer();
    for (uint32_t p = 0; p < 6; p++)
        for (uint32_t s = 0; s < 5; s++) {
            const uint32_t argb = 0xFF000000u | (40 * p + 7) << 16 | (50 * s + 3) << 8 | 0x11, n = prims[p].n;
            char what[64];
            snprintf(what, sizeof what, "%s from %s", prims[p].name, sources[s]);
            clear(0x20406080u);
            want_rect(4, 6, 20, 25, argb);
            const uint32_t rgba = argb << 8 | argb >> 24;
            /* x, y as floats, then the colour's bytes */
            for (uint32_t i = 0; i < n; i++) {
                /* The indexed draws go backwards through the array, from base index 100 at element 107. */
                const uint32_t at = VERTS_AT + 12 * (s == 1 || s == 2 ? 107 - i : i + 3);
                put32(LOCAL, at, bits(xy[prims[p].corner[i]][0]));
                put32(LOCAL, at + 4, bits(xy[prims[p].corner[i]][1]));
                put32(LOCAL, at + 8, rgba);
                if (s == 1) {
                    g_mem[MAIN][INDEX_AT + 2 * (i + 5)] = 0;
                    g_mem[MAIN][INDEX_AT + 2 * (i + 5) + 1] = (uint8_t)(7 - i);
                } else if (s == 2) {
                    put32(MAIN, INDEX_AT + 4 * (i + 5), 7 - i);
                }
            }
            array(0, FLOAT, 2, 12, 0, LOCAL, VERTS_AT);
            array(3, UNORM8, 4, 12, 0, LOCAL, VERTS_AT + 8);
            method(0x173C, s == 1 || s == 2 ? 100 : 0); /* VERTEX_DATA_BASE_INDEX */
            method(0x181C, INDEX_AT);
            method(0x1820, 1u | (s == 1) << 4); /* INDEX_ARRAY_DMA: main, 1 for 16 bits */
            method(0x1808, prims[p].prim);
            if (s == 0) method(0x1814, 3 | (n - 1) << 24);
            if (s == 1 || s == 2) method(0x1824, 5 | (n - 1) << 24);
            for (uint32_t i = 0; i < n && s >= 3; i++) {
                const float* c = xy[prims[p].corner[i]];
                if (s == 3) {
                    methodf(0x1818, c[0]); /* INLINE_ARRAY */
                    methodf(0x1818, c[1]);
                    method(0x1818, rgba);
                } else {
                    colour(argb);
                    methodf(0x1880, c[0]); /* VERTEX_DATA2F of attribute 0 */
                    methodf(0x1884, c[1]);
                }
            }
            method(0x1808, 0);
            check(what);
        }
    brr_destroy(r);
}

/* A strip cut in three by the restart index, over two batches. */
static void test_restart(void)
{
    static const uint8_t index[] = {0, 1, 3, 2, 0xFF, 4, 5, 7, 6, 0xFF, 8, 9, 11, 10};
    open_renderer();
    for (uint32_t i = 0; i < 3; i++) {
        const float x = 1.0f + 10.0f * (float)i;
        vertex(VERTS_AT, 4 * i, x, 3, 0);
        vertex(VERTS_AT, 4 * i + 1, x, 9, 0);
        vertex(VERTS_AT, 4 * i + 2, x + 8, 9, 0);
        vertex(VERTS_AT, 4 * i + 3, x + 8, 3, 0);
        want_rect((int)x, 3, (int)x + 8, 9, 0xFF010203u);
    }
    for (uint32_t i = 0; i < sizeof index; i++) {
        g_mem[LOCAL][INDEX_AT + 2 * i] = index[i] == 0xFF ? 0xFF : 0;
        g_mem[LOCAL][INDEX_AT + 2 * i + 1] = index[i];
    }
    array(0, FLOAT, 3, 12, 0, LOCAL, VERTS_AT);
    colour(0xFF010203u);
    method(0x181C, INDEX_AT);
    method(0x1820, 1u << 4);
    method(0x1DAC, 1);      /* RESTART_INDEX_ENABLE */
    method(0x1DB0, 0xFFFF); /* RESTART_INDEX */
    method(0x1808, TRIANGLE_STRIP);
    method(0x1824, 0 | 2u << 24);
    method(0x1824, 3 | 10u << 24);
    method(0x1808, 0);
    check("restart index");
    brr_destroy(r);
}

/* Colours between the corners, at pixel centres, and rows from the top. */
static void test_interpolation(void)
{
    open_renderer();
    rect(0, 0, W, H, 0, 0);
    for (uint32_t i = 0; i < 4; i++) {
        put32(LOCAL, INDEX_AT + 16 * i, bits(i >= 2 ? 1.0f : 0.0f));                /* red to the right */
        put32(LOCAL, INDEX_AT + 16 * i + 4, bits(i == 1 || i == 2 ? 1.0f : 0.0f)); /* green downwards */
        put32(LOCAL, INDEX_AT + 16 * i + 8, bits(0.5f));
        put32(LOCAL, INDEX_AT + 16 * i + 12, bits(1.0f));
    }
    array(3, FLOAT, 4, 16, 0, LOCAL, INDEX_AT);
    draw_arrays(QUADS, 0, 4);
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++)
            want[y][x] = 0xFF000080u | (uint32_t)((x + 0.5) / W * 255 + 0.5) << 16 |
                         (uint32_t)((y + 0.5) / H * 255 + 0.5) << 8;
    check_surface("interpolation", 0, 1);
    brr_destroy(r);
}

/* Constants change between draws of one submission: the vertex program's, past the first block of 256 too, and the
 * fragment program's own, in guest memory, with the program's place unchanged. */
static void test_constants(void)
{
    open_renderer();
    use_vp(k_vp_const, 2);
    for (uint32_t i = 0; i < 3; i++) {
        const float k[2][4] = {{(float)(10 * i), 2, 0, 0}, {(float)i / 5, 0, 1, 1}};
        for (uint32_t j = 0; j < 2; j++) {
            method(0x1EFC, j ? 5 : 300); /* TRANSFORM_CONSTANT_LOAD */
            for (uint32_t c = 0; c < 4; c++) methodf(0x1F00 + 4 * c, k[j][c]);
        }
        rect(1, 1, 9, 9, 0, 0);
        want_rect(10 * (int)i + 1, 3, 10 * (int)i + 9, 11, 0xFF0000FFu | 51 * i << 16);
    }
    use_vp(k_vp_pass, 2);
    use_fp(k_fp_const, 1);
    for (uint32_t i = 0; i < 3; i++) {
        const uint32_t k[1][4] = {{bits(0), bits((float)i / 5), bits(0), bits(1)}};
        put_fp(FP_AT + 16, k, 1);
        rect((float)(10 * i), 20, (float)(10 * i + 7), 30, 0, 0xFFFFFFFFu);
        want_rect(10 * (int)i, 20, 10 * (int)i + 7, 30, 0xFF000000u | 51 * i << 8);
    }
    check("constants");
    brr_destroy(r);
}

/* A fragment program with more constants than one uniform block holds: R0 is the first, but for its green, which is
 * the last. Those between go to R2, which no target takes. */
static void test_long_program(void)
{
    static uint32_t w[2 * LONG][4];
    memset(w, 0, sizeof w);
    for (uint32_t i = 0; i < LONG; i++) {
        const int last = i == LONG - 1;
        w[2 * i][0] = last ? 0x01000401u : i ? 0x01001E04u : 0x01001E00u;
        w[2 * i][1] = 0x1C9DC802u;
        for (uint32_t k = 0; k < 4; k++) w[2 * i + 1][k] = bits(last ? 0.8f : i ? 0.6f : 0.2f);
    }
    open_renderer();
    put_fp(LONG_AT, w, 2 * LONG);
    method(0x08E4, LONG_AT | 1);
    rect(2, 3, 20, 21, 0, 0xFFFFFFFFu);
    want_rect(2, 3, 20, 21, 0x3333CC33u);
    check("a program with 300 constants");

    /* Programs no shader can be written for: a new one at each draw, more than are kept. The next draw works. */
    enum { TOO_LONG = 8000 };
    static uint32_t fog[TOO_LONG][4];
    for (uint32_t i = 0; i < TOO_LONG; i++) {
        fog[i][0] = (k_fp_fog[0][0] & ~1u) | (i == TOO_LONG - 1);
        fog[i][1] = k_fp_fog[0][1];
    }
    put_fp(LONG_AT, (const uint32_t(*)[4])fog, TOO_LONG);
    for (uint32_t i = 0; i < 1000; i++) {
        method(0x08CC, i); /* FOG_MODE */
        rect(0, 0, W, H, 0, 0xFFFFFFFFu);
    }
    use_fp(k_fp_colour, 1);
    rect(22, 3, 30, 21, 0, 0xFF445566u);
    want_rect(22, 3, 30, 21, 0xFF445566u);
    check("more programs than are kept");
    brr_destroy(r);
}

/* What the vertex program hands over, as registers change it: back colours, fog and texture coordinates. */
static void test_varyings(void)
{
    open_renderer();
    use_vp(k_vp_all, 5);
    value(4, 0, 0, 1, 1);
    value(5, 0.75f, 0, 0, 0);
    value(8, 0.2f, 0.4f, 0.6f, 0.8f);
    rect(6, 0, 0, 6, 0, 0xFFFF0000u); /* clockwise: a back face */
    want_rect(0, 0, 6, 6, 0xFFFF0000u);
    method(0x142C, 1); /* VERTEX_PROGRAM_TWO_SIDE */
    rect(14, 0, 8, 6, 0, 0xFFFF0000u);
    want_rect(8, 0, 14, 6, 0xFF0000FFu);
    rect(16, 0, 22, 6, 0, 0xFFFF0000u);
    want_rect(16, 0, 22, 6, 0xFFFF0000u);

    use_fp(k_fp_fog, 1);
    methodf(0x08D0, 1.25f); /* FOG_PARAMS */
    methodf(0x08D4, 0.5f);
    method(0x08CC, 0x2601); /* FOG_MODE: linear, 0.5 * 0.75 + 1.25 - 1 */
    rect(0, 8, 6, 14, 0, 0);
    want_rect(0, 8, 6, 14, 0x00BF9F00u);
    method(0x08CC, 0x0800); /* e to the 11.084 * (1.625 - 1.5), more than 1 */
    rect(8, 8, 14, 14, 0, 0);
    want_rect(8, 8, 14, 14, 0x00BFFF00u);

    use_fp(k_fp_coord, 1);
    rect(0, 16, 6, 22, 0, 0);
    want_rect(0, 16, 6, 22, 0xCC336699u);
    method(0x0B40, 1); /* TEX_COORD_CONTROL: two components, then 0 and the position's w */
    rect(8, 16, 14, 22, 0, 0);
    want_rect(8, 16, 14, 22, 0xFF336600u);
    check_surface("back colours, fog and texture coordinates", 0, 1);
    brr_destroy(r);
}

/* Which elements a draw reads: ranges with a gap between them, offsets, base indices and numbers that wrap. */
static void test_elements(void)
{
    open_renderer();
    for (uint32_t i = 0; i < 6; i++) {
        const float x = (float)(5 * i);
        vertex(VERTS_AT, 4 * i, x, 0, 0);
        vertex(VERTS_AT, 4 * i + 1, x, 9, 0);
        vertex(VERTS_AT, 4 * i + 2, x + 4, 9, 0);
        vertex(VERTS_AT, 4 * i + 3, x + 4, 0, 0);
    }
    array(0, FLOAT, 3, 12, 0, LOCAL, VERTS_AT);
    colour(0xFF445566u);
    method(0x1808, QUADS); /* the first and the third quad */
    method(0x1814, 0 | 3u << 24);
    method(0x1814, 8 | 3u << 24);
    method(0x1808, 0);
    want_rect(0, 0, 4, 9, 0xFF445566u);
    want_rect(10, 0, 14, 9, 0xFF445566u);
    check("two ranges in one draw");

    for (uint32_t i = 0; i < 24; i++) put32(LOCAL, INDEX_AT + 4 * i, i);
    method(0x181C, INDEX_AT);
    method(0x1820, 0);     /* INDEX_ARRAY_DMA: local, 32 bits */
    method(0x1808, QUADS); /* the last quad, then the fourth */
    method(0x1824, 20 | 3u << 24);
    method(0x1824, 12 | 3u << 24);
    method(0x1808, 0);
    want_rect(25, 0, 29, 9, 0xFF445566u);
    want_rect(15, 0, 19, 9, 0xFF445566u);
    check("two ranges of indices in one draw");

    clear(0x20406080u);
    array(0, FLOAT, 3, 12, 0, LOCAL, VERTS_AT - 48);
    method(0x1738, 96); /* VERTEX_DATA_BASE_OFFSET: one quad further */
    draw_arrays(QUADS, 0, 4);
    want_rect(5, 0, 9, 9, 0xFF445566u);
    method(0x1738, 0);
    check("a base offset");

    /* Frequency 1 is one element a vertex, base index and all. Without RESTART_INDEX_ENABLE, 2 is an index. */
    method(0x173C, 16);
    method(0x1DB0, 2); /* RESTART_INDEX */
    array(0, FLOAT, 3, 12, 1, LOCAL, VERTS_AT);
    method(0x1808, QUADS);
    method(0x1824, 3u << 24);
    method(0x1808, 0);
    want_rect(20, 0, 24, 9, 0xFF445566u);
    check("a base index at frequency 1");

    /* Colours at elements 0xFFFFE, 0xFFFFF, 0 and 1, a byte apart; the corners repeat, with no base index. */
    memset(g_mem[MAIN] + 0x1000, 0x77, 5);
    memset(g_mem[MAIN] + 0x1000 + 0xFFFFE, 0x77, 5);
    method(0x173C, 0xFFFFE);
    array(0, FLOAT, 3, 12, 4, LOCAL, VERTS_AT + 20 * 12);
    method(0x1FC0, 1);
    array(3, UNORM8, 4, 1, 0, MAIN, 0x1000);
    method(0x1808, QUADS);
    method(0x1824, 3u << 24);
    method(0x1808, 0);
    want_rect(25, 0, 29, 9, 0x77777777u);
    method(0x1FC0, 0);
    method(0x173C, 0);
    check("element numbers that wrap");

    /* The colour first in each vertex: the last vertex ends with its position. */
    for (uint32_t i = 0; i < 4; i++) {
        put32(LOCAL, VERTS_AT + 16 * i, 0x40506070u);
        vertex(VERTS_AT + 4 * i + 4, i, i < 2 ? 0.0f : 30.0f, i % 3 ? 30.0f : 20.0f, 0);
    }
    array(0, FLOAT, 3, 16, 0, LOCAL, VERTS_AT + 4);
    array(3, UNORM8, 4, 16, 0, LOCAL, VERTS_AT);
    draw_arrays(QUADS, 0, 4);
    want_rect(0, 20, 30, 30, 0x70405060u);
    check("a colour before the position");
    brr_destroy(r);
}

/* Arrays and then immediate or inline vertices in one draw: the last source counts, and nothing else is read. */
static void test_mixed_sources(void)
{
    static const float at[4][2] = {{0, 0}, {0, 8}, {8, 8}, {8, 0}};
    open_renderer();
    for (uint32_t s = 0; s < 2; s++) {
        const float x = (float)(10 * s);
        array(0, FLOAT, 2, 8, 0, LOCAL, VERTS_AT);
        colour(0xFF99AA10u);
        method(0x1808, QUADS);
        for (uint32_t i = 0; i < 400; i++) method(0x1814, 255u << 24);
        for (uint32_t i = 0; i < 4; i++) {
            methodf(s ? 0x1818 : 0x1880, x + at[i][0]);
            methodf(s ? 0x1818 : 0x1884, at[i][1]);
        }
        method(0x1808, 0);
        want_rect(10 * (int)s, 0, 10 * (int)s + 8, 8, 0xFF99AA10u);
    }
    check("mixed sources");
    brr_destroy(r);
}

/* Vertices in tiled main memory, across a row of the tile's blocks. */
static void test_tiled_vertices(void)
{
    static const float at[4][2] = {{3, 5}, {3, 17}, {25, 17}, {25, 5}};
    const rsx_tile t = {0x80000, 0x80000, 8192, 0}; /* one band of 64 rows */
    const uint32_t first = t.offset + 3 * t.pitch - 24;
    open_renderer();
    brr_hooks(r)->tile(brr_hooks(r)->user, 0, MAIN, t.offset, t.size, t.pitch, t.bank);
    for (uint32_t i = 0; i < 32; i++)
        g_mem[MAIN][rsx_tile_address(&t, first + i)] = (uint8_t)(bits(at[i / 8][i / 4 % 2]) >> (24 - 8 * (i % 4)));
    array(0, FLOAT, 2, 8, 0, MAIN, first);
    colour(0xFF778899u);
    draw_arrays(QUADS, 0, 4);
    want_rect(3, 5, 25, 17, 0xFF778899u);
    check("tiled vertices");
    brr_destroy(r);
}

/* 48 pipelines, so that some share a bucket of the cache: every colour mask with three ways to blend, and a stencil
 * mask that changes nothing but the pipeline. */
static void test_many_pipelines(void)
{
    static const uint32_t factors[3][2] = {{1, 0}, {0, 1}, {1, 1}};
    open_renderer();
    method(0x0310, 1);
    method(0x0328, 1); /* STENCIL_TEST_ENABLE; always is the reset state */
    for (uint32_t i = 0; i < 48; i++) {
        const uint32_t m = i % 16, x = 2 * m, y = 2 * (i / 16);
        const uint32_t on = (m >> 3) << 24 | (m >> 2 & 1u) << 16 | (m >> 1 & 1u) << 8 | (m & 1u), bytes = on * 0xFFu;
        const uint32_t back = 0x20406080u, src = 0x11223344u;
        const uint32_t drawn = i < 16 ? src : i < 32 ? back : src + back;
        method(0x0324, on);
        method(0x0338, i * 37 & 0xFF); /* STENCIL_FUNC_MASK */
        method(0x0314, factors[i / 16][0] * 0x10001u);
        method(0x0318, factors[i / 16][1] * 0x10001u);
        rect((float)x, (float)y, (float)x + 2, (float)y + 2, 0, src);
        want_rect((int)x, (int)y, (int)x + 2, (int)y + 2, (drawn & bytes) | (back & ~bytes));
    }
    check("many pipelines");

    /* More than the cache keeps: each depth offset is a pipeline. */
    method(0x0310, 0);
    method(0x0324, 0x01010101u);
    method(0x0A68, 1); /* POLYGON_OFFSET_FILL_ENABLE */
    for (uint32_t i = 0; i < 4200; i++) {
        const uint32_t x = i % W, y = 8 + i / W % (H - 8);
        methodf(0x0A7C, (float)i);
        rect((float)x, (float)y, (float)x + 1, (float)y + 1, 0, 0xFF000000u | i);
        want_rect((int)x, (int)y, (int)x + 1, (int)y + 1, 0xFF000000u | i);
    }
    check("more pipelines than are kept");
    brr_destroy(r);
}

/* One element for several vertices, and elements that repeat. */
static void test_dividers(void)
{
    static const uint32_t c[4] = {0xFF1000FFu, 0xFF2000FFu, 0xFF3000FFu, 0xFF4000FFu};
    open_renderer();
    for (uint32_t i = 0; i < 4; i++) put32(LOCAL, INDEX_AT + 4 * i, c[i] << 8 | c[i] >> 24);
    for (uint32_t i = 0; i < 4; i++) {
        const float x = (float)(8 * i);
        vertex(VERTS_AT, 4 * i, x, 0, 0);
        vertex(VERTS_AT, 4 * i + 1, x, 8, 0);
        vertex(VERTS_AT, 4 * i + 2, x + 8, 8, 0);
        vertex(VERTS_AT, 4 * i + 3, x + 8, 0, 0);
    }
    array(0, FLOAT, 3, 12, 0, LOCAL, VERTS_AT);
    array(3, UNORM8, 4, 4, 4, LOCAL, INDEX_AT);
    method(0x1FC0, 0); /* FREQUENCY_DIVIDER_OPERATION: division */
    draw_arrays(QUADS, 0, 16);
    for (int i = 0; i < 4; i++) want_rect(8 * i, 0, 8 * i + 8, 8, c[i]);
    check("a divided attribute");

    /* Modulo 4: the four corners repeat, so four quads lie on top of each other, and the last colour stays. */
    array(0, FLOAT, 3, 12, 4, LOCAL, VERTS_AT);
    method(0x1FC0, 1);
    draw_arrays(QUADS, 0, 16);
    want_rect(0, 0, 8, 8, c[3]);
    check("a repeated attribute");
    method(0x1FC0, 0);
    brr_destroy(r);
}

/* Depth: tested against and written to a Z24S8 surface, which goes back to guest memory. */
static void test_depth(void)
{
    open_renderer();
    method(0x1D8C, 0xFFFFFF07u); /* depth 1, stencil 7 */
    method(0x1D94, 3);
    label(); /* the clear goes to guest memory now, so the draws' own depths must follow it */
    method(0x0A74, 1);     /* DEPTH_TEST_ENABLE; LESS and writes are the reset state */
    rect(0, 0, 16, 16, 0.5f, 0xFF0000FFu);
    rect(8, 8, 24, 24, 0.25f, 0xFF00FF00u);
    rect(0, 0, 32, 32, 0.75f, 0xFFFF0000u); /* only where nothing nearer is */
    method(0x0A70, 0);                      /* DEPTH_MASK */
    rect(28, 28, 32, 32, 0.125f, 0xFFFFFFFFu);
    want_rect(0, 0, 32, 32, 0xFFFF0000u);
    want_rect(0, 0, 16, 16, 0xFF0000FFu);
    want_rect(8, 8, 24, 24, 0xFF00FF00u);
    want_rect(28, 28, 32, 32, 0xFFFFFFFFu);
    check("depth");
    static const struct { uint32_t x, y; double z; } at[] = {
        {2, 2, 0.5}, {12, 12, 0.25}, {30, 2, 0.75}, {30, 30, 0.75},
    };
    for (int i = 0; i < 4; i++) {
        const uint32_t zs = get32(LOCAL, ZETA_AT + (at[i].y * W + at[i].x) * 4);
        const double z = (zs >> 8) / 16777215.0;
        CHECK(z - at[i].z < 1e-6 && at[i].z - z < 1e-6 && (zs & 0xFF) == 7, "depth at (%u, %u) is %08X", at[i].x,
              at[i].y, zs);
    }
    brr_destroy(r);
}

/* CLIP_MIN and CLIP_MAX cut a draw at their planes, or hold its depth there when ZMIN_MAX_CONTROL clamps. */
static void test_depth_range(void)
{
    open_renderer();
    method(0x1D8C, 0xFFFFFF00u);
    method(0x1D94, 3);
    method(0x0A74, 1);
    methodf(0x0394, 0.25f);
    methodf(0x0398, 0.75f);
    rect(0, 0, 8, 8, 0.125f, 0xFFFF0000u);
    rect(8, 0, 16, 8, 0.5f, 0xFF00FF00u);
    rect(16, 0, 24, 8, 0.875f, 0xFF0000FFu);
    want_rect(8, 0, 16, 8, 0xFF00FF00u);
    method(0x1D78, 0x10);
    rect(24, 0, 32, 8, 0.875f, 0xFFFFFFFFu);
    want_rect(24, 0, 32, 8, 0xFFFFFFFFu);
    check("depth range");
    static const struct { uint32_t x, z; } at[] = {{4, 0xFFFFFF}, {12, 0x7FFFFF}, {20, 0xFFFFFF}, {28, 0xBFFFFF}};
    for (int i = 0; i < 4; i++) {
        const uint32_t z = get32(LOCAL, ZETA_AT + (4 * W + at[i].x) * 4) >> 8;
        CHECK(z - at[i].z + 1 <= 2, "depth range: the depth at %u is %06X, expected %06X", at[i].x, z, at[i].z);
    }
    brr_destroy(r);
}

/* POLYGON_OFFSET_BIAS moves a depth by 2^-24 a unit. */
static void test_depth_offset(void)
{
    static const float units[4] = {0, 1024, -1024, 1048576};
    static const uint32_t depth[4] = {0x400000, 0x400400, 0x3FFC00, 0x500000};
    open_renderer();
    method(0x1D8C, 0xFFFFFF00u);
    method(0x1D94, 3);
    method(0x0A74, 1);
    method(0x0A68, 1); /* POLYGON_OFFSET_FILL_ENABLE */
    for (uint32_t i = 0; i < 4; i++) {
        methodf(0x0A7C, units[i]);
        rect((float)(8 * i), 0, (float)(8 * i + 8), 8, 0.25f, 0xFFFFFFFFu);
    }
    label();
    for (uint32_t i = 0; i < 4; i++) {
        const uint32_t z = get32(LOCAL, ZETA_AT + (4 * W + 8 * i + 4) * 4) >> 8;
        CHECK(z - depth[i] + 1 <= 2, "an offset of %g units gives depth %06X, expected %06X", units[i], z, depth[i]);
    }
    brr_destroy(r);

    /* The same on Z16, whose unit is taken to be 2^-16. */
    open_renderer();
    surface(1, 1);
    method(0x022C, W * 2);
    method(0x1D8C, 0xFFFF);
    method(0x1D94, 1);
    method(0x0A74, 1);
    method(0x0A68, 1);
    for (uint32_t i = 0; i < 4; i++) {
        methodf(0x0A7C, units[i] / 256);
        rect((float)(8 * i), 0, (float)(8 * i + 8), 8, 0.25f, 0xFFFFFFFFu);
    }
    label();
    for (uint32_t i = 0; i < 4; i++) {
        const uint32_t two = get32(LOCAL, ZETA_AT + (4 * W + 8 * i + 4) * 2), z = two >> 16;
        CHECK(z - (depth[i] >> 8) + 1 <= 2, "an offset of %g units gives Z16 depth %04X, expected %04X", units[i] / 256,
              z, depth[i] >> 8);
    }
    brr_destroy(r);
}

/* Points and lines cover the pixels they go through, one pixel wide. */
static void test_points_and_lines(void)
{
    open_renderer();
    colour(0xFFFF8000u);
    no_array(3);
    array(0, FLOAT, 3, 12, 0, LOCAL, VERTS_AT);
    for (uint32_t i = 0; i < 4; i++) vertex(VERTS_AT, i, 3.5f + 8 * (float)i, 2.5f + 3 * (float)i, 0);
    draw_arrays(POINTS, 0, 4);
    for (int i = 0; i < 4; i++) want_rect(3 + 8 * i, 2 + 3 * i, 4 + 8 * i, 3 + 3 * i, 0xFFFF8000u);
    /* A pixel whose middle a line does not reach is not the line's. */
    const float ends[4][2] = {{2.2f, 20.5f}, {12.2f, 20.5f}, {20.5f, 16.2f}, {20.5f, 28.2f}};
    for (uint32_t i = 0; i < 4; i++) vertex(VERTS_AT, 8 + i, ends[i][0], ends[i][1], 0);
    draw_arrays(LINES, 8, 4);
    want_rect(2, 20, 12, 21, 0xFFFF8000u);
    want_rect(20, 16, 21, 28, 0xFFFF8000u);
    check("points and lines");
    brr_destroy(r);
}

/* SHADER_CONTROL picks the register a program's colour is in, so one program can give two colours: H0 holds green, and
 * R0, whose x is H0's x and y and whose y is H0's z and w, reads the same bits as two floats of 2^-7. */
static void test_output_register(void)
{
    open_renderer();
    use_fp(k_fp_half, 1);
    method(0x1D60, 0);
    rect(0, 0, 8, 8, 0, 0xFF00FF00u);
    want_rect(0, 0, 8, 8, 0xFF00FF00u);
    method(0x1D60, 0x40);
    rect(8, 0, 16, 8, 0, 0xFF00FF00u);
    want_rect(8, 0, 16, 8, 0x00020200u);
    check("the output register");
    brr_destroy(r);
}

/* Zeros a game writes to an attribute are its value, not the reset value (0, 0, 0, 1). */
static void test_zero_colour(void)
{
    open_renderer();
    rect(0, 0, 8, 8, 0, 0);
    want_rect(0, 0, 8, 8, 0);
    method(0x1808, TRIANGLES);
    method(0x194C, 0); /* VERTEX_DATA4UB of attribute 3 */
    for (uint32_t i = 0; i < 3; i++) {
        methodf(0x1880, i == 1 ? 50.0f : 16.0f); /* VERTEX_DATA2F of attribute 0 */
        methodf(0x1884, i == 2 ? 80.0f : -20.0f);
    }
    method(0x1808, 0);
    for (int y = 0; y < H; y++)
        for (int x = 16; x < W; x++)
            if (34 * (y + 20.5f) / 100 + (x + 0.5f) < 50) want[y][x] = 0;
    check("a colour of zeros");
    brr_destroy(r);
}

/* Between the batches of one BEGIN/END, each batch is drawn with what was set before it. */
static void test_changes_between_batches(void)
{
    open_renderer();
    for (uint32_t q = 0; q < 4; q++) {
        const float x = 7.0f * (float)q;
        vertex(VERTS_AT, 4 * q, x, 0, 0);
        vertex(VERTS_AT, 4 * q + 1, x, 8, 0);
        vertex(VERTS_AT, 4 * q + 2, x + 5, 8, 0);
        vertex(VERTS_AT, 4 * q + 3, x + 5, 0, 0);
        want_rect(7 * (int)q, 0, 7 * (int)q + 5, 8, 0xFF00FF00u);
    }
    for (uint32_t i = 0; i < 4; i++) put32(LOCAL, INDEX_AT + 4 * i, i);
    array(0, FLOAT, 3, 12, 0, LOCAL, VERTS_AT);
    no_array(3);
    colour(0xFF00FF00u);
    method(0x181C, INDEX_AT);
    method(0x1820, 0); /* INDEX_ARRAY_DMA: local, 32 bits */
    method(0x1808, QUADS);
    method(0x173C, 0); /* VERTEX_DATA_BASE_INDEX */
    method(0x1824, 3u << 24);
    method(0x173C, 4);
    method(0x1824, 3u << 24);
    method(0x1680, VERTS_AT + 48); /* the array's offset: with the base index, the third quad */
    method(0x1824, 3u << 24);
    method(0x1738, 48); /* VERTEX_DATA_BASE_OFFSET */
    method(0x1824, 3u << 24);
    method(0x1808, 0);
    method(0x173C, 0);
    method(0x1738, 0);

    /* The same with the vertex program's constants: c[300] moves the quad, c[5] is its colour. */
    use_vp(k_vp_const, 2);
    array(0, FLOAT, 3, 12, 0, LOCAL, VERTS_AT);
    method(0x1808, QUADS);
    for (uint32_t q = 0; q < 3; q++) {
        const float at[4] = {7.0f * (float)q, 16, 0, 0}, c[4] = {(float)q / 2, 0, 1, 1};
        method(0x1EFC, 300); /* VP_UPLOAD_CONST_ID */
        for (uint32_t i = 0; i < 4; i++) methodf(0x1F00 + 4 * i, at[i]);
        method(0x1EFC, 5);
        for (uint32_t i = 0; i < 4; i++) methodf(0x1F00 + 4 * i, c[i]);
        method(0x1814, 3u << 24);
        want_rect(7 * (int)q, 16, 7 * (int)q + 5, 24, 0xFF0000FFu | (q == 0 ? 0 : q == 1 ? 0x800000u : 0xFF0000u));
    }
    method(0x1808, 0);
    check_surface("changes between batches", 0, 1);

    /* Writing the value that is there already does not cut a strip in two. */
    use_vp(k_vp_pass, 2);
    clear(0x20406080u);
    vertex(VERTS_AT, 0, 4, 4, 0);
    vertex(VERTS_AT, 1, 4, 20, 0);
    vertex(VERTS_AT, 2, 20, 4, 0);
    vertex(VERTS_AT, 3, 20, 20, 0);
    colour(0xFFFFFFFFu);
    method(0x1808, TRIANGLE_STRIP);
    method(0x1814, 1u << 24);
    method(0x173C, 0);
    method(0x1814, 2 | 1u << 24);
    method(0x1808, 0);
    want_rect(4, 4, 20, 20, 0xFFFFFFFFu);
    check("a strip over two batches");
    brr_destroy(r);
}

/* The dispatcher keeps 64 KiB of an inline stream; a longer one is skipped, all of it. */
static void test_long_inline(void)
{
    open_renderer();
    method(0x1740, FLOAT | 2 << 4 | 8 << 8);
    no_array(3);
    colour(0xFFFFFFFFu);
    method(0x1808, TRIANGLES);
    for (uint32_t i = 0; i < 9000; i++) {
        methodf(0x1818, i % 3 == 1 ? 60.0f : 0.0f);
        methodf(0x1818, i % 3 == 2 ? 60.0f : 0.0f);
    }
    method(0x1808, 0);
    rect(0, 0, 8, 8, 0, 0xFF123456u); /* and the next draw is done */
    want_rect(0, 0, 8, 8, 0xFF123456u);
    check("an inline stream over 64 KiB");
    brr_destroy(r);
}

/* A colour surface that was taller before, and a depth surface where its lower part was: the first draw is done. */
static void test_smaller_than_before(void)
{
    open_renderer();
    method(0x0204, (H / 2) << 16);
    method(0x0214, COLOR_AT + W * 4 * (H / 2)); /* SURFACE_ZETA_OFFSET */
    method(0x0A74, 1);
    method(0x0A6C, 0x207); /* always */
    rect(0, 0, 8, 8, 0, 0xFFABCDEFu);
    label();
    CHECK(get32(LOCAL, COLOR_AT) == 0xFFABCDEFu, "the draw onto the smaller surface gives %08X",
          get32(LOCAL, COLOR_AT));
    brr_destroy(r);
}

/* WINDOW_OFFSET moves where the surfaces start, for a clear and for a draw, with depth. */
static void test_window_offset(void)
{
    open_renderer();
    label();
    method(0x0200, (W / 2) << 16);
    method(0x0204, (H / 2) << 16);
    method(0x02B8, 4u | 16u << 16);
    method(0x1D90, 0xFF010203u);
    method(0x1D94, 0xF0);
    method(0x1D8C, 0x80000000u);
    method(0x1D94, 3);
    method(0x0A74, 1);
    method(0x0A6C, 0x201); /* less */
    rect(0, 0, 40, 6, 0.25f, 0xFFFFEEDDu);
    rect(0, 6, 40, 12, 0.75f, 0xFFFF0000u);
    want_rect(4, 16, 4 + W / 2, 32, 0xFF010203u);
    want_rect(4, 16, 4 + W / 2, 22, 0xFFFFEEDDu);
    check("a window offset");
    const uint32_t z = get32(LOCAL, ZETA_AT + (16 * W + 4) * 4) >> 8, before = get32(LOCAL, ZETA_AT + (16 * W + 3) * 4);
    CHECK(z - 0x3FFFFF <= 2 && !before, "depth with a window offset is %06X, and %08X before it", z, before);
    method(0x0208, 8u | 2u << 5 | 2u << 8 | 5u << 16 | 5u << 24); /* swizzled, 32x32: skipped */
    rect(0, 0, 40, 40, 0, 0xFF00FF00u);
    check("a swizzled surface with a window offset");

    /* With 2x2 samples a pixel, the offset is in pixels and memory in samples. */
    method(0x02B8, 0);
    surface(1, 2);
    clear(0x20406080u);
    method(0x0208, 8u | 2u << 5 | 1u << 8 | 4u << 12);
    method(0x0200, (W / 4) << 16);
    method(0x0204, (H / 4) << 16);
    method(0x02B8, 2u | 4u << 16);
    method(0x1D90, 0xFF010203u);
    method(0x1D94, 0xF0);
    want_rect(4, 8, 4 + W / 2, 8 + H / 2, 0xFF010203u);
    check("a window offset with 2x2 samples");
    brr_destroy(r);
}

/* A constant for blending on a half-float target is four halves, two of them in a register of their own. */
static void test_half_blend_constant(void)
{
    open_renderer();
    method(0x0208, 11u | 2u << 5 | 1u << 8); /* F_W16Z16Y16X16 */
    method(0x020C, W * 8);
    method(0x0210, COLOR_AT + 0x10000u);
    method(0x0220, 1);
    method(0x0310, 1);
    method(0x0314, 0x80018001u); /* the source times the constant */
    method(0x0318, 0);
    method(0x031C, 0x38003C00u); /* red 1, green 0.5 */
    method(0x037C, 0x34004000u); /* blue 2, alpha 0.25 */
    rect(0, 0, 40, 40, 0, 0xFFFFFFFFu);
    label();
    const uint32_t at = COLOR_AT + 0x10000u, hi = get32(LOCAL, at), lo = get32(LOCAL, at + 4);
    CHECK(hi == 0x3C003800u && lo == 0x40003400u, "the blended halves are %08X %08X", hi, lo);
    brr_destroy(r);
}

/* Textures are white until they are done, in both stages. */
static void test_textures(void)
{
    open_renderer();
    use_fp(k_fp_tex, 1);
    rect(0, 0, 8, 8, 0, 0xFF112233u);
    use_fp(k_fp_colour, 1);
    use_vp(k_vp_tex, 3);
    rect(8, 0, 16, 8, 0, 0xFF112233u);
    want_rect(0, 0, 16, 8, 0xFFFFFFFFu);
    check("textures");

    /* SDL's sampler heap on Direct3D 12 holds 2048, which three don't divide: its debug mode stops at a write past the
     * end. */
    static uint32_t three[3][4];
    for (uint32_t i = 0; i < 3; i++) {
        three[i][0] = (0x17009E00u | i << 17) | (i == 2); /* TEX R0, f[TEX0], unit i */
        three[i][1] = 0x1C9DC801u;
    }
    use_fp((const uint32_t(*)[4])three, 3);
    use_vp(k_vp_pass, 2);
    for (uint32_t i = 0; i < 700; i++) rect(8, 8, 16, 16, 0, 0xFF112233u);
    want_rect(8, 8, 16, 16, 0xFFFFFFFFu);
    check("more samplers than SDL's heap holds");
    brr_destroy(r);
}

static void test_stencil(void)
{
    open_renderer();
    method(0x1D8C, 0xFFFFFF00u);
    method(0x1D94, 3);
    method(0x0328, 1);      /* STENCIL_TEST_ENABLE; always is the reset state */
    method(0x0334, 5);      /* STENCIL_FUNC_REF */
    method(0x0344, 0x1E01); /* STENCIL_OP_ZPASS: replace */
    method(0x0324, 0);      /* COLOR_MASK */
    rect(4, 4, 20, 20, 0, 0xFFFFFFFFu);
    method(0x0324, 0x01010101u);
    method(0x0344, 0x1E00); /* keep */
    method(0x0330, 0x0202); /* STENCIL_FUNC: equal */
    rect(0, 0, 32, 12, 0, 0xFF123456u);
    want_rect(4, 4, 20, 12, 0xFF123456u);
    check("stencil");
    CHECK((get32(LOCAL, ZETA_AT + (16 * W + 10) * 4) & 0xFF) == 5, "the stencil byte is %08X",
          get32(LOCAL, ZETA_AT + (16 * W + 10) * 4));
    brr_destroy(r);
}

static uint32_t mix(uint32_t src, uint32_t dst, double a)
{
    uint32_t v = 0;
    for (int s = 0; s < 32; s += 8) v |= (uint32_t)((src >> s & 0xFF) * a + (dst >> s & 0xFF) * (1 - a) + 0.5) << s;
    return v;
}

static void test_blending(void)
{
    const uint32_t back = 0x20406080u, src = 0x40FF8000u;
    open_renderer();
    method(0x0310, 1);           /* BLEND_ENABLE */
    method(0x0314, 0x03020302u); /* source alpha */
    method(0x0318, 0x03030303u); /* one minus source alpha */
    rect(0, 0, 8, 32, 0, src);
    want_rect(0, 0, 8, 32, mix(src, back, 0x40 / 255.0));
    method(0x031C, 0xC0000000u); /* BLEND_COLOR */
    method(0x0314, 0x80038003u); /* constant alpha */
    method(0x0318, 0x80048004u);
    rect(8, 0, 16, 32, 0, src);
    want_rect(8, 0, 16, 32, mix(src, back, 0xC0 / 255.0));
    method(0x0314, 0x00010001u);
    method(0x0318, 0x00010001u);
    method(0x0320, 0x800B800Bu); /* BLEND_EQUATION: destination minus source */
    rect(16, 0, 24, 32, 0, 0x10203040u);
    want_rect(16, 0, 24, 32, 0x10203040u);
    method(0x0310, 0);
    method(0x0324, 0x00010001u); /* COLOR_MASK: red and blue */
    rect(24, 0, 32, 32, 0, 0xFFEEDDCCu);
    want_rect(24, 0, 32, 32, 0x20EE60CCu);
    check_surface("blending and the colour mask", 0, 1);
    brr_destroy(r);
}

/* The scissor, the surface's clip and the viewport's rectangle each cut a draw. */
static void test_clipping(void)
{
    open_renderer();
    method(0x08C0, 3u | 20u << 16); /* SCISSOR_H: 3 to 23 */
    method(0x0204, 4u | 20u << 16); /* CLIP_V: 4 to 24 */
    method(0x0A00, 0u | 18u << 16); /* VIEWPORT_H: 0 to 18 */
    rect(-50, -50, 90, 90, 0, 0xFF00FF00u);
    want_rect(3, 4, 18, 24, 0xFF00FF00u);
    check("clipping");
    brr_destroy(r);
}

/* A viewport as games set it: clip space from -1 to 1 with y up. */
static void test_viewport(void)
{
    static const float scale[3] = {W / 2, -H / 2, 0.5f}, translate[3] = {W / 2, H / 2, 0.5f};
    open_renderer();
    for (uint32_t i = 0; i < 3; i++) {
        methodf(0x0A20 + 4 * i, translate[i]);
        methodf(0x0A30 + 4 * i, scale[i]);
    }
    rect(-0.5f, 1, 0.25f, 0.5f, 0, 0xFFABCDEFu);
    want_rect(W / 4, 0, W * 5 / 8, H / 4, 0xFFABCDEFu);
    check("viewport");
    brr_destroy(r);
}

/* Each winding against each culled face. */
static void test_culling(void)
{
    open_renderer();
    method(0x183C, 1); /* CULL_FACE_ENABLE */
    for (int i = 0; i < 12; i++) {
        const int clockwise = i & 1, front_cw = i >> 1 & 1, cull = i / 4; /* front, back, both */
        const int x = 8 * (i % 4), y = 8 * cull;
        method(0x1834, front_cw ? 0x900 : 0x901);
        method(0x1830, cull == 0 ? 0x404 : cull == 1 ? 0x405 : 0x408);
        /* rect() goes down, right and up: counter-clockwise as the picture is seen */
        if (clockwise) rect((float)(x + 6), (float)y, (float)x, (float)(y + 6), 0, 0xFFFFFFFFu);
        else rect((float)x, (float)y, (float)(x + 6), (float)(y + 6), 0, 0xFFFFFFFFu);
        const int front = clockwise == front_cw;
        if (cull < 2 && front == cull) want_rect(x, y, x + 6, y + 6, 0xFFFFFFFFu);
    }
    check("culling");
    brr_destroy(r);
}

/* Four targets with a mask each, then surface B alone, which takes the first output and the first mask. */
static void test_targets(void)
{
    static const uint32_t out[4] = {0xFF102030u, 0xFF201030u, 0xFF303030u, 0x10101010u};
    open_renderer();
    surface(0x1F, 2);
    clear(0x20406080u);
    use_fp(k_fp_mrt, 4);
    method(0x0370, 0xF0F0u); /* COLOR_MASK_MRT: B and D */
    rect(4, 4, 12, 12, 0, 0xFF102030u);
    for (uint32_t i = 0; i < 4; i++) {
        want_rect(4, 4, 12, 12, i == 2 ? 0x20406080u : out[i]);
        check_surface("four targets", i, 0);
    }
    method(0x0370, 0);
    method(0x0220, 2);
    rect(12, 12, 20, 20, 0, 0xFF102030u);
    want_rect(4, 4, 12, 12, out[1]);
    want_rect(12, 12, 20, 20, out[0]);
    check_surface("surface B alone", 1, 0);
    brr_destroy(r);
}

/* A colour array in a surface the RSX has drawn and not written back. */
static void test_drawn_vertices(void)
{
    open_renderer();
    method(0x0210, COLOR_AT + 0x10000u); /* COLOR0_OFFSET */
    clear(0x80402010u);
    surface(1, 2);
    clear(0x20406080u);
    rect(4, 4, 8, 8, 0, 0);
    array(3, UNORM8, 4, 4, 0, LOCAL, COLOR_AT + 0x10000u);
    draw_arrays(QUADS, 0, 4);
    want_rect(4, 4, 8, 8, 0x10804020u); /* the bytes in order are x, y, z, w: red, green, blue, alpha */
    check("vertices from a drawn surface");
    brr_destroy(r);
}

/* Window positions, through SHADER_WINDOW, in a float target. */
static void test_window_position(void)
{
    open_renderer();
    method(0x0208, 13u | 2u << 5 | 1u << 8); /* X32 float */
    use_fp(k_fp_wpos, 1);
    rect(0, 0, W, H, 0, 0);
    label();
    int bad = 0;
    for (uint32_t i = 0; i < W * H; i++) bad += get32(LOCAL, COLOR_AT + 4 * i) != bits((float)(i % W) + 0.5f);
    CHECK(!bad, "%d window positions are wrong; the second is %08X", bad, get32(LOCAL, COLOR_AT + 4));
    brr_destroy(r);
}

static uint32_t swizzle(uint32_t x, uint32_t y)
{
    uint32_t v = 0;
    for (int b = 0; b < 5; b++) v |= (x >> b & 1) << 2 * b | (y >> b & 1) << (2 * b + 1);
    return v;
}

/* A swizzled target, then one with two samples a pixel, which guest memory holds side by side. */
static void test_surface_types(void)
{
    open_renderer();
    method(0x0208, 8u | 2u << 5 | 2u << 8 | 5u << 16 | 5u << 24);
    clear(0x20406080u);
    rect(3, 5, 17, 9, 0, 0xFF010203u);
    want_rect(3, 5, 17, 9, 0xFF010203u);
    label();
    int bad = 0;
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) bad += get32(LOCAL, COLOR_AT + 4 * swizzle(x, y)) != want[y][x];
    CHECK(!bad, "%d pixels of a swizzled target are wrong", bad);
    brr_destroy(r);

    open_renderer();
    method(0x0200, 16u << 16);
    method(0x0208, 8u | 2u << 5 | 1u << 8 | 3u << 12);
    clear(0x20406080u);
    rect(3, 5, 10, 9, 0, 0xFF010203u);
    want_rect(6, 5, 20, 9, 0xFF010203u);
    check("a target with two samples a pixel");
    brr_destroy(r);
}

/* More vertices than one block holds: the draws before it must still find theirs. */
static void test_many_vertices(void)
{
    enum { N = 60000 };
    open_renderer();
    for (uint32_t d = 0; d < 6; d++) {
        const float x = (float)(5 * d);
        memset(g_mem[MAIN], 0, N * 12);
        static const float at[4][2] = {{0, 0}, {0, 9}, {4, 9}, {4, 0}};
        for (uint32_t i = 0; i < 4; i++) { /* the last four of them */
            put32(MAIN, (N - 4 + i) * 12, bits(x + at[i][0]));
            put32(MAIN, (N - 4 + i) * 12 + 4, bits(at[i][1]));
        }
        array(0, FLOAT, 3, 12, 0, MAIN, 0);
        colour(0xFF000040u + 0x10 * d);
        draw_arrays(QUADS, 0, N);
        want_rect(5 * (int)d, 0, 5 * (int)d + 4, 9, 0xFF000040u + 0x10 * d);
    }
    check("many vertices");
    rect(8, 12, 20, 24, 0, 0xFF00FF80u);
    array(0, FLOAT, 3, 12, 4, LOCAL, VERTS_AT);
    method(0x1FC0, 1); /* the four corners repeat */
    draw_arrays(QUADS, 0, 240000);
    want_rect(8, 12, 20, 24, 0xFF00FF80u);
    check("more vertices than a block holds");
    for (uint32_t i = 0; i < 60; i++) {
        colour(0xFF000000u + i);
        draw_arrays(QUADS, 0, 240000);
    }
    want_rect(8, 12, 20, 24, 0xFF00003Bu);
    check("more vertex memory than may wait for the GPU");
    brr_destroy(r);
}

/* Draws that can't be done leave the picture as it was, and the next one works. */
static void test_refused(void)
{
    open_renderer();
    rect(0, 0, 4, 4, 0, 0xFF111111u);
    want_rect(0, 0, 4, 4, 0xFF111111u);
    colour(0xFF222222u);
    method(0x1808, 0); /* an end without a begin */
    draw_arrays(QUADS, 0xFFFF00u, 256);                /* past mapped memory */
    array(0, FLOAT, 3, 255, 0, LOCAL, 0x7FFFFFFFu);    /* past every offset */
    draw_arrays(QUADS, 0xFFFF00u, 256);
    array(0, FLOAT, 3, 12, 0, LOCAL, VERTS_AT);
    method(0x181C, 0xFFFFFFF0u);
    method(0x1820, 0);
    method(0x1808, QUADS);
    method(0x1824, 255u << 24); /* indices past the end of the address space */
    method(0x1808, 0);
    put32(LOCAL, INDEX_AT, 0xFFFFFFFFu);
    method(0x181C, INDEX_AT);
    method(0x173C, 0xFFFFFFFFu);
    method(0x1808, QUADS);
    method(0x1824, 3u << 24); /* indices and a base index that wrap */
    method(0x1808, 0);
    method(0x173C, 0);
    draw_arrays(99, 0, 4); /* no such primitive */
    draw_arrays(QUADS, 0, 3);
    method(0x1808, QUADS);
    method(0x1808, 0); /* no vertices */
    method(0x1808, TRIANGLES);
    for (uint32_t i = 0; i < 0x20000u; i++) method(0x1814, 255u << 24); /* 32 million vertices */
    method(0x1808, 0);
    method(0x1808, TRIANGLES); /* more immediate vertices than are kept; the first three would show */
    for (uint32_t i = 0; i < 0x40002u; i++) {
        methodf(0x1880, i == 1 ? 20.0f : 0.0f);
        methodf(0x1884, i == 2 ? 20.0f : 0.0f);
    }
    method(0x1808, 0);
    method(0x08E4, 0); /* no fragment program */
    rect(0, 0, 32, 32, 0, 0xFF222222u);
    use_fp(k_fp_colour, 1);
    method(0x0208, 9u | 2u << 5 | 1u << 8); /* a B8 surface */
    rect(0, 0, 32, 32, 0, 0xFF222222u);
    surface(0x13, 2);
    method(0x0218, COLOR_AT); /* surface B in A's place */
    rect(0, 0, 32, 32, 0, 0xFF222222u);
    surface(1, 2);
    method(0x0A74, 1);
    method(0x03B0, 0x101000u); /* CONTROL0: float depth, in 24 bits */
    rect(0, 0, 32, 32, 0, 0xFF222222u);
    method(0x03B0, 0x100000u);
    method(0x0A74, 0);
    rect(20, 20, 24, 24, 0, 0xFF333333u);
    want_rect(20, 20, 24, 24, 0xFF333333u);
    check("refused draws");
    brr_destroy(r);
}

/* A capture holds the vertices, the indices and the fragment program a draw reads. */
static void test_capture(void)
{
    const char* path = "brr_draw_test.brrc";
    g_capture = path;
    open_renderer();
    g_capture = NULL;
    put32(LOCAL, INDEX_AT, 0u << 16 | 1u);
    put32(LOCAL, INDEX_AT + 4, 2u << 16 | 3u);
    vertex(VERTS_AT, 0, 0, 0, 0);
    vertex(VERTS_AT, 1, 0, 4, 0);
    vertex(VERTS_AT, 2, 4, 4, 0);
    vertex(VERTS_AT, 3, 4, 0, 0);
    array(0, FLOAT, 3, 12, 0, LOCAL, VERTS_AT);
    method(0x181C, INDEX_AT);
    method(0x1820, 1u << 4);
    method(0x1808, QUADS);
    method(0x1824, 3u << 24);
    method(0x1808, 0);
    brr_destroy(r);

    static const uint32_t need[3][2] = {{VERTS_AT, 48}, {INDEX_AT, 8}, {FP_AT, 16}};
    int seen[3] = {0};
    brr_capture_reader rd;
    brr_capture_record rec;
    CHECK(brr_capture_read_open(&rd, path) == 0, "no capture at %s", path);
    while (brr_capture_next(&rd, &rec) == 1)
        for (int i = 0; i < 3; i++)
            seen[i] |= rec.type == BRR_REC_MEMORY && rec.words[0] == LOCAL && rec.words[1] <= need[i][0] &&
                       rec.words[1] + rec.nbytes >= need[i][0] + need[i][1];
    brr_capture_read_close(&rd);
    remove(path);
    CHECK(seen[0] && seen[1] && seen[2], "the capture lacks vertices (%d), indices (%d) or the program (%d)", seen[0],
          seen[1], seen[2]);
}

int main(void)
{
    test_sources();
    test_restart();
    test_interpolation();
    test_constants();
    test_long_program();
    test_varyings();
    test_elements();
    test_mixed_sources();
    test_tiled_vertices();
    test_many_pipelines();
    test_dividers();
    test_depth();
    test_depth_range();
    test_depth_offset();
    test_points_and_lines();
    test_output_register();
    test_zero_colour();
    test_changes_between_batches();
    test_long_inline();
    test_smaller_than_before();
    test_window_offset();
    test_half_blend_constant();
    test_stencil();
    test_blending();
    test_clipping();
    test_viewport();
    test_culling();
    test_targets();
    test_drawn_vertices();
    test_window_position();
    test_surface_types();
    test_textures();
    test_many_vertices();
    test_refused();
    test_capture();
    if (g_failures) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("all drawing checks passed\n");
    return 0;
}
