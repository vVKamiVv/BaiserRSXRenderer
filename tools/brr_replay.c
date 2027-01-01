/* SPDX-License-Identifier: MPL-2.0 */
/*
 * brr_replay: draws a capture (brr/capture.h) again, without the game, and checks the last flipped frame.
 *
 *   brr_replay CAPTURE [--out FRAME.png] [--golden REF.png [--tolerance N]] [--update] [--window]
 *
 * The capture is replayed twice; the two frames must be identical. With --golden, the frame must match REF.png:
 * no colour channel of any pixel may differ by more than N (default 0). On a mismatch a difference image is written
 * beside FRAME.png (or REF.png): matching pixels dimmed, differing ones red. --update writes the frame to REF.png
 * instead of comparing. --window shows the frame until the window is closed.
 *
 * Exit status: 0 pass, 1 mismatch with the reference, 2 bad capture or no frame, 3 the two runs differ.
 */
#include "brr/brr.h"
#include "brr/capture.h"
#include "image.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Guest memory rebuilt from the capture's BRR_REC_MEMORY records: one array per location, reaching the furthest byte
 * recorded so far. A record and the renderer's own writes land in the same place, as in guest memory, so what the
 * renderer writes is there for its next read. Bytes below the furthest recorded one that no record covered read as
 * 0. */
typedef struct memstore {
    uint8_t* m[2];
    uint64_t size[2]; /* the furthest byte recorded, plus 1 */
    uint64_t cap[2];  /* bytes allocated */
} memstore;

/* RSX local memory is at most 256 MB, and main memory is reached through at most 512 MB of IO space. */
static const uint64_t k_location_size[2] = {0x10000000ull, 0x20000000ull};

/* 0, -1 for a record outside RSX memory, or -2 when memory runs out. */
static int mem_put(memstore* m, uint32_t location, uint32_t offset, const uint8_t* bytes, uint32_t size)
{
    if (location > RSX_RAW_LOCATION_MAIN) return -1;
    if (!size) return 0;
    const uint64_t end = (uint64_t)offset + size;
    if (end > k_location_size[location]) return -1;
    if (end > m->cap[location]) {
        /* In whole MB, so memory that grows a little at a time is rarely reallocated. */
        const uint64_t cap = (end + 0xFFFFFu) & ~0xFFFFFull;
        uint8_t* p = (uint8_t*)realloc(m->m[location], (size_t)cap);
        if (!p) return -2;
        memset(p + m->cap[location], 0, (size_t)(cap - m->cap[location]));
        m->m[location] = p;
        m->cap[location] = cap;
    }
    if (end > m->size[location]) m->size[location] = end;
    memcpy(m->m[location] + offset, bytes, size);
    return 0;
}

static uint8_t* mem_get(void* user, uint32_t location, uint32_t offset, uint32_t size)
{
    const memstore* m = (const memstore*)user;
    if (!size || location > RSX_RAW_LOCATION_MAIN || (uint64_t)offset + size > m->size[location]) return NULL;
    return m->m[location] + offset;
}

static void mem_free(memstore* m)
{
    free(m->m[0]);
    free(m->m[1]);
    memset(m, 0, sizeof *m);
}

/* Words each record type needs. */
static uint32_t words_needed(uint32_t type)
{
    switch (type) {
    case BRR_REC_METHOD: return 2;
    case BRR_REC_FLIP: return 1;
    case BRR_REC_DISPLAY_BUFFER: return 6;
    case BRR_REC_MEMORY: return 2;
    case BRR_REC_SYNC: return 2;
    case BRR_REC_REPORT: return 3;
    case BRR_REC_GUEST_READ:
    case BRR_REC_GUEST_WROTE: return 5;
    case BRR_REC_GUEST_WROTE_EA: return 2;
    case BRR_REC_IDLE: return 1;
    case BRR_REC_TILE: return 6;
    default: return 0;
    }
}

typedef struct frame {
    uint32_t w, h, flips;
    uint8_t* rgba;
} frame;

