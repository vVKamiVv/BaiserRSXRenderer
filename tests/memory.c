/* SPDX-License-Identifier: MPL-2.0 */
/*
 * brr_memory_test: render targets and guest memory, with guest memory in this process and no game.
 *
 * Checks loading a new target from guest memory, each colour format's layout there, write-back at a label and before
 * the walker's CPU copies, the walker's own writes, game writes found by comparing memory or by a page-write watch,
 * a surface of another format over a target, and a display buffer that only guest memory holds. Expected bytes come
 * from each case's own numbers.
 */
#include "brr/brr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MEM_SIZE 0x100000u
#define LOCAL RSX_RAW_LOCATION_LOCAL
#define MAIN  RSX_RAW_LOCATION_MAIN

static uint8_t g_mem[2][MEM_SIZE];
static int g_watch_clean; /* what the test watch answers */
static int g_watch_calls;
static int g_failures;

#define CHECK(cond, ...)                                       \
    do {                                                       \
        if (!(cond)) {                                         \
            g_failures++;                                      \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                      \
            fputc('\n', stderr);                               \
        }                                                      \
    } while (0)

static uint8_t* guest(void* user, uint32_t loc, uint32_t off, uint32_t size)
{
    (void)user;
    return loc <= MAIN && (uint64_t)off + size <= MEM_SIZE ? g_mem[loc] + off : NULL;
}

static uint64_t watch(void* user, uint32_t loc, uint32_t off, uint32_t size)
{
    (void)user, (void)loc, (void)off, (void)size;
    g_watch_calls++;
    return 1;
}

static int clean_since(void* user, uint32_t loc, uint32_t off, uint32_t size, uint64_t epoch)
{
    (void)user, (void)loc, (void)off, (void)size, (void)epoch;
    return g_watch_clean;
}

/* watch: 0 none, 1 a watch that says nothing was written, 2 one that says everything was. */
static brr* make(int watch_mode)
{
    brr_desc d;
    memset(&d, 0, sizeof d);
    d.headless = 1;
    d.guest = guest;
    if (watch_mode) {
        d.watch = watch;
        d.clean_since = clean_since;
    }
    g_watch_clean = watch_mode == 1;
    g_watch_calls = 0;
    brr* r = brr_create(&d);
    if (!r) {
        fprintf(stderr, "no renderer\n");
        exit(1);
    }
    return r;
}

static void method(brr* r, uint32_t m, uint32_t arg) { brr_hooks(r)->method(brr_hooks(r)->user, m, arg); }

static void scissor(brr* r, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    method(r, 0x08C0, x | (w << 16));
    method(r, 0x08C4, y | (h << 16));
}

/* Colour target 0 only; SURFACE_FORMAT colour `fmt`, depth Z24S8, linear. */
static void surface(brr* r, uint32_t fmt, uint32_t loc, uint32_t off, uint32_t pitch, uint32_t w, uint32_t h)
{
    method(r, 0x0194, 0xFEED0000u | loc); /* DMA_COLOR0 */
    method(r, 0x0210, off);               /* COLOR0_OFFSET */
    method(r, 0x020C, pitch);             /* COLOR0_PITCH */
    method(r, 0x0220, 1);                 /* COLOR_TARGET */
    method(r, 0x0200, w << 16);           /* CLIP_H */
    method(r, 0x0204, h << 16);           /* CLIP_V */
    method(r, 0x0208, fmt | (2u << 5) | (1u << 8));
    scissor(r, 0, 0, 4095, 4095);
}

static void clear(brr* r, uint32_t raw)
{
    method(r, 0x1D90, raw); /* COLOR_CLEAR_VALUE */
    method(r, 0x1D94, 0xF0); /* CLEAR_SURFACE, all colour channels */
}

static void label(brr* r) { brr_hooks(r)->sync(brr_hooks(r)->user, RSX_RAW_SYNC_SEMAPHORE_RELEASE, 0); }

