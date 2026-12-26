/* SPDX-License-Identifier: MPL-2.0 */
/*
 * brr_scenes: writes the synthetic test scenes as captures, with no game and no ps3recomp.
 *
 *   brr_scenes OUT_DIR [--golden GOLDEN_DIR]
 *
 * Each scene is a short RSX method stream written by hand. With --golden, each scene's expected frame is written
 * too, worked out from the scene's own numbers rather than drawn by the renderer; tests/golden holds those images.
 */
#include "brr/capture.h"
#include "brr/rsx_raw_hooks.h"
#include "image.h"
#include "rsx_tiling.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* NV4097 methods (envytools rnndb names; the numbers match ps3recomp's rsx_dispatch.c). */
#define DMA_COLOR1       0x018C
#define DMA_COLOR0       0x0194
#define CLIP_H           0x0200
#define CLIP_V           0x0204
#define SURFACE_FORMAT   0x0208
#define COLOR0_PITCH     0x020C
#define COLOR0_OFFSET    0x0210
#define COLOR1_OFFSET    0x0218
#define COLOR1_PITCH     0x021C
#define COLOR_TARGET     0x0220
#define SCISSOR_H        0x08C0
#define SCISSOR_V        0x08C4
#define COLOR_CLEAR      0x1D90
#define CLEAR_SURFACE    0x1D94

#define DMA_LOCAL        0xFEED0000u
#define FMT_A8R8G8B8     0x148u   /* colour A8R8G8B8 (8), depth Z24S8 (2), linear */
#define AA_SQUARE_4      (4u << 12)

#define W 1280u
#define H 720u
#define PITCH (W * 4u)

typedef struct scene {
    brr_capture* c;
    uint8_t* expect; /* RGBA8, ew x eh */
    uint32_t ew, eh;
} scene;

static void method(scene* s, uint32_t m, uint32_t arg)
{
    const uint32_t w[2] = {m, arg};
    brr_capture_write(s->c, BRR_REC_METHOD, w, 2, NULL, 0);
}

static void display(scene* s, uint32_t id, uint32_t offset, uint32_t pitch, uint32_t w, uint32_t h)
{
    const uint32_t words[6] = {id, 0, offset, pitch, w, h};
    brr_capture_write(s->c, BRR_REC_DISPLAY_BUFFER, words, 6, NULL, 0);
}

static void flip(scene* s, uint32_t id)
{
    const uint32_t zero = 0;
    brr_capture_write(s->c, BRR_REC_FLIP, &id, 1, NULL, 0);
    brr_capture_write(s->c, BRR_REC_IDLE, &zero, 1, NULL, 0);
}

static void surface(scene* s, uint32_t fmt, uint32_t offset, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    method(s, SURFACE_FORMAT, fmt);
    method(s, DMA_COLOR0, DMA_LOCAL);
    method(s, COLOR0_OFFSET, offset);
    method(s, COLOR0_PITCH, PITCH);
    method(s, COLOR_TARGET, 1);
    method(s, CLIP_H, x | (w << 16));
    method(s, CLIP_V, y | (h << 16));
}

static void scissor(scene* s, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    method(s, SCISSOR_H, x | (w << 16));
    method(s, SCISSOR_V, y | (h << 16));
}

static void clear(scene* s, uint32_t argb)
{
    method(s, COLOR_CLEAR, argb);
    method(s, CLEAR_SURFACE, 0xF0);
}

/* The expected frame: RGB from A8R8G8B8, alpha 255 (the display ignores it). */
static void expect_rect(scene* s, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t argb)
{
    for (uint32_t j = y; j < y + h && j < s->eh; j++)
        for (uint32_t i = x; i < x + w && i < s->ew; i++) {
            uint8_t* p = s->expect + ((size_t)j * s->ew + i) * 4;
            p[0] = (uint8_t)(argb >> 16);
            p[1] = (uint8_t)(argb >> 8);
            p[2] = (uint8_t)argb;
            p[3] = 255;
        }
}

/* ---- the scenes ---------------------------------------------------------------------------------------------- */