static int replay(const char* path, int window, frame* out)
{
    brr_capture_reader rd;
    if (brr_capture_read_open(&rd, path) != 0) {
        fprintf(stderr, "[replay] %s is not a capture (version %u)\n", path, BRR_CAPTURE_VERSION);
        return 2;
    }
    memstore mem = {0};
    brr_desc d;
    memset(&d, 0, sizeof d);
    d.title = "brr_replay";
    d.width = 1280;
    d.height = 720;
    d.headless = !window;
    d.guest = mem_get;
    d.guest_user = &mem;
    d.capture_path = ""; /* never record a replay, whatever BRR_CAPTURE says */
    d.shader_cache_dir = "";
    brr* r = brr_create(&d);
    if (!r) {
        brr_capture_read_close(&rd);
        return 2;
    }
    const rsx_raw_hooks* h = brr_hooks(r);
    int rc = 0;
    brr_capture_record rec;
    int got;
    while ((got = brr_capture_next(&rd, &rec)) == 1) {
        const uint32_t* w = rec.words;
        if (rec.nwords < words_needed(rec.type)) {
            fprintf(stderr, "[replay] record type %u is too short\n", rec.type);
            rc = 2;
            break;
        }
        switch (rec.type) {
        case BRR_REC_METHOD: h->method(h->user, w[0], w[1]); break;
        case BRR_REC_FLIP:
            /* The record marks where the flip was taken, so it is taken here and not at whatever hook comes next:
             * `idle` takes queued flips (and submits, which changes nothing a frame shows). */
            h->flip(h->user, w[0]);
            h->idle(h->user, 0);
            break;
        case BRR_REC_DISPLAY_BUFFER: h->display_buffer(h->user, w[0], w[1], w[2], w[3], w[4], w[5]); break;
        case BRR_REC_MEMORY:
            {
                const int put = mem_put(&mem, w[0], w[1], rec.bytes, rec.nbytes);
                if (put) {
                    fprintf(stderr, "[replay] a memory record of %u bytes at %X in location %u %s\n", rec.nbytes,
                            w[1], w[0], put == -1 ? "is outside RSX memory" : "does not fit in this machine's memory");
                    rc = 2;
                }
            }
            break;
        case BRR_REC_SYNC: h->sync(h->user, w[0], w[1]); break;
        case BRR_REC_REPORT: (void)h->report_value(h->user, w[0], w[1], w[2]); break;
        case BRR_REC_GUEST_READ: h->guest_read(h->user, w[0], w[1], w[2], w[3], w[4]); break;
        case BRR_REC_GUEST_WROTE: h->guest_wrote(h->user, w[0], w[1], w[2], w[3], w[4]); break;
        case BRR_REC_GUEST_WROTE_EA: h->guest_wrote_ea(h->user, w[0], w[1]); break;
        case BRR_REC_IDLE: h->idle(h->user, w[0]); break;
        case BRR_REC_TILE:
            /* Taken here too, like a flip: what the targets over it put back comes before any later memory. */
            h->tile(h->user, w[0], w[1], w[2], w[3], w[4], w[5]);
            h->idle(h->user, 0);
            break;
        default: break; /* a newer record type: nothing this renderer reads */
        }
        if (rc) break;
    }
    if (got < 0) {
        fprintf(stderr, "[replay] %s is cut short\n", path);
        rc = 2;
    }
    if (!rc && window) {
        while (brr_pump(r) == 0) brr_present(r);
    }
    if (!rc && brr_read_frame(r, &out->w, &out->h, &out->rgba) != 0) {
        fprintf(stderr, "[replay] nothing was flipped\n");
        rc = 2;
    }
    out->flips = brr_flip_count(r);
    brr_destroy(r);
    mem_free(&mem);
    brr_capture_read_close(&rd);
    return rc;
}

