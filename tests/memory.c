/* SPDX-License-Identifier: MPL-2.0 */
/*
 * brr_memory_test: render targets and guest memory, with guest memory in this process and no game.
 *
 * Checks loading a new target from guest memory, each colour format's layout there, depth, stencil and swizzled
 * targets, write-back at a label and before the walker's CPU copies, the walker's own writes, game writes found by
 * comparing memory or by a page-write watch, a surface of another format over a target, a display buffer that only
 * guest memory holds, NV0039 copies, targets and copies over tiles in main memory, and captures. Expected bytes come
 * from each case's own numbers; under a tile, from ps3recomp's tile formula.
 */
#include "brr/brr.h"
#include "brr/capture.h"
#include "rsx_tiling.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
/* windows.h defines these as empty macros, which would erase variables of the same name. */
#undef far
#undef near
#endif

#define MEM_SIZE 0x100000u
#define LOCAL RSX_RAW_LOCATION_LOCAL
#define MAIN  RSX_RAW_LOCATION_MAIN

static uint8_t g_mem[2][MEM_SIZE];
static int g_watch_clean; /* what the test watch answers */
static int g_watch_calls;
static int g_failures;
static int g_zero_size_asks; /* guest memory asked for with size 0: a size that wrapped */
static int g_guest_calls;
static int g_watch_mode;

/* Watch mode 3 keeps a copy of each watched range and calls it written when the bytes differ, so like a real watch
 * it sees every write, the renderer's own included. */
#define MAX_WATCHES 4096
static struct {
    uint32_t loc, off, size;
    uint8_t* copy;
} g_watches[MAX_WATCHES];
static uint32_t g_nwatches;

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
    if (!size) g_zero_size_asks++;
    g_guest_calls++;
    return size && loc <= MAIN && (uint64_t)off + size <= MEM_SIZE ? g_mem[loc] + off : NULL;
}

static uint64_t watch(void* user, uint32_t loc, uint32_t off, uint32_t size)
{
    (void)user;
    g_watch_calls++;
    if (g_watch_mode != 3) return 1;
    if (g_nwatches == MAX_WATCHES || (uint64_t)off + size > MEM_SIZE) return 0;
    uint8_t* copy = (uint8_t*)malloc(size);
    memcpy(copy, g_mem[loc] + off, size);
    g_watches[g_nwatches].loc = loc;
    g_watches[g_nwatches].off = off;
    g_watches[g_nwatches].size = size;
    g_watches[g_nwatches].copy = copy;
    return ++g_nwatches;
}

static int clean_since(void* user, uint32_t loc, uint32_t off, uint32_t size, uint64_t epoch)
{
    (void)user;
    if (g_watch_mode != 3) return g_watch_clean;
    if (!epoch || epoch > g_nwatches) return 0;
    const uint32_t i = (uint32_t)epoch - 1;
    return g_watches[i].loc == loc && g_watches[i].off == off && g_watches[i].size == size &&
           !memcmp(g_watches[i].copy, g_mem[loc] + off, size);
}

static const char* g_capture; /* the capture file make() records to, or NULL */

/* watch: 0 none, 1 a watch that says nothing was written, 2 one that says everything was, 3 one that compares. */
static brr* make(int watch_mode)
{
    brr_desc d;
    memset(&d, 0, sizeof d);
    d.headless = 1;
    d.capture_path = g_capture;
    d.shader_cache_dir = "";
    d.guest = guest;
    if (watch_mode) {
        d.watch = watch;
        d.clean_since = clean_since;
    }
    g_watch_clean = watch_mode == 1;
    g_watch_mode = watch_mode;
    g_watch_calls = 0;
    for (uint32_t i = 0; i < g_nwatches; i++) free(g_watches[i].copy);
    g_nwatches = 0;
    brr* r = brr_create(&d);
    if (!r) {
        fprintf(stderr, "no renderer\n");
        exit(1);
    }
    return r;
}

static uint32_t g_sub; /* the subchannel `method` sends on */
static void method(brr* r, uint32_t m, uint32_t arg)
{
    brr_hooks(r)->method(brr_hooks(r)->user, (g_sub << 13) | m, arg);
}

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

/* A small target (written back at a label) over random bytes, with two corner clears: the cleared pixels go back in
 * the format's layout, and the pixels between them, which the GPU didn't draw, stay as they were. */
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
            if (!cleared) continue;
            put_be(p, f->raw, f->bpp);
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

/* Pixel (x, y) of the frame a flip of local `off` shows, as 0xRRGGBB. */
static uint32_t frame_pixel(brr* r, uint32_t off, uint32_t pitch, uint32_t w, uint32_t h, uint32_t x, uint32_t y)
{
    brr_hooks(r)->display_buffer(brr_hooks(r)->user, 0, LOCAL, off, pitch, w, h);
    brr_hooks(r)->flip(brr_hooks(r)->user, 0);
    uint32_t fw = 0, fh = 0, rgb = 0xFFFFFFFFu;
    uint8_t* rgba = NULL;
    if (brr_read_frame(r, &fw, &fh, &rgba) == 0) {
        if (x < fw && y < fh) {
            const uint8_t* p = rgba + ((size_t)y * fw + x) * 4;
            rgb = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
        }
        brr_free(rgba);
    }
    return rgb;
}