static void cpu_read(brr* r, uint32_t loc, uint32_t off, uint32_t pitch, uint32_t rbytes, uint32_t rows)
{
    brr_hooks(r)->guest_read(brr_hooks(r)->user, loc, off, pitch, rbytes, rows);
}

static void cpu_wrote(brr* r, uint32_t loc, uint32_t off, uint32_t pitch, uint32_t rbytes, uint32_t rows)
{
    brr_hooks(r)->guest_wrote(brr_hooks(r)->user, loc, off, pitch, rbytes, rows);
}

static uint32_t g_rng = 1;
static void fill(uint8_t* p, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        g_rng = g_rng * 1103515245u + 12345u;
        p[i] = (uint8_t)(g_rng >> 16);
    }
}

/* One pixel in guest memory: the value's big-endian bytes, `bpp` of them. */
static void put_be(uint8_t* p, uint32_t v, uint32_t bpp)
{
    for (uint32_t i = 0; i < bpp; i++) p[i] = (uint8_t)(v >> (8 * (bpp - 1 - i)));
}

static void check_mem(const char* what, uint32_t loc, uint32_t off, const uint8_t* expect, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        if (g_mem[loc][off + i] != expect[i]) {
            CHECK(0, "%s: byte %u is %02X, expected %02X", what, i, g_mem[loc][off + i], expect[i]);
            return;
        }
}

/* ---- each colour format's layout ------------------------------------------------------------------------------ */

typedef struct fmt_case {
    const char* name;
    uint32_t rsx, bpp, x_and, x_or, raw;
} fmt_case;

/* A small target (written back at a label) loaded from random bytes, with two corner clears: the write-back covers
 * the whole target, so every pixel between the clears went into the GPU and came back. */
static void layout_case(const fmt_case* f, uint32_t loc, uint32_t w, uint32_t h)
{
    const uint32_t off = 0x10000, rb = w * f->bpp, pitch = rb + 16, span = pitch * h;
    uint8_t* expect = (uint8_t*)malloc(span);
    fill(g_mem[loc] + off, span);
    memcpy(expect, g_mem[loc] + off, span);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint8_t* p = expect + y * pitch + x * f->bpp;
            const int cleared = (x < 2 && y < 2) || (x >= w - 2 && y >= h - 2);
            if (cleared) put_be(p, f->raw, f->bpp);
            *p = (uint8_t)((*p & f->x_and) | f->x_or);
        }
    brr* r = make(0);
    surface(r, f->rsx, loc, off, pitch, w, h);
    scissor(r, 0, 0, 2, 2);
    clear(r, f->raw);
    scissor(r, w - 2, h - 2, 2, 2);
    clear(r, f->raw);
    label(r);
    check_mem(f->name, loc, off, expect, span);
    brr_destroy(r);
    free(expect);
}

static void test_layouts(void)
{
    static const fmt_case cases[] = {
        {"A8R8G8B8", 8, 4, 0xFF, 0x00, 0x11223344u},       {"X8R8G8B8_Z8R8G8B8", 4, 4, 0x00, 0x00, 0x11223344u},
        {"X8R8G8B8_O8R8G8B8", 5, 4, 0x00, 0xFF, 0x11223344u}, {"A8B8G8R8", 16, 4, 0xFF, 0x00, 0x11223344u},
        {"X8B8G8R8_Z8B8G8R8", 14, 4, 0x00, 0x00, 0x11223344u}, {"X8B8G8R8_O8B8G8R8", 15, 4, 0x00, 0xFF, 0x11223344u},
        {"R5G6B5", 3, 2, 0xFF, 0x00, 0xABCD1234u},         {"X1R5G5B5_Z1R5G5B5", 1, 2, 0x7F, 0x00, 0x9234u},
        {"X1R5G5B5_O1R5G5B5", 2, 2, 0x7F, 0x80, 0x1234u},  {"B8", 9, 1, 0xFF, 0x00, 0x5Au},
        {"F_X32", 13, 4, 0xFF, 0x00, 0x40490FDBu},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) layout_case(&cases[i], LOCAL, 32, 32);
    /* A target in main memory is written back at a label whatever its size. */
    layout_case(&cases[0], MAIN, 128, 64);
}

