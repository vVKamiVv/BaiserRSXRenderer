/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Capture files: the renderer's inputs, so a frame can be drawn again without the game.
 *
 * A file is a header (BRR_CAPTURE_MAGIC, BRR_CAPTURE_VERSION) followed by records, all little-endian:
 *   u32 type, u32 nwords, u32 nbytes, u32 words[nwords], u8 bytes[nbytes], padding to a multiple of 4.
 * Each hook call is one record, written when the call returns; the guest memory the renderer read during the call is
 * written before it, as BRR_REC_MEMORY records. Replaying the records in order therefore makes every read find the
 * bytes it found when the capture was made. A flip or a tile change from another thread is queued, and recorded when
 * the render thread takes it.
 */
#ifndef BRR_CAPTURE_H
#define BRR_CAPTURE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BRR_CAPTURE_MAGIC   0x43525242u /* "BRRC" */
#define BRR_CAPTURE_VERSION 1u

enum {
    BRR_REC_METHOD = 1,         /* method, arg */
    BRR_REC_FLIP = 2,           /* buffer_id */
    BRR_REC_DISPLAY_BUFFER = 3, /* id, location, offset, pitch, width, height */
    BRR_REC_MEMORY = 4,         /* location, offset; bytes = the guest bytes read */
    BRR_REC_SYNC = 5,           /* site, arg */
    BRR_REC_REPORT = 6,         /* type, offset, walker_value */
    BRR_REC_GUEST_READ = 7,     /* location, offset, pitch, row_bytes, rows */
    BRR_REC_GUEST_WROTE = 8,    /* location, offset, pitch, row_bytes, rows */
    BRR_REC_GUEST_WROTE_EA = 9, /* ea, size */
    BRR_REC_IDLE = 10,          /* why */
    BRR_REC_TILE = 11,          /* index, location, offset, size, pitch, bank */
};

typedef struct brr_capture brr_capture;

/* Writing. brr_capture_open returns NULL if the file cannot be created. */
brr_capture* brr_capture_open(const char* path);
void brr_capture_write(brr_capture* c, uint32_t type, const uint32_t* words, uint32_t nwords, const void* bytes,
                       uint32_t nbytes);
void brr_capture_close(brr_capture* c);

/* Reading: the whole file in memory, walked record by record. */
typedef struct brr_capture_reader {
    uint8_t* data;
    size_t size;
    size_t pos;
} brr_capture_reader;

typedef struct brr_capture_record {
    uint32_t type;
    uint32_t nwords;
    const uint32_t* words;
    uint32_t nbytes;
    const uint8_t* bytes;
} brr_capture_record;

/* 0, or -1 if the file is missing or not a capture of this version. */
int brr_capture_read_open(brr_capture_reader* rd, const char* path);
/* 1 and the next record, 0 at the end, -1 if the file is cut short. */
int brr_capture_next(brr_capture_reader* rd, brr_capture_record* rec);
void brr_capture_read_close(brr_capture_reader* rd);

#ifdef __cplusplus
}
#endif

#endif /* BRR_CAPTURE_H */