static uint32_t mem_rgb(const uint8_t* p) { return ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

/* The game writes row 20 after a clear has loaded the target; a flip shows the target. Without a watch, the flip's
 * check finds the write; a watch that says nothing was written is trusted, and one that says it was makes it look. */
static void game_write_case(int watch_mode, int expect_game_row)
{
    const uint32_t off = 0x40000;
    uint8_t row[BIG_PITCH];
    fill(g_mem[LOCAL] + off, BIG_SPAN);
    const uint32_t before = mem_rgb(g_mem[LOCAL] + off + 20 * BIG_PITCH + 20);
    fill(row, sizeof row);
    row[20 + 1] ^= 0x80; /* the pixel differs whatever the bytes came out as */
    brr* r = make(watch_mode);
    surface(r, 8, LOCAL, off, BIG_PITCH, BIG_W, BIG_H);
    scissor(r, 0, 0, 1, 1);
    clear(r, 0xFF102030u);
    memcpy(g_mem[LOCAL] + off + 20 * BIG_PITCH, row, sizeof row);
    const uint32_t got = frame_pixel(r, off, BIG_PITCH, BIG_W, BIG_H, 5, 20);
    const uint32_t want = expect_game_row ? mem_rgb(row + 20) : before;
    static const char* names[] = {"game write, no watch", "game write, watch says clean",
                                  "game write, watch says written"};
    CHECK(got == want, "%s: pixel (5, 20) shows %06X, expected %06X", names[watch_mode], got, want);
    if (watch_mode) CHECK(g_watch_calls > 0, "%s: the watch was never armed", names[watch_mode]);
    brr_destroy(r);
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

/* A label writes back what the GPU drew; the next check of that target, with nothing written since, asks the
 * watch and reads no guest memory. */
static void test_watch_after_write_back(void)
{
    const uint32_t off = 0x10000, w = 32, h = 32, pitch = 128;
    fill(g_mem[LOCAL] + off, pitch * h);
    brr* r = make(3);
    surface(r, 8, LOCAL, off, pitch, w, h);
    clear(r, 0xFF010203u);
    label(r);
    g_guest_calls = 0;
    scissor(r, 0, 0, 1, 1);
    clear(r, 0xFF040506u);
    CHECK(!g_guest_calls, "after a write-back the watch was not trusted: %d guest reads", g_guest_calls);
    brr_destroy(r);
}

/* The GPU draws part of each row and the game writes elsewhere in those rows: the write-back leaves the game's
 * pixels, and the next check takes them into the target. Rows the GPU didn't draw, between two clears, are not
 * written back at all. */
static void test_partial_rows(void)
{
    const uint32_t off = 0x10000, w = 32, h = 32, pitch = 128, c = 0xFF112233u;
    uint8_t* m = g_mem[LOCAL] + off;
    fill(m, pitch * h);
    brr* r = make(0);
    surface(r, 8, LOCAL, off, pitch, w, h);
    scissor(r, 0, 0, 16, 32);
    clear(r, c);
    put_be(m + 10 * pitch + 20 * 4, 0xFFAA55CCu, 4);
    label(r);
    CHECK(mem_rgb(m + 10 * pitch + 20 * 4) == 0xAA55CC, "partial rows: the write-back covered the game's pixel");
    CHECK(mem_rgb(m + 10 * pitch + 5 * 4) == 0x112233, "partial rows: the drawn pixel was not written back");
    const uint32_t shown = frame_pixel(r, off, pitch, w, h, 20, 10);
    CHECK(shown == 0xAA55CC, "partial rows: the target shows %06X at (20, 10), expected the game's AA55CC", shown);
    brr_destroy(r);

    uint8_t row[128];
    fill(m, pitch * h);
    fill(row, sizeof row);
    r = make(0);
    surface(r, 8, LOCAL, off, pitch, w, h);
    scissor(r, 0, 0, 2, 2);
    clear(r, c);
    scissor(r, 30, 30, 2, 2);
    clear(r, c);
    memcpy(m + 15 * pitch, row, sizeof row);
    label(r);
    CHECK(!memcmp(m + 15 * pitch, row, sizeof row), "disjoint clears: a row the GPU didn't draw was written back");
    brr_destroy(r);
}

/* A display buffer taller than the target at its offset: the target goes to memory and the whole display is read
 * from there. */
static void test_display_larger(void)
{
    const uint32_t off = 0xC0000, w = 64, pitch = 256;
    uint8_t* m = g_mem[LOCAL] + off;
    fill(m, pitch * 64);
    const uint32_t below = mem_rgb(m + 50 * pitch + 10 * 4);
    brr* r = make(0);
    surface(r, 8, LOCAL, off, pitch, w, 32);
    clear(r, 0xFF336699u);
    const uint32_t top = frame_pixel(r, off, pitch, w, 64, 10, 10);
    CHECK(top == 0x336699, "larger display: (10, 10) shows %06X, expected the target's 336699", top);
    const uint32_t low = frame_pixel(r, off, pitch, w, 64, 10, 50);
    CHECK(low == below, "larger display: (10, 50) shows %06X, expected memory's %06X", low, below);
    brr_destroy(r);
}

/* A flip queued from another thread is taken during the walker's write. The write reaches the target first: through
 * memory, for a display buffer over an A8B8G8R8 target, the walker's pixels survive the target's write-back. */
static void test_flip_during_write(void)
{
    const uint32_t off = 0x10000, w = 64, h = 32, pitch = 256;
    uint8_t* m = g_mem[LOCAL] + off;
    fill(m, pitch * h);
    brr* r = make(0);
    surface(r, 16, LOCAL, off, pitch, w, h);
    clear(r, 0xFF0000FFu);
    brr_hooks(r)->display_buffer(brr_hooks(r)->user, 0, LOCAL, off, pitch, w, h);
    brr_hooks(r)->flip(brr_hooks(r)->user, 0);
    put_be(m + 5 * pitch + 10 * 4, 0xFF00FF00u, 4);
    cpu_wrote(r, LOCAL, off + 5 * pitch + 10 * 4, pitch, 4, 1);
    cpu_read(r, LOCAL, off, pitch, pitch, h);
    CHECK(mem_rgb(m + 5 * pitch + 10 * 4) == 0x00FF00, "flip during a walker write: the walker's pixel is %06X",
          mem_rgb(m + 5 * pitch + 10 * 4));
    brr_destroy(r);
}

/* A walker write over a drawn row and undrawn rows: the undrawn ones come from memory whole, so a game pixel
 * elsewhere in them comes too, and the drawn row keeps its drawn pixels next to the written ones. */
static void test_write_mixed_rows(void)
{
    const uint32_t off = 0x10000, w = 64, h = 64, pitch = 256;
    uint8_t* m = g_mem[LOCAL] + off;
    fill(m, pitch * h);
    brr* r = make(0);
    surface(r, 8, LOCAL, off, pitch, w, h);
    scissor(r, 32, 0, 16, 1);
    clear(r, 0xFF123456u);
    put_be(m + 30 * pitch + 40 * 4, 0xFFABCDEFu, 4);
    for (uint32_t y = 0; y < h; y++) fill(m + y * pitch, 64);
    cpu_wrote(r, LOCAL, off, pitch, 64, h);
    const uint32_t shown = frame_pixel(r, off, pitch, w, h, 40, 30);
    CHECK(shown == 0xABCDEF, "mixed rows: (40, 30) shows %06X, expected the game's ABCDEF", shown);
    const uint32_t drawn = frame_pixel(r, off, pitch, w, h, 40, 0);
    CHECK(drawn == 0x123456, "mixed rows: drawn (40, 0) shows %06X, expected 123456", drawn);
    brr_destroy(r);
}

/* A walker write over rows drawn and undrawn in turn, more of them than the renderer uploads one by one: every
 * written pixel still reaches the target. */
static void test_write_alternating_rows(void)
{
    const uint32_t off = 0x10000, w = 16, h = 400, pitch = 64;
    uint8_t* m = g_mem[LOCAL] + off;
    fill(m, pitch * h);
    brr* r = make(0);
    surface(r, 8, LOCAL, off, pitch, w, h);
    for (uint32_t y = 0; y < h; y += 2) {
        scissor(r, 8, y, 8, 1);
        clear(r, 0xFF123456u);
    }
    fill(m, pitch * h);
    cpu_wrote(r, LOCAL, off, pitch, 32, h);
    const uint32_t first = frame_pixel(r, off, pitch, w, h, 3, 1), last = frame_pixel(r, off, pitch, w, h, 3, h - 2);
    CHECK(first == mem_rgb(m + 1 * pitch + 12), "alternating rows: (3, 1) shows %06X", first);
    CHECK(last == mem_rgb(m + (h - 2) * pitch + 12), "alternating rows: (3, %u) shows %06X", h - 2, last);
    brr_destroy(r);
}

/* A target that grows keeps what the GPU drew; the new part comes from guest memory. */
static void test_grow(void)
{
    const uint32_t off = 0xE0000, pitch = 256, c = 0xFF445566u, c2 = 0xFF778899u;
    uint8_t* m = g_mem[LOCAL] + off;
    uint8_t* expect = (uint8_t*)malloc(pitch * 32);
    fill(m, pitch * 32);
    memcpy(expect, m, pitch * 32);
    brr* r = make(0);
    surface(r, 8, LOCAL, off, pitch, 32, 16);
    clear(r, c);
    surface(r, 8, LOCAL, off, pitch, 64, 32);
    scissor(r, 63, 31, 1, 1);
    clear(r, c2);
    cpu_read(r, LOCAL, off, pitch, pitch, 32);
    for (uint32_t y = 0; y < 16; y++) fill_value(expect + y * pitch, 32, c);
    put_be(expect + 31 * pitch + 63 * 4, c2, 4);
    check_mem("grown target", LOCAL, off, expect, pitch * 32);
    const uint32_t shown = frame_pixel(r, off, pitch, 64, 32, 40, 20);
    CHECK(shown == mem_rgb(expect + 20 * pitch + 40 * 4), "grown target: the new part shows %06X", shown);
    brr_destroy(r);
    free(expect);
}

/* A surface whose memory spans exactly 4 GB: 1x2 pixels, pitch 0xFFFFFFFC. Its span must not wrap to 0 bytes. */
static void test_span_4gb(void)
{
    brr* r = make(0);
    g_zero_size_asks = 0;
    surface(r, 8, MAIN, 0, 0xFFFFFFFCu, 1, 2);
    clear(r, 0xFF000000u);
    label(r);
    CHECK(!g_zero_size_asks, "a 4 GB span asked for guest memory of size 0 (%d times)", g_zero_size_asks);
    brr_destroy(r);
}

/* ---- depth targets ------------------------------------------------------------------------------------------ */

/* The depth surface: SURFACE_FORMAT's depth field `zfmt` (1 Z16, 2 Z24S8), float depth when `fp`. */
static void zeta(brr* r, uint32_t zfmt, int fp, uint32_t loc, uint32_t off, uint32_t pitch, uint32_t w, uint32_t h)
{
    method(r, 0x0198, 0xFEED0000u | loc); /* DMA_ZETA */
    method(r, 0x0214, off);               /* ZETA_OFFSET */
    method(r, 0x022C, pitch);             /* PITCH_Z */
    method(r, 0x0200, w << 16);           /* CLIP_H */
    method(r, 0x0204, h << 16);           /* CLIP_V */
    method(r, 0x0208, 8u | (zfmt << 5) | (1u << 8));
    method(r, 0x03B0, fp ? 1u << 12 : 0); /* CONTROL0 */
    scissor(r, 0, 0, 4095, 4095);
}

#define ZC_Z 1u
#define ZC_S 2u
static void zclear(brr* r, uint32_t raw, uint32_t bits)
{
    method(r, 0x1D8C, raw);  /* ZSTENCIL_CLEAR_VALUE */
    method(r, 0x1D94, bits); /* CLEAR_SURFACE */
}

static uint32_t get_be(const uint8_t* p, uint32_t bpp)
{
    uint32_t v = 0;
    for (uint32_t i = 0; i < bpp; i++) v = (v << 8) | p[i];
    return v;
}

/* What a depth clear leaves in one guest word: the clear value's bits (the low 16 for Z16), with Z24S8's stencil
 * byte or depth bits kept from memory when only the other is cleared. */
static uint32_t zcleared(uint32_t bpp, uint32_t mem, uint32_t raw, uint32_t bits)
{
    if (bpp == 2) return bits & ZC_Z ? raw & 0xFFFFu : mem;
    const uint32_t keep = (bits & ZC_Z ? 0u : 0xFFFFFF00u) | (bits & ZC_S ? 0u : 0xFFu);
    return (mem & keep) | (raw & ~keep);
}

typedef struct zfmt_case {
    const char* name;
    uint32_t zfmt, fp, bpp;
    uint32_t raw[8];
} zfmt_case;

/* A small depth target over random bytes, with a 2x2 clear for each value: depth and stencil in the top row of
 * blocks, depth only and stencil only below. Each clear's bits go back as they are, and the pixels no clear touched
 * stay. The values reach each encoding's ends: unorm 0 and 1, E4M12 with E = 0 and saturated, E8M16 below 2^-125,
 * 1, 2, infinity and ZSTENCIL_CLEAR_VALUE's reset value 0xFFFFFF00. */
static void test_depth_layouts(void)
{
    static const zfmt_case cases[] = {
        {"Z16", 1, 0, 2, {0x0000, 0x0001, 0x7FFF, 0x8000, 0xFFFE, 0xFFFF, 0xABCD4321u, 0x1234}},
        {"Z16 float", 1, 1, 2, {0x0000, 0x0001, 0x0ABC, 0x1000, 0xF000, 0xFFFF, 0x4321, 0x7FFF}},
        {"Z24S8", 2, 0, 4,
         {0x00000000u, 0x000001FFu, 0x7FFFFF80u, 0x80000040u, 0xFFFFFE01u, 0xFFFFFFFFu, 0x6543215Au, 0x12345678u}},
        {"Z24S8 float", 2, 1, 4,
         {0x00000000u, 0x00001033u, 0x7F000080u, 0x800000FFu, 0xFE000122u, 0xFF000011u, 0xFFFFFF00u, 0x6543215Au}},
    };
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        const zfmt_case* f = &cases[c];
        const uint32_t w = 16, h = 8, off = 0x20000, pitch = w * f->bpp + 16, span = pitch * h;
        uint8_t* m = g_mem[LOCAL] + off;
        fill(m, span);
        uint8_t* expect = (uint8_t*)malloc(span);
        memcpy(expect, m, span);
        brr* r = make(0);
        zeta(r, f->zfmt, (int)f->fp, LOCAL, off, pitch, w, h);
        for (uint32_t i = 0; i < 8; i++) {
            static const uint32_t rows[3] = {ZC_Z | ZC_S, ZC_Z, ZC_S};
            for (uint32_t k = 0; k < 3; k++) {
                const uint32_t x0 = 2 * i, y0 = 3 * k;
                scissor(r, x0, y0, 2, 2);
                zclear(r, f->raw[i], rows[k]);
                for (uint32_t y = y0; y < y0 + 2; y++)
                    for (uint32_t x = x0; x < x0 + 2; x++) {
                        uint8_t* p = expect + y * pitch + x * f->bpp;
                        put_be(p, zcleared(f->bpp, get_be(p, f->bpp), f->raw[i], rows[k]), f->bpp);
                    }
            }
        }
        label(r);
        uint32_t bad = 0;
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                const uint32_t got = get_be(m + y * pitch + x * f->bpp, f->bpp);
                const uint32_t want = get_be(expect + y * pitch + x * f->bpp, f->bpp);
                if (got != want && bad++ < 6) CHECK(0, "%s: (%u, %u) is %08X, expected %08X", f->name, x, y, got, want);
            }
        CHECK(!memcmp(m, expect, span), "%s: guest memory differs", f->name);
        brr_destroy(r);
        free(expect);
    }
}