/* One full-surface clear, flipped. The colour is ps3recomp's host clear colour. */
static void scene_clear(scene* s)
{
    display(s, 0, 0, PITCH, W, H);
    surface(s, FMT_A8R8G8B8, 0, 0, 0, W, H);
    clear(s, 0xFF101830u);
    flip(s, 0);
    expect_rect(s, 0, 0, W, H, 0xFF101830u);
}

/* A clear bounded by the scissor. */
static void scene_clear_scissor(scene* s)
{
    display(s, 0, 0, PITCH, W, H);
    surface(s, FMT_A8R8G8B8, 0, 0, 0, W, H);
    clear(s, 0xFF202020u);
    scissor(s, 100, 50, 300, 200);
    clear(s, 0xFFE08020u);
    flip(s, 0);
    expect_rect(s, 0, 0, W, H, 0xFF202020u);
    expect_rect(s, 100, 50, 300, 200, 0xFFE08020u);
}

/* A clear bounded by a surface clip that starts away from the origin. */
static void scene_clear_clip(scene* s)
{
    display(s, 0, 0, PITCH, W, H);
    surface(s, FMT_A8R8G8B8, 0, 0, 0, W, H);
    clear(s, 0xFF000040u);
    method(s, CLIP_H, 320u | (640u << 16));
    method(s, CLIP_V, 180u | (360u << 16));
    clear(s, 0xFF40C040u);
    flip(s, 0);
    expect_rect(s, 0, 0, W, H, 0xFF000040u);
    expect_rect(s, 320, 180, 640, 360, 0xFF40C040u);
}

/* Two display buffers, one frame into each; the second flip is the one shown. */
static void scene_double_buffer(scene* s)
{
    display(s, 0, 0, PITCH, W, H);
    display(s, 1, 0x00400000u, PITCH, W, H);
    surface(s, FMT_A8R8G8B8, 0, 0, 0, W, H);
    clear(s, 0xFFC02020u);
    flip(s, 0);
    surface(s, FMT_A8R8G8B8, 0x00400000u, 0, 0, W, H);
    clear(s, 0xFF2040C0u);
    flip(s, 1);
    expect_rect(s, 0, 0, W, H, 0xFF2040C0u);
}

/* MRT1 (COLOR_TARGET 0x13): one clear reaches both targets. The display shows the second. */
static void scene_mrt_clear(scene* s)
{
    display(s, 0, 0x00400000u, PITCH, W, H);
    surface(s, FMT_A8R8G8B8, 0, 0, 0, W, H);
    method(s, DMA_COLOR1, DMA_LOCAL);
    method(s, COLOR1_OFFSET, 0x00400000u);
    method(s, COLOR1_PITCH, PITCH);
    method(s, COLOR_TARGET, 0x13);
    clear(s, 0xFF8040C0u);
    flip(s, 0);
    expect_rect(s, 0, 0, W, H, 0xFF8040C0u);
}

/* A 2x2 antialiased surface is held at its sample resolution, and the scissor (in pixels) scales with it. */
static void scene_aa_scissor(scene* s)
{
    display(s, 0, 0, PITCH, W, H);
    surface(s, FMT_A8R8G8B8 | AA_SQUARE_4, 0, 0, 0, W / 2, H / 2);
    clear(s, 0xFF303030u);
    scissor(s, 10, 10, 100, 50);
    clear(s, 0xFF20A0E0u);
    flip(s, 0);
    expect_rect(s, 0, 0, W, H, 0xFF303030u);
    expect_rect(s, 20, 20, 200, 100, 0xFF20A0E0u);
}

/* A display buffer the GPU never drew: the frame comes from guest memory, A8R8G8B8 big-endian. */
static void scene_cpu_display(scene* s)
{
    /* The pitch is wider than a row, and the padding is white: a reader that ignores the pitch shows it. */
    const uint32_t w = 64, h = 32, pitch = 320, offset = 0x00800000u;
    uint8_t* bytes = (uint8_t*)malloc((size_t)pitch * h);
    if (!bytes) return;
    memset(bytes, 0xFF, (size_t)pitch * h);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint8_t* p = bytes + y * pitch + x * 4;
            const uint32_t argb = 0xFF000080u | ((x * 4u) << 16) | ((y * 8u) << 8);
            p[0] = (uint8_t)(argb >> 24);
            p[1] = (uint8_t)(argb >> 16);
            p[2] = (uint8_t)(argb >> 8);
            p[3] = (uint8_t)argb;
            expect_rect(s, x, y, 1, 1, argb);
        }
    const uint32_t where[2] = {0, offset};
    brr_capture_write(s->c, BRR_REC_MEMORY, where, 2, bytes, pitch * h);
    free(bytes);
    display(s, 0, offset, pitch, w, h);
    flip(s, 0);
}

