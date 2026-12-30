/* SPDX-License-Identifier: MIT */
/*
 * rsx_raw_hooks: how ps3recomp's FIFO walker hands a renderer the raw RSX command stream.
 *
 * This file is part of BaiserRSXRenderer, and the same file is added to ps3recomp (libs/video/rsx_raw_hooks.h) by
 * BaiserRSXRenderer's patch set. It is under the MIT licence so that ps3recomp can carry it as it is:
 *
 * Copyright (c) 2026 BaiserRSXRenderer contributors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
 * documentation files (the "Software"), to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to the following conditions:
 * The above copyright notice and this permission notice shall be included in all copies or substantial portions of
 * the Software.
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
 * WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
 * COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * The walker keeps the FIFO itself: get/put, JUMP/CALL/RET, the semaphores and labels, flip status. The renderer gets:
 * - every method the walker decodes, in FIFO order (NV406E semaphore words excepted: a release arrives as `sync`);
 * - flips, display-buffer changes and tile bindings;
 * - a call before each guest-visible write that the game may order against GPU output (`sync`);
 * - the CPU copies the walker makes in RSX memory on the game's behalf, and SPU writes into guest memory.
 *
 * Threads: `method`, `sync`, `report_value`, `guest_read`, `guest_wrote` and `idle` run on the walker thread, with
 * the FIFO lock held. `flip` and `display_buffer` also come from guest PPU threads (cellGcmSetFlipCommand,
 * cellGcmSetDisplayBuffer), and `tile` comes from them only. `guest_wrote_ea` comes from SPU threads. Any pointer may
 * be NULL.
 */
#ifndef RSX_RAW_HOOKS_H
#define RSX_RAW_HOOKS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bumped when a field changes meaning. New fields are only ever appended, and `size` says which ones a table has. */
#define RSX_RAW_HOOKS_ABI 1

/* `sync` sites: the write that follows the call. */
#define RSX_RAW_SYNC_SEMAPHORE_RELEASE 1 /* NV406E SEMAPHORE_RELEASE; arg = the label's offset           */
#define RSX_RAW_SYNC_BACKEND_RELEASE   2 /* NV4097 0x1D70/0x1D74 semaphore release; arg = the method   */
#define RSX_RAW_SYNC_NOTIFY            3 /* NV4097 NOTIFY 0x0104; arg = its data word                   */
#define RSX_RAW_SYNC_REPORT            4 /* NV4097 GET_REPORT 0x1800; arg = its data word               */
#define RSX_RAW_SYNC_REFERENCE         5 /* NV406E SET_REFERENCE 0x0050 (published later); arg = value  */
#define RSX_RAW_SYNC_USER_COMMAND      6 /* GCM user command 0xEB00/0xEB04, before the guest handler; arg = its data */

/* RSX memory locations. */
#define RSX_RAW_LOCATION_LOCAL 0
#define RSX_RAW_LOCATION_MAIN  1

typedef struct rsx_raw_hooks {
    uint32_t abi;  /* RSX_RAW_HOOKS_ABI */
    uint32_t size; /* sizeof(rsx_raw_hooks) as the renderer was built */
    void* user;

    /* One data word: method = (subchannel << 13) | method offset, as the walker decoded it. */
    void (*method)(void* user, uint32_t method, uint32_t arg);
    /* The display now shows this buffer. */
    void (*flip)(void* user, uint32_t buffer_id);
    /* cellGcmSetDisplayBuffer, and the replay of earlier ones when the table is set. */
    void (*display_buffer)(void* user, uint32_t id, uint32_t location, uint32_t offset, uint32_t pitch,
                           uint32_t width, uint32_t height);
    /* Called before the write named by `site`. */
    void (*sync)(void* user, uint32_t site, uint32_t arg);
    /* GET_REPORT: the value to store. `walker_value` is what the walker would store (0xFFFF for ZPASS). */
    uint32_t (*report_value)(void* user, uint32_t type, uint32_t offset, uint32_t walker_value);
    /* Around a CPU copy the walker makes in RSX memory: before it reads, after it writes. */
    void (*guest_read)(void* user, uint32_t location, uint32_t offset, uint32_t pitch, uint32_t row_bytes,
                       uint32_t rows);
    void (*guest_wrote)(void* user, uint32_t location, uint32_t offset, uint32_t pitch, uint32_t row_bytes,
                        uint32_t rows);
    /* An SPU DMA PUT landed at [ea, ea + size). */
    void (*guest_wrote_ea)(void* user, uint32_t ea, uint32_t size);
    /* The walker stopped this pass: caught up, parked, waiting, or at a flip. `why` is 0 for now. */
    void (*idle)(void* user, uint32_t why);
    /* cellGcmSetTile, cellGcmBindTile, cellGcmUnbindTile, and the replay of bound tiles when the table is set: tile
     * `index` (0-14) now covers [offset, offset + size) at `location`, `pitch` bytes a row, from bank `bank` (0-3).
     * A size or pitch of 0 means the tile is unbound. A tile over main memory changes where the RSX keeps each byte
     * of it; one over local memory changes nothing the CPU or SPUs see. */
    void (*tile)(void* user, uint32_t index, uint32_t location, uint32_t offset, uint32_t size, uint32_t pitch,
                 uint32_t bank);
} rsx_raw_hooks;

/* Sets the table, which may happen while the walker and guest threads run: hooks start at the next call that loads
 * it. NULL removes the table, but a hook already running on another thread may still finish, so the table and its
 * `user` must outlive the process or every thread that calls hooks. Returns 0, or -1 if `abi` does not match. */
int rsx_raw_hooks_set(const rsx_raw_hooks* hooks);

#ifdef __cplusplus
}
#endif

#endif /* RSX_RAW_HOOKS_H */