/* Pixels where a channel differs by more than `tol`; with `diff`, the difference image. */
static uint64_t compare(const uint8_t* a, const uint8_t* b, uint32_t w, uint32_t h, int tol, uint8_t* diff)
{
    uint64_t bad = 0;
    for (size_t i = 0; i < (size_t)w * h; i++) {
        const uint8_t* p = a + i * 4;
        const uint8_t* q = b + i * 4;
        int worst = 0;
        for (int c = 0; c < 3; c++) {
            const int dlt = abs((int)p[c] - (int)q[c]);
            if (dlt > worst) worst = dlt;
        }
        const int off = worst > tol;
        bad += (uint64_t)off;
        if (diff) {
            uint8_t* o = diff + i * 4;
            o[0] = off ? 255 : (uint8_t)(q[0] / 4);
            o[1] = off ? 0 : (uint8_t)(q[1] / 4);
            o[2] = off ? 0 : (uint8_t)(q[2] / 4);
            o[3] = 255;
        }
    }
    return bad;
}

static void diff_path(char* buf, size_t n, const char* base)
{
    const char* dot = strrchr(base, '.');
    const char* slash = strrchr(base, '/');
    const char* bslash = strrchr(base, '\\');
    if (bslash && (!slash || bslash > slash)) slash = bslash;
    if (dot && slash && dot < slash) dot = NULL; /* a dot in a folder name, not an extension */
    const size_t stem = dot ? (size_t)(dot - base) : strlen(base);
    snprintf(buf, n, "%.*s.diff.png", (int)stem, base);
}

int main(int argc, char** argv)
{
    const char *capture = NULL, *out = NULL, *golden = NULL;
    int tol = 0, update = 0, window = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--golden") && i + 1 < argc) golden = argv[++i];
        else if (!strcmp(argv[i], "--tolerance") && i + 1 < argc && atoi(argv[i + 1]) >= 0) tol = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--update")) update = 1;
        else if (!strcmp(argv[i], "--window")) window = 1;
        else if (argv[i][0] != '-' && !capture) capture = argv[i];
        else {
            fprintf(stderr, "usage: brr_replay CAPTURE [--out FRAME.png] [--golden REF.png [--tolerance N]] "
                            "[--update] [--window]\n");
            return 2;
        }
    }
    if (!capture) {
        fprintf(stderr, "brr_replay: no capture given\n");
        return 2;
    }

    frame a = {0}, b = {0};
    int rc = replay(capture, window, &a);
    if (rc) return rc;
    rc = replay(capture, 0, &b);
    if (rc) {
        brr_free(a.rgba);
        return rc;
    }
    printf("[replay] %s: %u flip(s), frame %ux%u\n", capture, a.flips, a.w, a.h);
    if (a.w != b.w || a.h != b.h || memcmp(a.rgba, b.rgba, (size_t)a.w * a.h * 4) != 0) {
        fprintf(stderr, "[replay] the two runs drew different frames\n");
        rc = 3;
    }
    if (!rc && out && img_write_png(out, a.w, a.h, a.rgba) != 0) {
        fprintf(stderr, "[replay] cannot write %s\n", out);
        rc = 2;
    }
    if (!rc && golden && update) {
        if (img_write_png(golden, a.w, a.h, a.rgba) != 0) rc = 2;
        else printf("[replay] wrote %s\n", golden);
    } else if (!rc && golden) {
        uint32_t gw = 0, gh = 0;
        uint8_t* ref = img_read_png(golden, &gw, &gh);
        if (!ref) {
            fprintf(stderr, "[replay] cannot read %s\n", golden);
            rc = 2;
        } else if (gw != a.w || gh != a.h) {
            fprintf(stderr, "[replay] frame is %ux%u, the reference %ux%u\n", a.w, a.h, gw, gh);
            rc = 1;
        } else {
            uint8_t* diff = (uint8_t*)malloc((size_t)a.w * a.h * 4);
            const uint64_t bad = compare(a.rgba, ref, a.w, a.h, tol, diff);
            if (bad) {
                char dp[1024];
                diff_path(dp, sizeof dp, out ? out : golden);
                if (diff) img_write_png(dp, a.w, a.h, diff);
                fprintf(stderr, "[replay] %llu pixel(s) differ from %s by more than %d; see %s\n",
                        (unsigned long long)bad, golden, tol, dp);
                rc = 1;
            } else {
                printf("[replay] matches %s\n", golden);
            }
            free(diff);
            img_free(ref);
        }
    }
    brr_free(a.rgba);
    brr_free(b.rgba);
    return rc;
}