/* An NV0039 copy into rows 8-23 of the display buffer, which no target holds, recorded as the renderer records it: the
 * whole display buffer was read earlier (black), then the copy's source and destination rows before it writes, then
 * the methods. Replay makes the copy, and the display, read whole, shows it: replay memory keeps one copy of each
 * byte, not one per record. The source rows are 16 bytes longer than the destination's and read from x = 2, so a copy
 * that ignores the pitches or the offset shows the wrong colours. */
static void scene_m2mf_display(scene* s)
{
    const uint32_t w = 64, h = 32, y0 = 8, rows = 16, in = 0x00100000u, pin = 272, out = 0x00200000u, pout = w * 4;
    uint8_t* src = (uint8_t*)malloc((size_t)pin * rows);
    uint8_t* black = (uint8_t*)calloc((size_t)pout * h, 1);
    if (!src || !black) {
        free(src);
        free(black);
        return;
    }
    expect_rect(s, 0, 0, w, h, 0xFF000000u);
    for (uint32_t y = 0; y < rows; y++)
        for (uint32_t x = 0; x < pin / 4; x++) {
            const uint32_t argb = 0xFF000000u | ((x * 3u) << 16) | ((y * 7u) << 8) | 0x40u;
            uint8_t* p = src + y * pin + x * 4;
            p[0] = (uint8_t)(argb >> 24);
            p[1] = (uint8_t)(argb >> 16);
            p[2] = (uint8_t)(argb >> 8);
            p[3] = (uint8_t)argb;
            if (x >= 2 && x - 2 < w) expect_rect(s, x - 2, y0 + y, 1, 1, argb);
        }
    const uint32_t where_disp[2] = {0, out}, where_in[2] = {0, in}, where_out[2] = {0, out + y0 * pout};
    brr_capture_write(s->c, BRR_REC_MEMORY, where_disp, 2, black, pout * h);
    brr_capture_write(s->c, BRR_REC_MEMORY, where_in, 2, src, pin * rows);
    brr_capture_write(s->c, BRR_REC_MEMORY, where_out, 2, black, pout * rows);
    free(src);
    free(black);
    const uint32_t nv0039 = 1u << 13; /* libgcm's subchannel for NV0039 */
    method(s, nv0039 | 0x0184, DMA_LOCAL);
    method(s, nv0039 | 0x0188, DMA_LOCAL);
    method(s, nv0039 | 0x030C, in + 8);
    method(s, nv0039 | 0x0310, out + y0 * pout);
    method(s, nv0039 | 0x0314, pin);
    method(s, nv0039 | 0x0318, pout);
    method(s, nv0039 | 0x031C, pout);
    method(s, nv0039 | 0x0320, rows);
    method(s, nv0039 | 0x0324, 0x101);
    method(s, nv0039 | 0x0328, 0);
    display(s, 0, out, pout, w, h);
    flip(s, 0);
}

/* An A8R8G8B8 colour target in main memory. */
static void main_surface(scene* s, uint32_t offset, uint32_t pitch, uint32_t w, uint32_t h)
{
    method(s, SURFACE_FORMAT, FMT_A8R8G8B8);
    method(s, DMA_COLOR0, DMA_LOCAL | RSX_RAW_LOCATION_MAIN);
    method(s, COLOR0_OFFSET, offset);
    method(s, COLOR0_PITCH, pitch);
    method(s, COLOR_TARGET, 1);
    method(s, CLIP_H, w << 16);
    method(s, CLIP_V, h << 16);
}