/* ---- local targets --------------------------------------------------------------------------------------------- */

#define BIG_W 128u
#define BIG_H 64u
#define BIG_PITCH 512u
#define BIG_SPAN (BIG_PITCH * BIG_H)

static void fill_value(uint8_t* p, uint32_t pixels, uint32_t argb)
{
    for (uint32_t i = 0; i < pixels; i++) put_be(p + i * 4, argb, 4);
}

/* A large local target stays on the GPU at a label; the walker's read of its memory writes it back. */
static void test_local_read(void)
{
    const uint32_t off = 0x20000, c = 0xFF336699u;
    uint8_t* expect = (uint8_t*)malloc(BIG_SPAN);
    fill(g_mem[LOCAL] + off, BIG_SPAN);
    memcpy(expect, g_mem[LOCAL] + off, BIG_SPAN);
    brr* r = make(0);
    surface(r, 8, LOCAL, off, BIG_PITCH, BIG_W, BIG_H);
    clear(r, c);
    label(r);
    check_mem("large local target at a label", LOCAL, off, expect, BIG_SPAN);
    cpu_read(r, LOCAL, off + 10 * BIG_PITCH, BIG_PITCH, BIG_PITCH, 1);
    fill_value(expect, BIG_W * BIG_H, c);
    check_mem("large local target before a CPU copy", LOCAL, off, expect, BIG_SPAN);
    brr_destroy(r);
    free(expect);
}

/* The game writes row 20 between two clears. Without a watch, the second clear's check finds the write; a watch that
 * says nothing was written is trusted, and one that says it was makes the check look. */
static void game_write_case(int watch_mode, int expect_game_row)
{
    const uint32_t off = 0x40000, c = 0xFF102030u;
    uint8_t* expect = (uint8_t*)malloc(BIG_SPAN);
    uint8_t row[BIG_PITCH];
    fill(g_mem[LOCAL] + off, BIG_SPAN);
    memcpy(expect, g_mem[LOCAL] + off, BIG_SPAN);
    fill(row, sizeof row);
    brr* r = make(watch_mode);
    surface(r, 8, LOCAL, off, BIG_PITCH, BIG_W, BIG_H);
    scissor(r, 0, 0, 1, 1);
    clear(r, c);
    memcpy(g_mem[LOCAL] + off + 20 * BIG_PITCH, row, sizeof row);
    scissor(r, BIG_W - 1, BIG_H - 1, 1, 1);
    clear(r, c);
    cpu_read(r, LOCAL, off, BIG_PITCH, BIG_PITCH, BIG_H);
    if (expect_game_row) memcpy(expect + 20 * BIG_PITCH, row, sizeof row);
    put_be(expect, c, 4);
    put_be(expect + BIG_SPAN - 4, c, 4);
    static const char* names[] = {"game write, no watch", "game write, watch says clean",
                                  "game write, watch says written"};
    check_mem(names[watch_mode], LOCAL, off, expect, BIG_SPAN);
    if (watch_mode) CHECK(g_watch_calls > 0, "%s: the watch was never armed", names[watch_mode]);
    brr_destroy(r);
    free(expect);
}

static void test_game_writes(void)
{
    game_write_case(0, 1);
    game_write_case(1, 0);
    game_write_case(2, 1);
}

