/* SPDX-License-Identifier: MPL-2.0 */
/*
 * BaiserRSXRenderer: draws the RSX command stream that ps3recomp's FIFO walker hands it through rsx_raw_hooks, on
 * Direct3D 12, Vulkan or Metal (only colour clears and flips so far) through SDL3's GPU API.
 *
 * All GPU work happens on one thread: the one that calls brr_create, the walker-thread hooks, brr_pump, brr_present
 * and brr_read_frame. The `flip`, `display_buffer`, `tile` and `guest_wrote_ea` hooks may come from other
 * threads; a flip or a tile change is queued and taken on the render thread at its next call.
 */
#ifndef BRR_H
#define BRR_H

#include <stdint.h>
#include "brr/rsx_raw_hooks.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct brr brr;

/* Guest memory: a pointer to `size` bytes at (location, offset), or NULL where none are mapped. The renderer reads
 * them, and writes render targets and NV0039 copies into them. location is RSX_RAW_LOCATION_LOCAL or
 * RSX_RAW_LOCATION_MAIN; offset is an RSX offset in that location. */
typedef uint8_t* (*brr_guest_fn)(void* user, uint32_t location, uint32_t offset, uint32_t size);

/* A page-write watch over guest memory, such as ps3recomp's vm_watch. `watch` starts watching a range and returns an
 * epoch, or 0 when it cannot; `clean_since` returns 1 when nothing has written the range since that epoch. Without
 * one, the renderer compares guest memory with what it last saw instead. */
typedef uint64_t (*brr_watch_fn)(void* user, uint32_t location, uint32_t offset, uint32_t size);
typedef int (*brr_clean_since_fn)(void* user, uint32_t location, uint32_t offset, uint32_t size, uint64_t epoch);

typedef struct brr_desc {
    const char* title;   /* window title */
    uint32_t width;      /* window size */
    uint32_t height;
    int headless;        /* no window: flips only fill the frame that brr_read_frame returns */
    brr_guest_fn guest;  /* may be NULL: then nothing is read from or written to guest memory */
    void* guest_user;    /* passed to guest, watch and clean_since */
    brr_watch_fn watch;  /* both may be NULL */
    brr_clean_since_fn clean_since;
    /* Record every hook call and every guest-memory read to this file (brr/capture.h), or NULL. When NULL, the
     * BRR_CAPTURE environment variable is used instead, if it is set. */
    const char* capture_path;
    /* Cache compiled shaders and deterministic emitter refusals in this directory. NULL uses BRR_SHADER_CACHE
     * if non-empty. An empty string disables the disk cache even when the variable is set. */
    const char* shader_cache_dir;
} brr_desc;

/* NULL on failure, with the reason on stderr. */
brr* brr_create(const brr_desc* desc);
void brr_destroy(brr* r);

/* The table to pass to ps3recomp's rsx_raw_hooks_set. It lives as long as `r`. */
const rsx_raw_hooks* brr_hooks(brr* r);

/* Window events. Returns -1 once the window was closed, else 0. */
int brr_pump(brr* r);
/* Show the frame of the last flip in the window, scaled to fit. Headless, it only takes queued flips and tile
 * changes and submits the work so far. */
void brr_present(brr* r);

/* The frame of the last flip as RGBA8 rows, `*w` x `*h`, alpha forced to 255 (the display ignores it). Free it with
 * brr_free. Returns 0, or -1 when nothing has been flipped yet. */
int brr_read_frame(brr* r, uint32_t* w, uint32_t* h, uint8_t** rgba);
void brr_free(void* p);

/* For tests: the A8R8G8B8 value of the last colour clear, and the number of flips taken. */
uint32_t brr_last_clear_color(const brr* r);
uint32_t brr_flip_count(const brr* r);

#ifdef __cplusplus
}
#endif

#endif /* BRR_H */