/* A colour target over a tile in main memory, 64x80 with rows 2048 bytes apart: the tile is recorded, then the tile's
 * bytes with the target's pixels at their places under it (ps3recomp's formula, rsx_tiling.h), then a clear across
 * the end of the first band of 64 rows. Replay takes the tile, loads the target through it, and the flip shows the
 * pixels in order with the clear over them; one that ignores the tile shows them scrambled. */
static void scene_tiled_target(scene* s)
{
    const uint32_t w = 64, h = 80, pitch = 2048, off = 0x00100000u, size = 0x40000u, bank = 1;
    const rsx_tile t = {off, size, pitch, bank};
    uint8_t* mem = (uint8_t*)calloc(size, 1);
    if (!mem) return;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            const uint32_t argb = 0xFF000000u | ((x * 4u) << 16) | ((y * 3u) << 8) | 0x80u;
            for (uint32_t i = 0; i < 4; i++)
                mem[rsx_tile_address(&t, off + y * pitch + x * 4 + i) - off] = (uint8_t)(argb >> (24 - 8 * i));
            expect_rect(s, x, y, 1, 1, argb);
        }
    const uint32_t tile[6] = {0, RSX_RAW_LOCATION_MAIN, off, size, pitch, bank};
    const uint32_t where[2] = {RSX_RAW_LOCATION_MAIN, off};
    brr_capture_write(s->c, BRR_REC_TILE, tile, 6, NULL, 0);
    brr_capture_write(s->c, BRR_REC_MEMORY, where, 2, mem, size);
    free(mem);
    main_surface(s, off, pitch, w, h);
    scissor(s, 8, 60, 16, 10);
    clear(s, 0xFF2040C0u);
    expect_rect(s, 8, 60, 16, 10, 0xFF2040C0u);
    const uint32_t disp[6] = {0, RSX_RAW_LOCATION_MAIN, off, pitch, w, h};
    brr_capture_write(s->c, BRR_REC_DISPLAY_BUFFER, disp, 6, NULL, 0);
    flip(s, 0);
}

/* A linear target cleared red, then a tile bound over it, recorded where it was taken, then the game's green in that
 * memory, read when the target is next bound, and a blue clear: the frame is green with the blue over it. The red
 * went back to memory when the tile was taken, before the green; replay that took the tile at the next method instead
 * would put the red back over the green. Green fills the tile, so where its bytes lie doesn't matter. */
static void scene_tile_after_draw(scene* s)
{
    const uint32_t w = 64, h = 80, pitch = 2048, off = 0x00100000u, size = 0x40000u;
    uint8_t* mem = (uint8_t*)calloc(size, 1);
    if (!mem) return;
    const uint32_t where[2] = {RSX_RAW_LOCATION_MAIN, off};
    brr_capture_write(s->c, BRR_REC_MEMORY, where, 2, mem, size);
    main_surface(s, off, pitch, w, h);
    scissor(s, 0, 0, w, h);
    clear(s, 0xFFFF0000u);
    const uint32_t tile[6] = {0, RSX_RAW_LOCATION_MAIN, off, size, pitch, 1};
    brr_capture_write(s->c, BRR_REC_TILE, tile, 6, NULL, 0);
    for (uint32_t i = 0; i < size; i++) mem[i] = (i & 1u) ? 0x00 : 0xFF; /* A8R8G8B8 FF00FF00 */
    brr_capture_write(s->c, BRR_REC_MEMORY, where, 2, mem, size);
    free(mem);
    main_surface(s, off, pitch, w, h);
    scissor(s, 8, 8, 16, 16);
    clear(s, 0xFF0000FFu);
    expect_rect(s, 0, 0, w, h, 0xFF00FF00u);
    expect_rect(s, 8, 8, 16, 16, 0xFF0000FFu);
    const uint32_t disp[6] = {0, RSX_RAW_LOCATION_MAIN, off, pitch, w, h};
    brr_capture_write(s->c, BRR_REC_DISPLAY_BUFFER, disp, 6, NULL, 0);
    flip(s, 0);
}

/* A display pitch so large that pitch * (rows - 1) wraps in 32 bits: the frame must come out black, not read past the
 * four bytes the capture holds. */