/* 65536 depth values, or every stencil value, through the GPU and back: a main-memory Z24S8 target is loaded from
 * memory, and a clear of the stencil alone (or the depth alone) sends the other half back unchanged. */
static void depth_round_trip(int fp, uint32_t bits)
{
    static const uint32_t ends[4] = {0, 1, 0xFFFFFE, 0xFFFFFF};
    const uint32_t w = 256, h = 256, pitch = w * 4, off = 0;
    uint8_t* m = g_mem[MAIN] + off;
    for (uint32_t i = 0; i < w * h; i++) {
        const uint32_t d = i < 4 ? ends[i] : (uint32_t)((uint64_t)i * 2654435761u) & 0xFFFFFFu;
        put_be(m + i * 4, (d << 8) | ((i * 37u) & 0xFFu), 4);
    }
    uint8_t* expect = (uint8_t*)malloc(pitch * h);
    for (uint32_t i = 0; i < w * h; i++)
        put_be(expect + i * 4, zcleared(4, get_be(m + i * 4, 4), 0xA5A5A5A5u, bits), 4);
    brr* r = make(0);
    zeta(r, 2, fp, MAIN, off, pitch, w, h);
    zclear(r, 0xA5A5A5A5u, bits);
    label(r);
    uint32_t bad = 0;
    for (uint32_t i = 0; i < w * h; i++) {
        const uint32_t got = get_be(m + i * 4, 4), want = get_be(expect + i * 4, 4);
        if (got != want && bad++ < 4)
            CHECK(0, "round trip %s: word %u is %08X, expected %08X", fp ? "float" : "unorm", i, got, want);
    }
    CHECK(!bad, "round trip %s, clear %u: %u words differ", fp ? "float" : "unorm", bits, bad);
    brr_destroy(r);
    free(expect);
}

/* Every 16-bit depth value through the GPU and back: 256 rows of 256 values between a cleared first and last column.
 * The clears make each row's drawn span the whole row, so the loaded values between them go back too and must come
 * back unchanged. */
static void depth16_round_trip(int fp)
{
    const uint32_t w = 258, h = 256, pitch = w * 2, off = 0;
    uint8_t* m = g_mem[MAIN] + off;
    for (uint32_t i = 0; i < w * h; i++) put_be(m + i * 2, (i / w) * 256 + i % w - 1, 2);
    brr* r = make(0);
    zeta(r, 1, fp, MAIN, off, pitch, w, h);
    scissor(r, 0, 0, 1, h);
    zclear(r, 0x1234u, ZC_Z);
    scissor(r, w - 1, 0, 1, h);
    zclear(r, 0x1234u, ZC_Z);
    label(r);
    uint32_t bad = 0;
    for (uint32_t i = 0; i < w * h; i++) {
        const uint32_t x = i % w, got = get_be(m + i * 2, 2);
        const uint32_t want = x == 0 || x == w - 1 ? 0x1234u : ((i / w) * 256 + x - 1) & 0xFFFFu;
        if (got != want && bad++ < 4)
            CHECK(0, "16-bit round trip %s: word %u is %04X, expected %04X", fp ? "float" : "unorm", i, got, want);
    }
    CHECK(!bad, "16-bit round trip %s: %u words differ", fp ? "float" : "unorm", bad);
    brr_destroy(r);
}

static void test_depth_round_trip(void)
{
    depth_round_trip(0, ZC_S);
    depth_round_trip(1, ZC_S);
    depth_round_trip(0, ZC_Z);
    depth16_round_trip(0);
    depth16_round_trip(1);
}

/* A depth target that grows: what the GPU drew in the smaller one and a clear in the larger one both go back. */
static void test_depth_grow(void)
{
    const uint32_t off = 0x50000, pitch = 32 * 4, span = pitch * 16;
    uint8_t* m = g_mem[LOCAL] + off;
    fill(m, span);
    uint8_t* expect = (uint8_t*)malloc(span);
    memcpy(expect, m, span);
    brr* r = make(0);
    zeta(r, 2, 0, LOCAL, off, pitch, 16, 8);
    scissor(r, 0, 0, 4, 4);
    zclear(r, 0x01020304u, ZC_Z | ZC_S);
    zeta(r, 2, 0, LOCAL, off, pitch, 32, 16);
    scissor(r, 20, 10, 4, 4);
    zclear(r, 0x05060708u, ZC_Z | ZC_S);
    label(r);
    for (uint32_t y = 0; y < 4; y++) fill_value(expect + y * pitch, 4, 0x01020304u);
    for (uint32_t y = 10; y < 14; y++) fill_value(expect + y * pitch + 20 * 4, 4, 0x05060708u);
    check_mem("grown depth target", LOCAL, off, expect, span);
    brr_destroy(r);
    free(expect);
}

/* Depth memory used as a colour surface: the depth target goes back to memory and the colour target loads it, so
 * each clear's pixels land and the rest stay. */
static void test_depth_alias(void)
{
    const uint32_t w = 32, h = 16, off = 0x30000, pitch = w * 4, span = pitch * h;
    uint8_t* m = g_mem[LOCAL] + off;
    fill(m, span);
    uint8_t* expect = (uint8_t*)malloc(span);
    memcpy(expect, m, span);
    brr* r = make(0);
    zeta(r, 2, 0, LOCAL, off, pitch, w, h);
    scissor(r, 0, 0, 8, 8);
    zclear(r, 0x11223344u, ZC_Z | ZC_S);
    surface(r, 8, LOCAL, off, pitch, w, h);
    scissor(r, 16, 8, 8, 8);
    clear(r, 0xFF00FF00u);
    label(r);
    for (uint32_t y = 0; y < 8; y++) fill_value(expect + y * pitch, 8, 0x11223344u);
    for (uint32_t y = 8; y < 16; y++) fill_value(expect + y * pitch + 16 * 4, 8, 0xFF00FF00u);
    check_mem("depth then colour at one offset", LOCAL, off, expect, span);
    brr_destroy(r);
    free(expect);
}

/* Something else writes a depth target's memory, reported by the walker or found by hashing: a stencil clear then
 * sends back the new depth bits, so the target took them. */
static void test_depth_game_writes(void)
{
    for (int hooked = 0; hooked < 2; hooked++) {
        const uint32_t w = 32, h = 32, off = 0x40000, pitch = w * 4 + 64, span = pitch * h;
        uint8_t* m = g_mem[LOCAL] + off;
        fill(m, span);
        brr* r = make(0);
        zeta(r, 2, 0, LOCAL, off, pitch, w, h);
        scissor(r, 0, 0, 2, 2);
        zclear(r, 0, ZC_Z | ZC_S);
        for (uint32_t y = 10; y < 20; y++) fill(m + y * pitch + 16, 24 * 4); /* pixels 4-27 of rows 10-19 */
        if (hooked) cpu_wrote(r, LOCAL, off + 10 * pitch + 16, pitch, 24 * 4, 10);
        uint8_t* expect = (uint8_t*)malloc(span);
        memcpy(expect, m, span);
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                uint8_t* p = expect + y * pitch + x * 4;
                put_be(p, x < 2 && y < 2 ? 0x5Au : zcleared(4, get_be(p, 4), 0x5Au, ZC_S), 4);
            }
        scissor(r, 0, 0, 4095, 4095);
        zclear(r, 0x5Au, ZC_S);
        label(r);
        check_mem(hooked ? "depth written by the walker" : "depth written by the game", LOCAL, off, expect, span);
        brr_destroy(r);
        free(expect);
    }
}

/* ---- swizzled targets ------------------------------------------------------------------------------------------ */

/* Pixel (x, y)'s index in a swizzled 2^lw x 2^lh surface: one bit of x, then one of y, while each has bits left, so
 * the larger dimension's last bits follow in order. */
static uint32_t swz_index(uint32_t x, uint32_t y, uint32_t lw, uint32_t lh)
{
    uint32_t i = 0, bit = 0;
    for (uint32_t b = 0; b < 16; b++) {
        if (b < lw) i |= ((x >> b) & 1u) << bit++;
        if (b < lh) i |= ((y >> b) & 1u) << bit++;
    }
    return i;
}

/* SURFACE_FORMAT and the clip for a swizzled 2^lw x 2^lh surface: colour `fmt`, depth `zfmt`. The pitches stay as
 * they are: a swizzled surface's rows are packed. */
static void swizzled(brr* r, uint32_t fmt, uint32_t zfmt, uint32_t lw, uint32_t lh)
{
    method(r, 0x0200, (1u << lw) << 16);
    method(r, 0x0204, (1u << lh) << 16);
    method(r, 0x0208, fmt | (zfmt << 5) | (2u << 8) | (lw << 16) | (lh << 24));
}