/* The walker's CPU writes into a target the GPU cleared: the written pixels come from memory, the rest stays. */
static void test_walker_writes(void)
{
    const uint32_t off = 0x60000, c = 0xFF445566u;
    uint8_t* expect = (uint8_t*)malloc(BIG_SPAN);
    uint8_t* m = g_mem[LOCAL] + off;
    fill(m, BIG_SPAN);
    brr* r = make(0);
    surface(r, 8, LOCAL, off, BIG_PITCH, BIG_W, BIG_H);
    clear(r, c);
    fill_value(expect, BIG_W * BIG_H, c);
    /* A 4x2 rectangle at (10, 5) with the target's pitch. */
    for (uint32_t y = 5; y < 7; y++) {
        fill(m + y * BIG_PITCH + 40, 16);
        memcpy(expect + y * BIG_PITCH + 40, m + y * BIG_PITCH + 40, 16);
    }
    cpu_wrote(r, LOCAL, off + 5 * BIG_PITCH + 40, BIG_PITCH, 16, 2);
    /* One run over the end of row 3 and the start of row 4. */
    fill(m + 3 * BIG_PITCH + 504, 16);
    memcpy(expect + 3 * BIG_PITCH + 504, m + 3 * BIG_PITCH + 504, 16);
    cpu_wrote(r, LOCAL, off + 3 * BIG_PITCH + 504, 16, 16, 1);
    /* Two runs at twice the target's pitch: pixels 0 and 1 of rows 8 and 10. */
    for (uint32_t y = 8; y <= 10; y += 2) {
        fill(m + y * BIG_PITCH, 8);
        memcpy(expect + y * BIG_PITCH, m + y * BIG_PITCH, 8);
    }
    cpu_wrote(r, LOCAL, off + 8 * BIG_PITCH, 2 * BIG_PITCH, 8, 2);
    cpu_read(r, LOCAL, off, BIG_PITCH, BIG_PITCH, BIG_H);
    check_mem("walker writes", LOCAL, off, expect, BIG_SPAN);
    brr_destroy(r);
    free(expect);
}

/* A B8 surface over an A8R8G8B8 target that only the GPU holds: the target goes to memory first, then the B8 target
 * is loaded from it. */
static void test_alias(void)
{
    const uint32_t off = 0x80000, c = 0xFF778899u;
    uint8_t* expect = (uint8_t*)malloc(BIG_SPAN);
    fill(g_mem[LOCAL] + off, BIG_SPAN);
    brr* r = make(0);
    surface(r, 8, LOCAL, off, BIG_PITCH, BIG_W, BIG_H);
    clear(r, c);
    surface(r, 9, LOCAL, off, BIG_PITCH, BIG_W, BIG_H);
    scissor(r, 0, 0, 1, 1);
    clear(r, 0x77);
    cpu_read(r, LOCAL, off, BIG_PITCH, BIG_PITCH, BIG_H);
    fill_value(expect, BIG_W * BIG_H, c);
    expect[0] = 0x77;
    check_mem("B8 over A8R8G8B8", LOCAL, off, expect, BIG_SPAN);
    brr_destroy(r);
    free(expect);
}

/* A display buffer over an A8B8G8R8 target is read from guest memory, after the target goes there: the word
 * 0xFF0000FF is the bytes FF 00 00 FF, which the display reads as blue. */
static void test_display_from_memory(void)
{
    const uint32_t off = 0xA0000, w = 64, h = 32, pitch = 256;
    brr* r = make(0);
    surface(r, 16, LOCAL, off, pitch, w, h);
    clear(r, 0xFF0000FFu);
    brr_hooks(r)->display_buffer(brr_hooks(r)->user, 0, LOCAL, off, pitch, w, h);
    brr_hooks(r)->flip(brr_hooks(r)->user, 0);
    uint32_t fw = 0, fh = 0;
    uint8_t* rgba = NULL;
    CHECK(brr_read_frame(r, &fw, &fh, &rgba) == 0, "display from memory: no frame");
    if (rgba) {
        const uint8_t* p = rgba + ((size_t)(fh / 2) * fw + fw / 2) * 4;
        CHECK(fw == w && fh == h && p[0] == 0 && p[1] == 0 && p[2] == 255,
              "display from memory: %ux%u, centre %u,%u,%u, expected 64x32 and 0,0,255", fw, fh, p[0], p[1], p[2]);
        brr_free(rgba);
    }
    brr_destroy(r);
}

int main(void)
{
    test_layouts();
    test_local_read();
    test_game_writes();
    test_walker_writes();
    test_alias();
    test_display_from_memory();
    if (g_failures) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("all memory checks passed\n");
    return 0;
}