static void scene_bad_pitch(scene* s)
{
    const uint32_t where[2] = {0, 0}, px = 0xFFFFFFFFu;
    brr_capture_write(s->c, BRR_REC_MEMORY, where, 2, &px, 4);
    display(s, 0, 0, 0x80000000u, 1, 3);
    flip(s, 0);
}

/* A flip taken, then a walker CPU copy into the flipped target before any other hook: the frame is the target as it
 * was at the flip. Replay takes the flip where it was recorded, not at the copy. */
static void scene_flip_then_write(scene* s)
{
    const uint32_t w = 64, h = 32, pitch = w * 4, blue = 0xFF0000FFu;
    display(s, 0, 0, pitch, w, h);
    surface(s, FMT_A8R8G8B8, 0, 0, 0, w, h);
    method(s, COLOR0_PITCH, pitch);
    clear(s, blue);
    const uint32_t id = 0;
    brr_capture_write(s->c, BRR_REC_FLIP, &id, 1, NULL, 0);
    uint8_t green[64 * 4];
    for (uint32_t i = 0; i < w; i++) {
        green[i * 4] = 0xFF;
        green[i * 4 + 1] = 0x00;
        green[i * 4 + 2] = 0xFF;
        green[i * 4 + 3] = 0x00;
    }
    const uint32_t where[2] = {0, 16 * pitch};
    brr_capture_write(s->c, BRR_REC_MEMORY, where, 2, green, sizeof green);
    const uint32_t wrote[5] = {0, 16 * pitch, pitch, pitch, 1};
    brr_capture_write(s->c, BRR_REC_GUEST_WROTE, wrote, 5, NULL, 0);
    expect_rect(s, 0, 0, w, h, blue);
}

/* A MEMORY record claiming 0xFFFFFFFD bytes, whose padded size wraps to 0 in 32 bits, and then the file ends: the
 * reader must call the file cut short. Written by hand, since the writer would write the bytes. */
static int write_bad_record(const char* path)
{
    const uint32_t words[] = {BRR_CAPTURE_MAGIC, BRR_CAPTURE_VERSION, BRR_REC_MEMORY, 2, 0xFFFFFFFDu, 0, 0};
    FILE* f = fopen(path, "wb");
    if (!f) return 1;
    const int bad = fwrite(words, sizeof words, 1, f) != 1;
    return fclose(f) != 0 || bad;
}

/* A memory record past the end of RSX local memory, which replay must refuse rather than allocate memory up to it. */
static int write_far_record(const char* path)
{
    const uint32_t words[] = {BRR_CAPTURE_MAGIC, BRR_CAPTURE_VERSION, BRR_REC_MEMORY, 2, 4,
                              0,                 0xFFFFFFFCu,         0x11223344u};
    FILE* f = fopen(path, "wb");
    if (!f) return 1;
    const int bad = fwrite(words, sizeof words, 1, f) != 1;
    return fclose(f) != 0 || bad;
}

/* ---- program captures for the shader dump (BRR_SHADER_DUMP), with no golden image --------------------------- */

#define VP_UPLOAD_INST    0x0B80
#define VP_UPLOAD_FROM_ID 0x1E9C
#define VP_START_FROM_ID  0x1EA0
#define SHADER_PROGRAM    0x08E4
#define BEGIN_END         0x1808
#define FP_AT             0x00100000u /* local */

/* Slots `n` of four words each at slot `at` of the transform program store. */
static void vp_upload(scene* s, uint32_t at, const uint32_t (*w)[4], uint32_t n)
{
    method(s, VP_UPLOAD_FROM_ID, at);
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t k = 0; k < 4; k++) method(s, VP_UPLOAD_INST + 16 * i + 4 * k, w[i][k]);
}

static void draw(scene* s)
{
    method(s, BEGIN_END, 5);
    method(s, BEGIN_END, 0);
}

/* A fragment program slot as it lies in guest memory: each word's 16-bit halves swapped, each half big-endian. */
static void fp_slot(uint8_t* b, const uint32_t w[4])
{
    for (int k = 0; k < 4; k++, b += 4)
        b[0] = (uint8_t)(w[k] >> 8), b[1] = (uint8_t)w[k], b[2] = (uint8_t)(w[k] >> 24), b[3] = (uint8_t)(w[k] >> 16);
}