/* Two clears of the same rows of a swizzled colour surface over random bytes, [0, a) and [b, w) where the surface is
 * wide enough: the cleared pixels go back at their swizzled places, the loaded pixels between them go back as they
 * were, and every other byte, past the surface's end too, stays. */
static void swizzled_case(const fmt_case* f, uint32_t loc, uint32_t lw, uint32_t lh)
{
    const uint32_t w = 1u << lw, h = 1u << lh, off = 0x30000, n = w * h * f->bpp + 64;
    const uint32_t a = (w + 3) / 4, b = a + 1 + w / 4 < w ? a + 1 + w / 4 : w, y0 = h / 4;
    uint8_t* expect = (uint8_t*)malloc(n);
    fill(g_mem[loc] + off, n);
    memcpy(expect, g_mem[loc] + off, n);
    for (uint32_t y = y0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            if (x >= a && x < b) continue;
            uint8_t* p = expect + swz_index(x, y, lw, lh) * f->bpp;
            put_be(p, f->raw, f->bpp);
            *p = (uint8_t)((*p & f->x_and) | f->x_or);
        }
    brr* r = make(0);
    surface(r, f->rsx, loc, off, 0x40, w, h);
    swizzled(r, f->rsx, 2, lw, lh);
    scissor(r, 0, y0, a, h - y0);
    clear(r, f->raw);
    if (b < w) {
        scissor(r, b, y0, w - b, h - y0);
        clear(r, f->raw);
    }
    label(r);
    char what[64];
    snprintf(what, sizeof what, "swizzled %s %ux%u", f->name, w, h);
    check_mem(what, loc, off, expect, n);
    brr_destroy(r);
    free(expect);
}

static void test_swizzled_layouts(void)
{
    static const fmt_case cases[] = {
        {"A8R8G8B8", 8, 4, 0xFF, 0x00, 0x11223344u},
        {"R5G6B5", 3, 2, 0xFF, 0x00, 0xABCD1234u},
        {"B8", 9, 1, 0xFF, 0x00, 0x5Au},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        swizzled_case(&cases[i], LOCAL, 4, 2); /* wider than tall */
        swizzled_case(&cases[i], LOCAL, 2, 4); /* taller than wide */
        swizzled_case(&cases[i], LOCAL, 3, 3);
    }
    swizzled_case(&cases[0], LOCAL, 0, 3); /* one pixel wide */
    swizzled_case(&cases[0], LOCAL, 3, 0); /* one pixel tall */
    swizzled_case(&cases[0], LOCAL, 0, 0);
    swizzled_case(&cases[0], MAIN, 7, 5); /* written back at a label whatever its size */
}

/* The depth surface of a swizzled surface is swizzled too, with its own pixel size. A Z24S8 stencil clear sends the
 * loaded depth bits back beside it. */
static void test_swizzled_depth(void)
{
    for (uint32_t zfmt = 1; zfmt <= 2; zfmt++) {
        const uint32_t lw = 4, lh = 3, w = 16, h = 8, bpp = zfmt * 2, off = 0x38000, n = w * h * bpp + 64;
        const uint32_t raw = 0x89ABCDEFu;
        uint8_t* m = g_mem[LOCAL] + off;
        fill(m, n);
        uint8_t* expect = (uint8_t*)malloc(n);
        memcpy(expect, m, n);
        for (uint32_t y = 2; y < 7; y++)
            for (uint32_t x = 3; x < 13; x++) {
                const uint32_t bits = zfmt == 2 && y >= 5 ? ZC_S : ZC_Z | ZC_S;
                uint8_t* p = expect + swz_index(x, y, lw, lh) * bpp;
                put_be(p, zcleared(bpp, get_be(p, bpp), raw, bits), bpp);
            }
        brr* r = make(0);
        zeta(r, zfmt, 0, LOCAL, off, 0x40, w, h);
        swizzled(r, 8, zfmt, lw, lh);
        scissor(r, 3, 2, 10, zfmt == 2 ? 3 : 5);
        zclear(r, raw, ZC_Z | ZC_S);
        if (zfmt == 2) {
            scissor(r, 3, 5, 10, 2);
            zclear(r, raw, ZC_S);
        }
        label(r);
        check_mem(zfmt == 1 ? "swizzled Z16" : "swizzled Z24S8", LOCAL, off, expect, n);
        brr_destroy(r);
        free(expect);
    }
}

/* A walker write into a swizzled target, over pixels that are no rectangle on the surface, reaches exactly those
 * pixels: the clear before it goes back everywhere else, and the clear after it over its part. */
static void test_swizzled_walker_write(void)
{
    const uint32_t lw = 4, lh = 4, w = 16, h = 16, off = 0x40000, n = w * h * 4, p0 = 37, p1 = 150;
    uint8_t* m = g_mem[LOCAL] + off;
    fill(m, n);
    brr* r = make(0);
    surface(r, 8, LOCAL, off, 0x40, w, h);
    swizzled(r, 8, 2, lw, lh);
    clear(r, 0x11111111u);
    fill(m + p0 * 4, (p1 - p0) * 4);
    cpu_wrote(r, LOCAL, off + p0 * 4, (p1 - p0) * 4, (p1 - p0) * 4, 1);
    uint8_t* expect = (uint8_t*)malloc(n);
    memcpy(expect, m, n);
    for (uint32_t i = 0; i < w * h; i++)
        if (i < p0 || i >= p1) put_be(expect + i * 4, 0x11111111u, 4);
    for (uint32_t y = 3; y < 9; y++)
        for (uint32_t x = 2; x < 7; x++) put_be(expect + swz_index(x, y, lw, lh) * 4, 0x22222222u, 4);
    scissor(r, 2, 3, 5, 6);
    clear(r, 0x22222222u);
    label(r);
    check_mem("swizzled target written by the walker", LOCAL, off, expect, n);
    brr_destroy(r);
    free(expect);
}

/* One memory range as a swizzled 32x4 surface, a swizzled 32x8 one and a linear one, all with rows of 128 bytes:
 * the swizzled layout depends on the size, so each surface's clear lands in its own layout. */
static void test_swizzled_alias(void)
{
    const uint32_t off = 0x48000, n = 32 * 8 * 4 + 64;
    uint8_t* m = g_mem[LOCAL] + off;
    fill(m, n);
    uint8_t* expect = (uint8_t*)malloc(n);
    memcpy(expect, m, n);
    brr* r = make(0);
    surface(r, 8, LOCAL, off, 0x40, 32, 4);
    swizzled(r, 8, 2, 5, 2);
    /* x 16 to 23 is pixels 64 to 95 in the 32x4 layout, which the 32x8 clear below leaves alone; in the 32x8
     * layout they are at 128 and up */
    scissor(r, 16, 0, 8, 2);
    clear(r, 0x33333333u);
    for (uint32_t y = 0; y < 2; y++)
        for (uint32_t x = 16; x < 24; x++) put_be(expect + swz_index(x, y, 5, 2) * 4, 0x33333333u, 4);
    swizzled(r, 8, 2, 5, 3);
    scissor(r, 0, 4, 32, 4);
    clear(r, 0x55555555u);
    for (uint32_t y = 4; y < 8; y++)
        for (uint32_t x = 0; x < 32; x++) put_be(expect + swz_index(x, y, 5, 3) * 4, 0x55555555u, 4);
    /* back to 32x4: x 16 to 23 of rows 2 and 3 is pixels 72 to 95 there, and 132 and up in the 32x8 layout */
    swizzled(r, 8, 2, 5, 2);
    scissor(r, 16, 2, 8, 2);
    clear(r, 0x66666666u);
    for (uint32_t y = 2; y < 4; y++)
        for (uint32_t x = 16; x < 24; x++) put_be(expect + swz_index(x, y, 5, 2) * 4, 0x66666666u, 4);
    surface(r, 8, LOCAL, off, 128, 32, 4);
    scissor(r, 20, 1, 6, 2);
    clear(r, 0x44444444u);
    for (uint32_t y = 1; y < 3; y++)
        for (uint32_t x = 20; x < 26; x++) put_be(expect + y * 128 + x * 4, 0x44444444u, 4);
    /* and swizzled again over the linear surface, same pitch: row 3 is pixels below 32 there, in the first row */
    swizzled(r, 8, 2, 5, 2);
    scissor(r, 0, 3, 8, 1);
    clear(r, 0x77777777u);
    for (uint32_t x = 0; x < 8; x++) put_be(expect + swz_index(x, 3, 5, 2) * 4, 0x77777777u, 4);
    label(r);
    check_mem("one range as swizzled and linear surfaces", LOCAL, off, expect, n);
    brr_destroy(r);
    free(expect);
}

/* A display buffer over a swizzled target shows guest memory as it lies, row by row, not the surface's image. */
static void test_swizzled_display(void)
{
    const uint32_t off = 0x58000;
    brr* r = make(0);
    surface(r, 8, LOCAL, off, 0x40, 8, 8);
    swizzled(r, 8, 2, 3, 3);
    scissor(r, 0, 0, 4, 8);
    clear(r, 0xFFFF0000u);
    scissor(r, 4, 0, 4, 8);
    clear(r, 0xFF0000FFu);
    /* display pixel (4, 0) is memory pixel 4, which is surface pixel (2, 0) */
    const uint32_t got = frame_pixel(r, off, 32, 8, 8, 4, 0);
    CHECK(got == 0xFF0000u, "display over a swizzled target: pixel (4, 0) shows %06X, expected FF0000", got);
    brr_destroy(r);
}

/* The game writes a swizzled target's memory between two clears of the row it is in: hashing, or a watch that
 * compares, finds the write, so the pixel between the clears goes back as the game wrote it. */
