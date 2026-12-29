/* SPDX-License-Identifier: MPL-2.0 */
#include "brr/capture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct brr_capture {
    FILE* f;
    int failed; /* a write came up short: anything written after it would land inside the broken record */
    uint8_t stage[65536];
};

/* Capture files are little-endian; so is every host the renderer runs on (x86-64, ARM64). */
static int put32(FILE* f, uint32_t v) { return fwrite(&v, 4, 1, f) == 1; }

brr_capture* brr_capture_open(const char* path)
{
    FILE* f = fopen(path, "wb");
    if (!f) return NULL;
    brr_capture* c = (brr_capture*)calloc(1, sizeof *c);
    if (!c) { fclose(f); return NULL; }
    c->f = f;
    if (!put32(f, BRR_CAPTURE_MAGIC) || !put32(f, BRR_CAPTURE_VERSION)) {
        fclose(f);
        free(c);
        return NULL;
    }
    return c;
}

void brr_capture_write(brr_capture* c, uint32_t type, const uint32_t* words, uint32_t nwords, const void* bytes,
                       uint32_t nbytes)
{
    static const uint8_t zero[3] = {0, 0, 0};
    if (c->failed) return;
    int ok = put32(c->f, type) && put32(c->f, nwords) && put32(c->f, nbytes);
    if (ok && nwords) ok = fwrite(words, 4, nwords, c->f) == nwords;
    /* `bytes` may be demand-paged guest memory, e.g. VirtualAlloc(MEM_RESERVE) pages that a user-mode exception
     * handler commits on Windows. fwrite can pass a large buffer straight to a kernel write, which fails on an
     * uncommitted page without running that handler. Copying through committed memory takes the faults in user mode. */
    const uint8_t* src = (const uint8_t*)bytes;
    for (uint32_t at = 0; ok && at < nbytes;) {
        const uint32_t left = nbytes - at;
        const uint32_t chunk = left < sizeof c->stage ? left : (uint32_t)sizeof c->stage;
        memcpy(c->stage, src + at, chunk);
        ok = fwrite(c->stage, 1, chunk, c->f) == chunk;
        at += chunk;
    }
    if (ok && (nbytes & 3)) {
        const uint32_t pad = 4 - (nbytes & 3);
        ok = fwrite(zero, 1, pad, c->f) == pad;
    }
    if (!ok) {
        c->failed = 1;
        fprintf(stderr, "[brr] capture write failed; stopping capture\n");
    }
}

void brr_capture_close(brr_capture* c)
{
    if (!c) return;
    fclose(c->f);
    free(c);
}

int brr_capture_read_open(brr_capture_reader* rd, const char* path)
{
    memset(rd, 0, sizeof *rd);
    FILE* f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 8) { fclose(f); return -1; }
    rd->data = (uint8_t*)malloc((size_t)n);
    rd->size = rd->data ? fread(rd->data, 1, (size_t)n, f) : 0;
    fclose(f);
    uint32_t head[2] = {0, 0};
    if (rd->size == (size_t)n) memcpy(head, rd->data, 8);
    if (head[0] != BRR_CAPTURE_MAGIC || head[1] != BRR_CAPTURE_VERSION) {
        brr_capture_read_close(rd);
        return -1;
    }
    rd->pos = 8;
    return 0;
}

int brr_capture_next(brr_capture_reader* rd, brr_capture_record* rec)
{
    if (rd->pos == rd->size) return 0;
    if (rd->size - rd->pos < 12) return -1;
    uint32_t h[3];
    memcpy(h, rd->data + rd->pos, 12);
    /* In 64 bits: a byte count near 4 GiB must not wrap when it is rounded up to a multiple of 4. */
    const uint64_t body = (uint64_t)h[1] * 4u + (((uint64_t)h[2] + 3u) & ~(uint64_t)3u);
    if (body > rd->size - rd->pos - 12) return -1;
    rec->type = h[0];
    rec->nwords = h[1];
    rec->words = (const uint32_t*)(rd->data + rd->pos + 12);
    rec->nbytes = h[2];
    rec->bytes = rd->data + rd->pos + 12 + (size_t)h[1] * 4;
    rd->pos += 12 + (size_t)body;
    return 1;
}

void brr_capture_read_close(brr_capture_reader* rd)
{
    free(rd->data);
    memset(rd, 0, sizeof *rd);
}