/* The words below are checked by brr_program_test (test_scene_words), which decodes them. */
static const uint32_t k_vp_rcp[2][4] = {
    {0x001f9c6cu, 0x1000000du, 0x8486c343u, 0x623e0004u}, /* sca RCP R0+o[1], R4.xxxx: real-RSX words, RPCS3 #19778 */
    {0, 0, 0, 1},                                         /* END */
};

/* A VP at slot 10 and an FP with an inline constant, drawn; then the same VP at slot 300, not printed again. */
static void ucode_dump(scene* s)
{
    static const uint32_t fp[2][4] = {
        {0x01001E01u, 0x1C9DC802u, 0, 0},           /* MOVR R0, k0 with END */
        {0x3F000000u, 0x3E800000u, 0x3F800000u, 0}, /* k0 = (0.5, 0.25, 1, 0) */
    };
    uint8_t mem[256] = {0}; /* the dump's first window */
    fp_slot(mem, fp[0]);
    fp_slot(mem + 16, fp[1]);
    const uint32_t where[2] = {0, FP_AT};
    vp_upload(s, 10, k_vp_rcp, 2);
    method(s, VP_START_FROM_ID, 10);
    brr_capture_write(s->c, BRR_REC_MEMORY, where, 2, mem, sizeof mem);
    method(s, SHADER_PROGRAM, FP_AT | 1);
    draw(s);
    vp_upload(s, 300, k_vp_rcp, 2);
    method(s, VP_START_FROM_ID, 300);
    draw(s);
    display(s, 0, 0, PITCH, 64, 32);
    surface(s, FMT_A8R8G8B8, 0, 0, 0, 64, 32);
    clear(s, 0xFF101830u);
    flip(s, 0);
}

/* An FP near the end of local memory, with nothing recorded there. */
static void ucode_far(scene* s)
{
    method(s, SHADER_PROGRAM, 0x0FFFFFF0u | 1);
    draw(s);
}

/* An FP of 8193 MOVR R0, R1 slots, none with END: one more than the slot limit. */
static void ucode_noend(scene* s)
{
    static const uint32_t mov[4] = {0x01001E00u, 0x1C9DC804u, 0, 0};
    const uint32_t n = 8193, where[2] = {0, FP_AT};
    uint8_t* mem = (uint8_t*)malloc((size_t)n * 16);
    if (!mem) return;
    for (uint32_t i = 0; i < n; i++) fp_slot(mem + 16 * i, mov);
    brr_capture_write(s->c, BRR_REC_MEMORY, where, 2, mem, n * 16);
    free(mem);
    method(s, SHADER_PROGRAM, FP_AT | 1);
    draw(s);
}

/* VP_START_FROM_ID past the 544-slot store. */
static void ucode_start(scene* s)
{
    method(s, VP_START_FROM_ID, 0x3FF);
    draw(s);
}

/* A VP whose first slot is BRI to slot 700 = 512 + 23 * 8 + 4, past the store: scalar op 9 under TR, target bit 9
 * in D0.23, bits 3-8 in D2 0-5 and bits 0-2 in D3 29-31. With it, an FP whose IF ends at dword 0x15, not a slot
 * boundary, so both stages refuse the same draw for the same reason. */
static void ucode_target(scene* s)
{
    static const uint32_t bri[1][4] = {{0x00801C00u, 0x48000000u, 23, 4u << 29}};
    static const uint32_t fp[2][4] = {
        {0x42400000u, 0x00100000u, 0x80000008u, 0x15u}, /* IF GT.x, else at slot 2, end at dword 0x15 */
        {0x01001E01u, 0x1C9DC804u, 0, 0},               /* MOVR R0, R1 with END */
    };
    uint8_t mem[256] = {0}; /* the dump's first window */
    fp_slot(mem, fp[0]);
    fp_slot(mem + 16, fp[1]);
    const uint32_t where[2] = {0, FP_AT};
    vp_upload(s, 0, bri, 1);
    method(s, VP_START_FROM_ID, 0);
    brr_capture_write(s->c, BRR_REC_MEMORY, where, 2, mem, sizeof mem);
    method(s, SHADER_PROGRAM, FP_AT | 1);
    draw(s);
}