static void test_swizzled_game_write(void)
{
    for (int watch_mode = 0; watch_mode <= 3; watch_mode += 3) {
        const uint32_t lw = 4, lh = 4, off = 0x60000, n = 16 * 16 * 4;
        uint8_t* m = g_mem[LOCAL] + off;
        fill(m, n);
        brr* r = make(watch_mode);
        surface(r, 8, LOCAL, off, 0x40, 16, 16);
        swizzled(r, 8, 2, lw, lh);
        scissor(r, 0, 0, 16, 2);
        clear(r, 0x01010101u);
        uint8_t* game = m + swz_index(5, 8, lw, lh) * 4;
        put_be(game, 0xC0FFEE00u, 4);
        uint8_t* expect = (uint8_t*)malloc(n);
        memcpy(expect, m, n);
        for (uint32_t y = 0; y < 2; y++)
            for (uint32_t x = 0; x < 16; x++) put_be(expect + swz_index(x, y, lw, lh) * 4, 0x01010101u, 4);
        for (uint32_t x = 0; x < 3; x++) put_be(expect + swz_index(x, 8, lw, lh) * 4, 0x02020202u, 4);
        for (uint32_t x = 8; x < 11; x++) put_be(expect + swz_index(x, 8, lw, lh) * 4, 0x02020202u, 4);
        scissor(r, 0, 8, 3, 1);
        clear(r, 0x02020202u);
        scissor(r, 8, 8, 3, 1);
        clear(r, 0x02020202u);
        label(r);
        check_mem(watch_mode ? "swizzled target written by the game, watch" : "swizzled target written by the game",
                  LOCAL, off, expect, n);
        brr_destroy(r);
        free(expect);
    }
}

/* ---- NV0039 (memory to memory) ------------------------------------------------------------------------------ */

typedef struct copy_case {
    const char* name;
    uint32_t lin, in, lout, out;
    int32_t pin, pout;
    uint32_t len, rows, fin, fout;
} copy_case;

static uint8_t g_expect[2][MEM_SIZE];

/* A copy's methods on subchannel `sub`, BUFFER_NOTIFY last; without the DMAs when `dma` is 0. */
static void m2mf_dma(brr* r, uint32_t sub, const copy_case* c, int dma)
{
    const uint32_t b = sub << 13;
    if (dma) {
        method(r, b | 0x0184, 0xFEED0000u | c->lin);
        method(r, b | 0x0188, 0xFEED0000u | c->lout);
    }
    method(r, b | 0x030C, c->in);
    method(r, b | 0x0310, c->out);
    method(r, b | 0x0314, (uint32_t)c->pin);
    method(r, b | 0x0318, (uint32_t)c->pout);
    method(r, b | 0x031C, c->len);
    method(r, b | 0x0320, c->rows);
    method(r, b | 0x0324, c->fin | (c->fout << 8));
    method(r, b | 0x0328, 0);
}

static void m2mf(brr* r, uint32_t sub, const copy_case* c) { m2mf_dma(r, sub, c, 1); }

/* The copy in g_expect: every source byte is read before any destination byte is written. */
static void m2mf_expect(const copy_case* c)
{
    uint8_t* tmp = (uint8_t*)malloc((size_t)c->len * c->rows);
    for (int pass = 0; pass < 2; pass++)
        for (uint32_t y = 0; y < c->rows; y++)
            for (uint32_t x = 0; x < c->len; x++) {
                uint8_t* t = tmp + (size_t)y * c->len + x;
                if (!pass) *t = g_expect[c->lin][c->in + (int64_t)y * c->pin + (int64_t)x * c->fin];
                else g_expect[c->lout][c->out + (int64_t)y * c->pout + (int64_t)x * c->fout] = *t;
            }
    free(tmp);
}

static void fill_all(void)
{
    fill(g_mem[LOCAL], MEM_SIZE);
    fill(g_mem[MAIN], MEM_SIZE);
    memcpy(g_expect, g_mem, sizeof g_expect);
}

static void check_all(const char* what)
{
    check_mem(what, LOCAL, 0, g_expect[LOCAL], MEM_SIZE);
    check_mem(what, MAIN, 0, g_expect[MAIN], MEM_SIZE);
}

/* Copies between and within the two locations: pitches either way, byte strides, overlapping source and destination,
 * and destination lines over each other. Memory outside each destination stays as it was. */
static void test_nv0039_copies(void)
{
    static const copy_case cases[] = {
        {"plain", LOCAL, 0x1000, MAIN, 0x8000, 64, 80, 48, 5, 1, 1},
        {"one block", LOCAL, 0x2000, LOCAL, 0x9000, 0, 0, 3000, 1, 1, 1},
        {"pitches below 0", MAIN, 0x4400, LOCAL, 0xA800, -64, -100, 40, 6, 1, 1},
        {"strides 2 to 4", LOCAL, 0x5000, MAIN, 0xB000, 200, 120, 30, 3, 2, 4},
        {"strides 4 to 1", MAIN, 0x6000, MAIN, 0xC000, 128, 32, 25, 4, 4, 1},
        {"strides 3 to 2", LOCAL, 0x7000, LOCAL, 0xD000, 100, 70, 33, 3, 3, 2},
        {"overlap forward", LOCAL, 0x10000, LOCAL, 0x10010, 64, 64, 48, 4, 1, 1},
        {"overlap backward", LOCAL, 0x11010, LOCAL, 0x11000, 64, 64, 48, 4, 1, 1},
        {"overlap a line down", LOCAL, 0x15000, LOCAL, 0x15040, 64, 64, 48, 4, 1, 1},
        {"overlap with strides", MAIN, 0x12000, MAIN, 0x12003, 40, 50, 20, 5, 2, 2},
        {"destination lines on one line", LOCAL, 0x13000, MAIN, 0x13000, 32, 0, 16, 4, 1, 1},
        {"destination lines overlapping", MAIN, 0x14000, LOCAL, 0x14000, 40, 8, 16, 5, 1, 1},
    };
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        fill_all();
        m2mf_expect(&cases[i]);
        brr* r = make(0);
        m2mf(r, 1, &cases[i]);
        check_all(cases[i].name);
        brr_destroy(r);
    }
    /* With no DMA set, the reset values: main memory in, local memory out. */
    static const copy_case reset = {"reset DMAs", MAIN, 0x3000, LOCAL, 0x3800, 64, 64, 40, 3, 1, 1};
    fill_all();
    m2mf_expect(&reset);
    brr* r = make(0);
    m2mf_dma(r, 1, &reset, 0);
    check_all(reset.name);
    brr_destroy(r);
}

/* Copies the renderer can't make leave memory as it is: a stride of 0 or 5, too much work, memory past what is
 * mapped, a 4 GB wrap, a line length of 0, and an unknown DMA. */
static void test_nv0039_refused(void)
{
    static const copy_case ok = {"", LOCAL, 0x1000, MAIN, 0x8000, 64, 80, 48, 5, 1, 1};
    static const copy_case bad[] = {
        {"stride 0", LOCAL, 0x1000, MAIN, 0x8000, 64, 80, 48, 5, 0, 1},
        {"stride 5", LOCAL, 0x1000, MAIN, 0x8000, 64, 80, 48, 5, 1, 5},
        {"over 64 MB of work", LOCAL, 0x1000, MAIN, 0x8000, 0, 0, 0x10000, 0x401, 1, 1},
        {"past mapped memory", LOCAL, MEM_SIZE - 16, MAIN, 0x8000, 64, 80, 48, 1, 1, 1},
        {"4 GB wrap", LOCAL, 0xFFFFFFF0u, MAIN, 0x8000, 64, 80, 48, 1, 1, 1},
        {"line length 0", LOCAL, 0x1000, MAIN, 0x8000, 64, 80, 0, 5, 1, 1},
        {"line count 0", LOCAL, 0x1000, MAIN, 0x8000, 64, 80, 48, 0, 1, 1},
        {"source below offset 0", LOCAL, 16, MAIN, 0x8000, -64, 80, 48, 2, 1, 1},
        {"pitch INT32_MIN", LOCAL, 0x1000, MAIN, 0x8000, INT32_MIN, 80, 48, 2, 1, 1},
        {"destination 4 GB wrap", LOCAL, 0x1000, MAIN, 0xFFFFFFF0u, 64, 80, 48, 1, 1, 1},
        {"destination past mapped memory", LOCAL, 0x1000, MAIN, MEM_SIZE - 16, 64, 80, 48, 1, 1, 1},
    };
    for (uint32_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        fill_all();
        brr* r = make(0);
        m2mf(r, 1, &bad[i]);
        check_all(bad[i].name);
        brr_destroy(r);
    }
    fill_all();
    brr* r = make(0);
    m2mf(r, 1, &ok);
    memcpy(g_expect, g_mem, sizeof g_expect);
    method(r, (1u << 13) | 0x0184, 0x66604200u); /* a DMA object that is not memory */
    method(r, (1u << 13) | 0x0328, 0);
    check_all("unknown DMA");
    brr_destroy(r);

    /* Two bytes 65 MB apart: little work, but a range past 64 MB, refused before guest memory is asked for. */
    static const copy_case far = {"source range over 64 MB", LOCAL, 0, MAIN, 0x8000, 0x04100000, 80, 1, 2, 1, 1};
    fill_all();
    r = make(0);
    const int asks = g_guest_calls;
    m2mf(r, 1, &far);
    CHECK(g_guest_calls == asks, "%s: guest memory asked for", far.name);
    check_all(far.name);
    brr_destroy(r);
}

/* SET_OBJECT moves NV0039 to another subchannel, or puts the 3D engine on subchannel 1: then a clear sent there
 * reaches the 3D engine, and NV0039's methods there copy nothing. An unknown object's methods do nothing. */
static void test_nv0039_bindings(void)
{
    static const copy_case c = {"", LOCAL, 0x1000, MAIN, 0x8000, 64, 80, 48, 5, 1, 1};
    fill_all();
    m2mf_expect(&c);
    brr* r = make(0);
    method(r, (2u << 13), 0x31337303u);
    m2mf(r, 2, &c);
    check_all("NV0039 bound to subchannel 2");
    brr_destroy(r);

    const uint32_t off = 0x40000, col = 0xFF2040C0u;
    fill_all();
    fill_value(g_expect[MAIN] + off, 16 * 16, col);
    r = make(0);
    method(r, (1u << 13), 0x31337000u);
    m2mf(r, 1, &c);
    g_sub = 1;
    surface(r, 8, MAIN, off, 64, 16, 16);
    clear(r, col);
    g_sub = 0;
    label(r);
    check_all("the 3D engine bound to subchannel 1");
    brr_destroy(r);

    fill_all();
    r = make(0);
    method(r, (1u << 13), 0x12345678u);
    m2mf(r, 1, &c);
    check_all("an unknown object on subchannel 1");
    brr_destroy(r);
}