/* Two rectangles through the shaders. The first comes from arrays and 16-bit indices in guest memory, in reverse; the
 * second is an INLINE_ARRAY stream. The viewport has y up, as games set it. */
static void scene_draw(scene* s)
{
    /* o[HPOS] = v[0]; o[COL0] = v[3] */
    static const uint32_t vp[2][4] = {
        {0x401F9C6Cu, 0x0040000Du, 0x8106C083u, 0x6041FF80u},
        {0x401F9C6Cu, 0x0040030Du, 0x8106C083u, 0x6041FF85u},
    };
    static const uint32_t fp[4] = {0x01003E01u, 0x1C9DC801u, 0, 0}; /* R0 = COL0 */
    static const float viewport[8] = {W / 2, H / 2, 0.5f, 0, W / 2, -(float)H / 2, 0.5f, 0};
    static const float corner[2][4][2] = {{{-0.5f, 0.5f}, {-0.5f, -0.5f}, {0, -0.5f}, {0, 0.5f}},
                                          {{0.25f, 0.75f}, {0.25f, 0.25f}, {0.5f, 0.25f}, {0.5f, 0.75f}}};
    static const uint32_t colour[2] = {0xFF3060C0u, 0xFFE0A020u};
    uint8_t mem[512] = {0}; /* the program, then 4 vertices at 256 and the indices at 304 */
    uint32_t stream[2][12];
    const uint32_t where[2] = {0, FP_AT};
    for (uint32_t r = 0; r < 2; r++)
        for (uint32_t i = 0; i < 4; i++) {
            memcpy(&stream[r][3 * i], corner[r][i], 8);
            stream[r][3 * i + 2] = colour[r] << 8 | colour[r] >> 24; /* the bytes are red, green, blue, alpha */
        }
    fp_slot(mem, fp);
    for (uint32_t i = 0; i < 12; i++)
        for (uint32_t k = 0; k < 4; k++) mem[256 + 4 * i + k] = (uint8_t)(stream[0][i] >> (24 - 8 * k));
    for (uint32_t i = 0; i < 4; i++) mem[304 + 2 * i + 1] = (uint8_t)(13 - i);
    brr_capture_write(s->c, BRR_REC_MEMORY, where, 2, mem, sizeof mem);

    display(s, 0, 0x00400000u, PITCH, W, H);
    surface(s, FMT_A8R8G8B8, 0x00400000u, 0, 0, W, H);
    clear(s, 0xFF101830u);
    vp_upload(s, 0, vp, 2);
    method(s, VP_START_FROM_ID, 0);
    method(s, SHADER_PROGRAM, FP_AT | 1);
    method(s, 0x1D60, 0x40); /* SHADER_CONTROL: the output is R0 */
    for (uint32_t i = 0; i < 8; i++) { /* VIEWPORT_TRANSLATE, then VIEWPORT_SCALE */
        uint32_t bits;
        memcpy(&bits, &viewport[i], 4);
        method(s, 0x0A20 + 4 * i, bits);
    }
    method(s, 0x1680, FP_AT + 256 - 10 * 12);     /* VERTEX_DATA_ARRAY_OFFSET: element 10 is the first corner */
    method(s, 0x1740, 2 | 2 << 4 | 12 << 8);      /* VERTEX_DATA_ARRAY_FORMAT: 2 floats, stride 12 */
    method(s, 0x168C, FP_AT + 256 - 10 * 12 + 8); /* attribute 3 */
    method(s, 0x174C, 4 | 4 << 4 | 12 << 8);      /* 4 normalised bytes */
    method(s, 0x173C, 0);                         /* VERTEX_DATA_BASE_INDEX */
    method(s, 0x181C, FP_AT + 304);               /* INDEX_ARRAY_ADDRESS */
    method(s, 0x1820, 1 << 4);                    /* INDEX_ARRAY_DMA: local memory, 16 bits */
    method(s, BEGIN_END, 8);                      /* quads */
    method(s, 0x1824, 3u << 24);                  /* DRAW_INDEX_ARRAY: 4 from 0 */
    method(s, BEGIN_END, 0);
    method(s, BEGIN_END, 8);
    for (uint32_t i = 0; i < 12; i++) method(s, 0x1818, stream[1][i]); /* INLINE_ARRAY */
    method(s, BEGIN_END, 0);
    flip(s, 0);
    expect_rect(s, 0, 0, W, H, 0xFF101830u);
    expect_rect(s, 320, 180, 320, 360, colour[0]);
    expect_rect(s, 800, 90, 160, 180, colour[1]);
}

typedef struct scene_def {
    const char* name;
    void (*write)(scene*);
    uint32_t w, h;
} scene_def;

static const scene_def k_scenes[] = {
    {"clear", scene_clear, W, H},
    {"clear_scissor", scene_clear_scissor, W, H},
    {"clear_clip", scene_clear_clip, W, H},
    {"double_buffer", scene_double_buffer, W, H},
    {"mrt_clear", scene_mrt_clear, W, H},
    {"aa_scissor", scene_aa_scissor, W, H},
    {"cpu_display", scene_cpu_display, 64, 32},
    {"bad_pitch", scene_bad_pitch, 1, 3},
    {"flip_then_write", scene_flip_then_write, 64, 32},
    {"m2mf_display", scene_m2mf_display, 64, 32},
    {"tiled_target", scene_tiled_target, 64, 80},
    {"tile_after_draw", scene_tile_after_draw, 64, 80},
    {"draw", scene_draw, W, H},
};

static const scene_def k_ucode[] = {
    {"ucode_dump", ucode_dump, 0, 0},   {"ucode_far", ucode_far, 0, 0},       {"ucode_noend", ucode_noend, 0, 0},
    {"ucode_start", ucode_start, 0, 0}, {"ucode_target", ucode_target, 0, 0},
};

int main(int argc, char** argv)
{
    const char* out = argc > 1 ? argv[1] : NULL;
    const char* golden = (argc > 3 && !strcmp(argv[2], "--golden")) ? argv[3] : NULL;
    if (!out || (argc > 2 && !golden)) {
        fprintf(stderr, "usage: brr_scenes OUT_DIR [--golden GOLDEN_DIR]\n");
        return 2;
    }
    SDL_CreateDirectory(out);
    if (golden) SDL_CreateDirectory(golden);
    int rc = 0;
    for (size_t i = 0; i < SDL_arraysize(k_scenes); i++) {
        const scene_def* d = &k_scenes[i];
        char path[1024];
        snprintf(path, sizeof path, "%s/%s.brrc", out, d->name);
        scene s;
        s.c = brr_capture_open(path);
        s.ew = d->w;
        s.eh = d->h;
        s.expect = (uint8_t*)calloc((size_t)d->w * d->h, 4);
        if (!s.c || !s.expect) {
            fprintf(stderr, "[scenes] cannot write %s\n", path);
            rc = 1;
        } else {
            d->write(&s);
            if (golden) {
                snprintf(path, sizeof path, "%s/%s.png", golden, d->name);
                if (img_write_png(path, d->w, d->h, s.expect) != 0) rc = 1;
            }
        }
        brr_capture_close(s.c);
        free(s.expect);
    }
    char bad[1024];
    snprintf(bad, sizeof bad, "%s/bad_record.brrc", out);
    if (write_bad_record(bad) != 0) rc = 1;
    snprintf(bad, sizeof bad, "%s/far_record.brrc", out);
    if (write_far_record(bad) != 0) rc = 1;
    for (size_t i = 0; i < SDL_arraysize(k_ucode); i++) {
        snprintf(bad, sizeof bad, "%s/%s.brrc", out, k_ucode[i].name);
        scene s = {brr_capture_open(bad), NULL, 0, 0};
        if (!s.c) {
            fprintf(stderr, "[scenes] cannot write %s\n", bad);
            rc = 1;
        } else {
            k_ucode[i].write(&s);
        }
        brr_capture_close(s.c);
    }
    printf("[scenes] %zu scene(s) written to %s\n", SDL_arraysize(k_scenes), out);
    return rc;
}