/* A copy out of a render target sees what the GPU drew there. One into a target lands in the target too, so a later
 * write-back keeps it, and the target's bytes that the copy skips or doesn't reach keep what the GPU drew. */
static void test_nv0039_targets(void)
{
    const uint32_t off = 0x40000, pitch = 256, w = 64, h = 16, c = 0xFF336699u, c2 = 0xFF00FF00u;
    const copy_case out = {"out of a target", LOCAL, off + 2 * pitch + 8, MAIN, 0x50000, 256, 128, 100, 3, 1, 1};
    fill_all();
    fill_value(g_expect[LOCAL] + off, w * h, c);
    m2mf_expect(&out);
    brr* r = make(0);
    surface(r, 8, LOCAL, off, pitch, w, h);
    clear(r, c);
    m2mf(r, 1, &out);
    check_all(out.name);
    brr_destroy(r);

    const int32_t p = (int32_t)pitch;
    const copy_case ins[] = {
        {"into a target", MAIN, 0x70000, LOCAL, off + 3 * pitch + 9, 64, p, 23, 4, 1, 1},
        {"into a target, every other byte", MAIN, 0x70000, LOCAL, off + 3 * pitch + 9, 64, p, 23, 4, 1, 2},
        {"into a target, lines upwards", MAIN, 0x70000, LOCAL, off + 6 * pitch + 9, 64, -p, 23, 4, 1, 1},
        {"into a target, lines overlapping", MAIN, 0x70000, LOCAL, off + 3 * pitch + 9, 64, 16, 23, 4, 1, 1},
    };
    for (uint32_t i = 0; i < sizeof ins / sizeof ins[0]; i++) {
        const copy_case in = ins[i];
        fill_all();
        fill_value(g_expect[LOCAL] + off, w * h, c);
        m2mf_expect(&in);
        fill_value(g_expect[LOCAL] + off, 8, c2);
        r = make(1);
        surface(r, 8, LOCAL, off, pitch, w, h);
        clear(r, c);
        m2mf(r, 1, &in);
        scissor(r, 0, 0, 8, 1);
        clear(r, c2);
        label(r);
        check_all(in.name);
        /* The flip shows the target straight from the GPU, and the watch says nothing wrote its memory. */
        const uint32_t got = frame_pixel(r, off, pitch, w, h, 4, 3);
        const uint32_t want = mem_rgb(g_expect[LOCAL] + off + 3 * pitch + 16);
        CHECK(got == want, "%s: the target shows %06X at (4, 3), expected %06X", in.name, got, want);
        brr_destroy(r);
    }
}

/* A capture records the bytes a call reads as they were before the call wrote anything: replay applies a call's
 * records before it runs the call, so a record of bytes a copy already wrote would make replay copy them twice. Here
 * the copy shifts two rows of a target by a pixel, inside the target. */
static void test_nv0039_capture(void)
{
    const char* path = "brr_memory_test.brrc";
    const uint32_t off = 0x40000, pitch = 256, notify = (1u << 13) | 0x0328, format = (1u << 13) | 0x0324;
    const copy_case c = {"", LOCAL, off + pitch, LOCAL, off + pitch + 4, (int32_t)pitch, (int32_t)pitch, 240, 2, 1, 1};
    fill_all();
    g_capture = path;
    brr* r = make(0);
    g_capture = NULL;
    surface(r, 8, LOCAL, off, pitch, 64, 16);
    scissor(r, 0, 0, 16, 16); /* the rest of the target keeps its random bytes, so the shift changes them */
    clear(r, 0xFF336699u);
    label(r);
    memcpy(g_expect, g_mem, sizeof g_expect);
    m2mf(r, 1, &c);
    CHECK(memcmp(g_mem, g_expect, sizeof g_mem) != 0, "the copy changed nothing, so the test proves nothing");
    brr_destroy(r);

    brr_capture_reader rd;
    brr_capture_record rec;
    int in_copy = 0, reads = 0, done = 0;
    CHECK(brr_capture_read_open(&rd, path) == 0, "no capture at %s", path);
    while (brr_capture_next(&rd, &rec) == 1) {
        if (rec.type == BRR_REC_METHOD) {
            done |= in_copy && rec.words[0] == notify;
            in_copy = rec.words[0] == format;
        } else if (in_copy && rec.type == BRR_REC_MEMORY) {
            const uint32_t loc = rec.words[0], at = rec.words[1];
            reads++;
            CHECK(loc <= MAIN && (uint64_t)at + rec.nbytes <= MEM_SIZE &&
                      !memcmp(rec.bytes, g_expect[loc] + at, rec.nbytes),
                  "the copy recorded %u bytes at %X that are not memory as it was before the copy", rec.nbytes, at);
        }
    }
    brr_capture_read_close(&rd);
    remove(path);
    CHECK(done && reads == 2, "the copy recorded %d reads, expected its source and destination", reads);
}

/* ---- tiled main memory ------------------------------------------------------------------------------------- */

#define TILE_OFF  0x80000u
#define TILE_SIZE 0x40000u

static void tile(brr* r, uint32_t index, uint32_t loc, uint32_t off, uint32_t size, uint32_t pitch, uint32_t bank)
{
    brr_hooks(r)->tile(brr_hooks(r)->user, index, loc, off, size, pitch, bank);
}

/* Where byte `o` of main memory lies under tile `t`: ps3recomp's formula, which matches a PS3 dump (docs/plan.md). */
static uint32_t tplace(const rsx_tile* t, uint32_t o)
{
    if (!t || !t->size || o - t->offset >= t->size) return o;
    const uint32_t a = rsx_tile_address(t, o);
    CHECK(a != RSX_TILE_NO_ADDRESS, "the test reaches byte %X, which tile %X+%X has no place for", o, t->offset,
          t->size);
    return a;
}

/* An A8R8G8B8 pixel at byte `o` of the RSX's view of `loc`, in `mem`, through tile `t` in main memory. */
static void put_view(uint8_t (*mem)[MEM_SIZE], uint32_t loc, const rsx_tile* t, uint32_t o, uint32_t argb)
{
    for (uint32_t i = 0; i < 4; i++)
        mem[loc][loc == MAIN ? tplace(t, o + i) : o + i] = (uint8_t)(argb >> (24 - 8 * i));
}

/* Pixels [x0, x1) x [y0, y1) of a w-wide A8R8G8B8 surface at main `off` set to `argb` in g_expect, through `t`. */
static void expect_rect(const rsx_tile* t, uint32_t off, uint32_t pitch, uint32_t x0, uint32_t y0, uint32_t x1,
                        uint32_t y1, uint32_t argb)
{
    for (uint32_t y = y0; y < y1; y++)
        for (uint32_t x = x0; x < x1; x++) put_view(g_expect, MAIN, t, off + y * pitch + x * 4, argb);
}

/* A tiled colour target over random bytes, cleared in its top rows and in a block across its first band of 64 rows:
 * the cleared pixels go back to their places under the tile, and every other byte of both memories stays. */
static void tiled_case(uint32_t pitch, uint32_t size, uint32_t bank, uint32_t w, uint32_t h)
{
    const rsx_tile t = {TILE_OFF, size, pitch, bank};
    const uint32_t c = 0x11223344u, bx = w - 5, by = h > 64 ? 60 : h - 4;
    fill_all();
    expect_rect(&t, TILE_OFF, pitch, 0, 0, w, 3, c);
    expect_rect(&t, TILE_OFF, pitch, bx, by, w, h, c);
    brr* r = make(0);
    tile(r, 0, MAIN, TILE_OFF, size, pitch, bank);
    surface(r, 8, MAIN, TILE_OFF, pitch, w, h);
    scissor(r, 0, 0, w, 3);
    clear(r, c);
    scissor(r, bx, by, w - bx, h - by);
    clear(r, c);
    label(r);
    char what[64];
    snprintf(what, sizeof what, "tiled target, pitch %u, bank %u", pitch, bank);
    check_all(what);
    brr_destroy(r);
}

static void test_tiled_layouts(void)
{
    tiled_case(8192, 0x80000, 0, 64, 64); /* the pitch of the PS3 dump: one band fills the tile */
    tiled_case(2048, TILE_SIZE, 1, 64, 80);
    tiled_case(4096, TILE_SIZE, 3, 32, 40);
    tiled_case(768, TILE_SIZE, 2, 96, 100); /* an odd multiple of 256 bytes: the banks go by block */
}

/* The A8R8G8B8 frame a flip of `loc` `off` shows, w x h, or NULL; free it with brr_free. */
static uint8_t* frame_of(brr* r, uint32_t loc, uint32_t off, uint32_t pitch, uint32_t w, uint32_t h)
{
    brr_hooks(r)->display_buffer(brr_hooks(r)->user, 0, loc, off, pitch, w, h);
    brr_hooks(r)->flip(brr_hooks(r)->user, 0);
    uint32_t fw = 0, fh = 0;
    uint8_t* rgba = NULL;
    if (brr_read_frame(r, &fw, &fh, &rgba) != 0) return NULL;
    if (fw == w && fh == h) return rgba;
    brr_free(rgba);
    return NULL;
}

/* A tiled target loads from memory through the tile: the frame shows each pixel from its place under it. */
static void test_tiled_load(void)
{
    const uint32_t pitch = 2048, w = 64, h = 80;
    const rsx_tile t = {TILE_OFF, TILE_SIZE, pitch, 1};
    fill_all();
    brr* r = make(0);
    tile(r, 0, MAIN, TILE_OFF, TILE_SIZE, pitch, 1);
    surface(r, 8, MAIN, TILE_OFF, pitch, w, h);
    scissor(r, 0, 0, 1, 1);
    clear(r, 0xFF000000u); /* binds the target, which loads */
    uint8_t* rgba = frame_of(r, MAIN, TILE_OFF, pitch, w, h);
    CHECK(rgba != NULL, "no frame of the tiled target");
    for (uint32_t y = 0; rgba && y < h; y++)
        for (uint32_t x = y ? 0 : 1; x < w; x++) {
            uint8_t px[4];
            for (uint32_t i = 0; i < 4; i++) px[i] = g_mem[MAIN][tplace(&t, TILE_OFF + y * pitch + x * 4 + i)];
            const uint8_t* f = rgba + ((size_t)y * w + x) * 4;
            const uint32_t got = ((uint32_t)f[0] << 16) | ((uint32_t)f[1] << 8) | f[2];
            if (got != mem_rgb(px)) {
                CHECK(0, "tiled target: pixel (%u, %u) shows %06X, expected %06X", x, y, got, mem_rgb(px));
                y = h;
                break;
            }
        }
    brr_free(rgba);
    brr_destroy(r);
}

/* The walker writes a rectangle across the first band's end into a cleared tiled target, through the tile: the
 * target takes the written pixels, and at the label everything goes back in its place. */
static void test_tiled_walker_write(void)
{
    const uint32_t pitch = 2048, w = 64, h = 80, c = 0x55667788u;
    const rsx_tile t = {TILE_OFF, TILE_SIZE, pitch, 1};
    fill_all();
    expect_rect(&t, TILE_OFF, pitch, 0, 0, w, h, c);
    brr* r = make(0);
    tile(r, 0, MAIN, TILE_OFF, TILE_SIZE, pitch, 1);
    surface(r, 8, MAIN, TILE_OFF, pitch, w, h);
    clear(r, c);
    for (uint32_t y = 62; y < 65; y++)
        for (uint32_t x = 10; x < 15; x++) {
            uint8_t px[4];
            fill(px, 4);
            const uint32_t v = ((uint32_t)px[0] << 24) | ((uint32_t)px[1] << 16) | ((uint32_t)px[2] << 8) | px[3];
            put_view(g_mem, MAIN, &t, TILE_OFF + y * pitch + x * 4, v);
            put_view(g_expect, MAIN, &t, TILE_OFF + y * pitch + x * 4, v);
        }
    cpu_wrote(r, MAIN, TILE_OFF + 62 * pitch + 40, pitch, 20, 3);
    label(r);
    check_all("walker write into a tiled target");
    brr_destroy(r);
}

/* A target drawn under a tile goes back through it when the tile is unbound, and the next one there is linear; a
 * linear target drawn before a tile is bound goes back as it lies, and the next one there goes through the tile. */
static void test_tile_change(void)
{
    const uint32_t pitch = 2048, w = 64, h = 80, c1 = 0x10203040u, c2 = 0x50607080u;
    const rsx_tile t = {TILE_OFF, TILE_SIZE, pitch, 1};
    for (int bind_first = 1; bind_first >= 0; bind_first--) {
        fill_all();
        expect_rect(bind_first ? &t : NULL, TILE_OFF, pitch, 0, 0, w, 2, c1);
        expect_rect(bind_first ? NULL : &t, TILE_OFF, pitch, 0, 4, w, 6, c2);
        brr* r = make(0);
        if (bind_first) tile(r, 0, MAIN, TILE_OFF, TILE_SIZE, pitch, 1);
        surface(r, 8, MAIN, TILE_OFF, pitch, w, h);
        scissor(r, 0, 0, w, 2);
        clear(r, c1);
        if (bind_first) tile(r, 0, MAIN, 0, 0, 0, 0);
        else tile(r, 0, MAIN, TILE_OFF, TILE_SIZE, pitch, 1);
        scissor(r, 0, 4, w, 2);
        clear(r, c2);
        label(r);
        check_all(bind_first ? "a tile unbound under a target" : "a tile bound under a target");
        brr_destroy(r);
    }
}

/* A tile bound over a drawn linear target while the walker writes there: the walker wrote through the new tile
 * before the change was taken, so its bytes stay over the target's, which go back as they lay. The target's rows
 * fill the pitch, so the places the walker wrote are the target's too. */
static void test_tile_change_during_write(void)
{
    const uint32_t pitch = 2048, w = 512, h = 80, c = 0x31415926u;
    const rsx_tile t = {TILE_OFF, TILE_SIZE, pitch, 1};
    fill_all();
    expect_rect(NULL, TILE_OFF, pitch, 0, 0, w, h, c);
    brr* r = make(0);
    surface(r, 8, MAIN, TILE_OFF, pitch, w, h);
    clear(r, c);
    tile(r, 0, MAIN, TILE_OFF, TILE_SIZE, pitch, 1);
    for (uint32_t y = 62; y < 65; y++)
        for (uint32_t x = 10; x < 15; x++) {
            uint8_t px[4];
            fill(px, 4);
            const uint32_t v = ((uint32_t)px[0] << 24) | ((uint32_t)px[1] << 16) | ((uint32_t)px[2] << 8) | px[3];
            put_view(g_mem, MAIN, &t, TILE_OFF + y * pitch + x * 4, v);
            put_view(g_expect, MAIN, &t, TILE_OFF + y * pitch + x * 4, v);
        }
    cpu_wrote(r, MAIN, TILE_OFF + 62 * pitch + 40, pitch, 20, 3);
    label(r);
    check_all("a tile bound while the walker writes");
    brr_destroy(r);
}

/* A tiled R5G6B5 target rebound in place as A8R8G8B8, half as wide, with as many bytes a row: the new surface is drawn
 * through the tile, though the old target's width in the new format would overlap its rows. */
static void test_tiled_format_change(void)
{
    const uint32_t pitch = 2048, c = 0x0F1E2D3Cu;
    const rsx_tile t = {TILE_OFF, TILE_SIZE, pitch, 1};
    fill_all();
    expect_rect(&t, TILE_OFF, pitch, 0, 0, 512, 64, c);
    brr* r = make(0);
    tile(r, 0, MAIN, TILE_OFF, TILE_SIZE, pitch, 1);
    surface(r, 3, MAIN, TILE_OFF, pitch, 1024, 64); /* R5G6B5 */
    clear(r, 0xFF00FF00u);
    surface(r, 8, MAIN, TILE_OFF, pitch, 512, 64);
    clear(r, c);
    label(r);
    check_all("a tiled target rebound with wider pixels");
    brr_destroy(r);
}

/* Tiles libgcm does not take, and tiles over local memory, leave the memory linear. */
static void test_tiles_refused(void)
{
    static const struct {
        const char* name;
        uint32_t loc, off, size, pitch;
    } cases[] = {
        /* 16 KB aligned, so the formula alone would take it; it starts before the cleared rows */
        {"an offset not a multiple of 64 KB", MAIN, TILE_OFF - 0xC000, TILE_SIZE, 2048},
        {"a size not a multiple of 64 KB", MAIN, TILE_OFF, TILE_SIZE - 0x1000, 2048},
        {"a pitch cellGcmSetTile does not take", MAIN, TILE_OFF, TILE_SIZE, 0x900},
        {"past 4 GB", MAIN, 0xFFFF0000u, 0x20000, 2048},
        {"ending within a band of 4 GB", MAIN, TILE_OFF, 0u - TILE_OFF, 2048},
        {"over local memory", LOCAL, TILE_OFF, TILE_SIZE, 2048},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const uint32_t loc = cases[i].loc;
        fill_all();
        for (uint32_t y = 0; y < 2; y++)
            for (uint32_t x = 0; x < 64; x++) put_view(g_expect, loc, NULL, TILE_OFF + y * 2048 + x * 4, 0x0A0B0C0Du);
        brr* r = make(0);
        tile(r, 3, loc, cases[i].off, cases[i].size, cases[i].pitch, 0);
        surface(r, 8, loc, TILE_OFF, 2048, 64, 80);
        scissor(r, 0, 0, 64, 2);
        clear(r, 0x0A0B0C0Du);
        label(r);
        cpu_read(r, loc, TILE_OFF, 2048, 2048, 80); /* a local target goes back here */
        check_all(cases[i].name);
        brr_destroy(r);
    }
}

/* The copy in g_expect as the RSX sees memory, through `t` in main memory. */
static void m2mf_expect_tiled(const copy_case* c, const rsx_tile* t)
{
    uint8_t* tmp = (uint8_t*)malloc((size_t)c->len * c->rows);
    for (int pass = 0; pass < 2; pass++)
        for (uint32_t y = 0; y < c->rows; y++)
            for (uint32_t x = 0; x < c->len; x++) {
                uint8_t* b = tmp + (size_t)y * c->len + x;
                if (!pass) {
                    const uint32_t o = (uint32_t)(c->in + (int64_t)y * c->pin + (int64_t)x * c->fin);
                    *b = g_expect[c->lin][c->lin == MAIN ? tplace(t, o) : o];
                } else {
                    const uint32_t o = (uint32_t)(c->out + (int64_t)y * c->pout + (int64_t)x * c->fout);
                    g_expect[c->lout][c->lout == MAIN ? tplace(t, o) : o] = *b;
                }
            }
    free(tmp);
}

/* NV0039 copies into, out of and within a tile, as the RSX sees memory, and one into a tiled target. */
static void test_tiled_nv0039(void)
{
    const uint32_t p = 2048;
    const rsx_tile t = {TILE_OFF, TILE_SIZE, p, 1};
    static const copy_case cases[] = {
        {"local to tiled", LOCAL, 0x1000, MAIN, TILE_OFF + 60 * 2048 + 32, 300, 2048, 200, 8, 1, 1},
        {"tiled to local, every other byte", MAIN, TILE_OFF + 10 * 2048, LOCAL, 0x20000, 2048, 600, 100, 70, 2, 1},
        {"tiled to tiled, a line down", MAIN, TILE_OFF + 5 * 2048, MAIN, TILE_OFF + 6 * 2048, 2048, 2048, 512, 10, 1,
         1},
        {"across the tile's end", LOCAL, 0x3000, MAIN, TILE_OFF + TILE_SIZE - 3 * 2048 + 100, 64, 2048, 64, 6, 1, 1},
        {"lines upwards, every fourth byte", LOCAL, 0x5000, MAIN, TILE_OFF + 70 * 2048 + 8, 40, -2048, 30, 9, 1, 4},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        fill_all();
        m2mf_expect_tiled(&cases[i], &t);
        brr* r = make(0);
        tile(r, 0, MAIN, TILE_OFF, TILE_SIZE, p, 1);
        m2mf(r, 1, &cases[i]);
        check_all(cases[i].name);
        brr_destroy(r);
    }
    /* into a cleared tiled target: what the GPU drew goes back first, and the target takes the copied bytes */
    const copy_case c = {"", LOCAL, 0x1000, MAIN, TILE_OFF + 62 * 2048 + 16, 256, 2048, 48, 4, 1, 1};
    fill_all();
    expect_rect(&t, TILE_OFF, p, 0, 0, 64, 80, 0x0F0E0D0Cu);
    m2mf_expect_tiled(&c, &t);
    brr* r = make(1);
    tile(r, 0, MAIN, TILE_OFF, TILE_SIZE, p, 1);
    surface(r, 8, MAIN, TILE_OFF, p, 64, 80);
    clear(r, 0x0F0E0D0Cu);
    m2mf(r, 1, &c);
    label(r);
    check_all("NV0039 into a tiled target");
    brr_destroy(r);
}

/* A capture of a tiled target's load holds the tile, before the method that takes it, and every byte the target's
 * pixels lie in under the tile. */
static void test_tiled_capture(void)
{
    const char* path = "brr_memory_test_tiled.brrc";
    const uint32_t pitch = 2048, w = 64, h = 80;
    const rsx_tile t = {TILE_OFF, TILE_SIZE, pitch, 1};
    fill_all();
    g_capture = path;
    brr* r = make(0);
    g_capture = NULL;
    tile(r, 0, MAIN, TILE_OFF, TILE_SIZE, pitch, 1);
    surface(r, 8, MAIN, TILE_OFF, pitch, w, h);
    scissor(r, 0, 0, 1, 1);
    clear(r, 0xFF000000u);
    brr_destroy(r);

    static uint8_t seen[MEM_SIZE];
    memset(seen, 0, sizeof seen);
    brr_capture_reader rd;
    brr_capture_record rec;
    int tile_at = -1, first_method = -1, n = 0;
    CHECK(brr_capture_read_open(&rd, path) == 0, "no capture at %s", path);
    while (brr_capture_next(&rd, &rec) == 1) {
        if (rec.type == BRR_REC_TILE && rec.nwords == 6 && rec.words[0] == 0 && rec.words[1] == MAIN &&
            rec.words[2] == TILE_OFF && rec.words[3] == TILE_SIZE && rec.words[4] == pitch && rec.words[5] == 1)
            tile_at = n;
        if (rec.type == BRR_REC_METHOD && first_method < 0) first_method = n;
        if (rec.type == BRR_REC_MEMORY && rec.words[0] == MAIN && (uint64_t)rec.words[1] + rec.nbytes <= MEM_SIZE)
            memset(seen + rec.words[1], 1, rec.nbytes);
        n++;
    }
    brr_capture_read_close(&rd);
    remove(path);
    CHECK(tile_at >= 0 && tile_at < first_method, "the tile is recorded at %d, the first method at %d", tile_at,
          first_method);
    uint32_t missing = 0;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t b = 0; b < w * 4; b++) missing += !seen[tplace(&t, TILE_OFF + y * pitch + b)];
    CHECK(!missing, "%u bytes of the tiled target are not in the capture", missing);
}

/* ---- captures of demand-paged guest memory ------------------------------------------------------------------ */

#define DP_PAGE 65536u
#define DP_SIZE (4u * DP_PAGE)

/* Never 0, so it differs from a page that was never written, and different in each 64 KiB, so that chunks written in
 * the wrong order show. */
static uint8_t dp_pattern(uint32_t i) { return (uint8_t)((i * 31u + (i >> 16) * 2u + 7u) | 1u); }

/* The method record right after the memory record is what a short memory record would swallow. */
static int dp_write(const char* path, const uint8_t* bytes)
{
    const uint32_t memory_words[2] = {MAIN, 0}, method_words[2] = {0x1D94u, 0xF0u};
    brr_capture* c = brr_capture_open(path);
    CHECK(c != NULL, "cannot create %s", path);
    if (!c) return 0;
    brr_capture_write(c, BRR_REC_MEMORY, memory_words, 2, bytes, DP_SIZE);
    brr_capture_write(c, BRR_REC_METHOD, method_words, 2, NULL, 0);
    brr_capture_close(c);
    return 1;
}

/* The first `patterned` bytes of the memory record hold the pattern, the rest 0. */
static void dp_check(const char* path, uint32_t patterned)
{
    brr_capture_reader rd;
    brr_capture_record rec = {0};
    const int opened = brr_capture_read_open(&rd, path) == 0;
    CHECK(opened, "no capture at %s", path);
    if (!opened) {
        remove(path);
        return;
    }
    const int memory_ok = brr_capture_next(&rd, &rec) == 1 && rec.type == BRR_REC_MEMORY && rec.nwords == 2 &&
                          rec.words[0] == MAIN && rec.words[1] == 0 && rec.nbytes == DP_SIZE;
    CHECK(memory_ok, "the first record is not the memory record written");
    if (memory_ok) {
        uint32_t wrong = 0;
        for (uint32_t i = 0; i < DP_SIZE; i++) wrong += rec.bytes[i] != (i < patterned ? dp_pattern(i) : 0);
        CHECK(!wrong, "%u bytes of the memory record are not the bytes written", wrong);
    }
    const int method_ok = brr_capture_next(&rd, &rec) == 1 && rec.type == BRR_REC_METHOD && rec.nwords == 2 &&
                          rec.words[0] == 0x1D94u && rec.words[1] == 0xF0u && rec.nbytes == 0;
    CHECK(method_ok, "the second record is not the method record written");
    CHECK(brr_capture_next(&rd, &rec) == 0, "the capture does not end after its second record");
    brr_capture_read_close(&rd);
    remove(path);
}

#ifdef _WIN32
static uint8_t* g_dp_base; /* the reserved range dp_commit commits on demand */
static size_t g_dp_size;

static LONG CALLBACK dp_commit(EXCEPTION_POINTERS* info)
{
    const EXCEPTION_RECORD* e = info->ExceptionRecord;
    if (e->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t at = (uintptr_t)e->ExceptionInformation[1], base = (uintptr_t)g_dp_base;
    if (at < base || at - base >= g_dp_size) return EXCEPTION_CONTINUE_SEARCH;
    void* page = (void*)(at & ~(uintptr_t)(DP_PAGE - 1u));
    return VirtualAlloc(page, DP_PAGE, MEM_COMMIT, PAGE_READWRITE) ? EXCEPTION_CONTINUE_EXECUTION
                                                                   : EXCEPTION_CONTINUE_SEARCH;
}
#endif

/* A host may commit guest memory only when a user-mode exception handler sees it touched. Such pages are captured
 * whole, as zeros if nothing touched them before, and the next record follows intact. */
static void test_capture_demand_paged(void)
{
    const char* path = "brr_memory_test_demand_paged.brrc";
#ifdef _WIN32
    uint8_t* base = (uint8_t*)VirtualAlloc(NULL, DP_SIZE, MEM_RESERVE, PAGE_NOACCESS);
    CHECK(base != NULL, "cannot reserve %u bytes", DP_SIZE);
    if (!base) return;
    g_dp_base = base;
    g_dp_size = DP_SIZE;
    void* handler = AddVectoredExceptionHandler(1, dp_commit);
    CHECK(handler != NULL, "cannot install the exception handler");
    int written = 0;
    if (handler) {
        /* Only the first page is touched: the capture itself has to fault in the others. */
        for (uint32_t i = 0; i < 4096; i++) base[i] = dp_pattern(i);
        written = dp_write(path, base);
        RemoveVectoredExceptionHandler(handler);
    }
    g_dp_base = NULL;
    g_dp_size = 0;
    VirtualFree(base, 0, MEM_RELEASE);
    if (written) dp_check(path, 4096);
#else
    /* No demand paging here, but the record still spans several of the writer's chunks. */
    uint8_t* bytes = (uint8_t*)malloc(DP_SIZE);
    CHECK(bytes != NULL, "cannot allocate %u bytes", DP_SIZE);
    if (!bytes) return;
    for (uint32_t i = 0; i < DP_SIZE; i++) bytes[i] = dp_pattern(i);
    const int written = dp_write(path, bytes);
    free(bytes);
    if (written) dp_check(path, DP_SIZE);
#endif
}

int main(void)
{
    test_layouts();
    test_local_read();
    test_game_writes();
    test_walker_writes();
    test_alias();
    test_display_from_memory();
    test_span_4gb();
    test_watch_after_write_back();
    test_partial_rows();
    test_display_larger();
    test_grow();
    test_flip_during_write();
    test_write_mixed_rows();
    test_write_alternating_rows();
    test_depth_layouts();
    test_depth_round_trip();
    test_depth_grow();
    test_depth_alias();
    test_depth_game_writes();
    test_swizzled_layouts();
    test_swizzled_depth();
    test_swizzled_walker_write();
    test_swizzled_alias();
    test_swizzled_display();
    test_swizzled_game_write();
    test_nv0039_copies();
    test_nv0039_refused();
    test_nv0039_bindings();
    test_nv0039_targets();
    test_nv0039_capture();
    test_tiled_layouts();
    test_tiled_load();
    test_tiled_walker_write();
    test_tile_change();
    test_tile_change_during_write();
    test_tiled_format_change();
    test_tiles_refused();
    test_tiled_nv0039();
    test_tiled_capture();
    test_capture_demand_paged();
    if (g_failures) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("all memory checks passed\n");
    return 0;
}
