/* SPDX-License-Identifier: MPL-2.0 */
/*
 * The renderer core: the hook table, the register file, render targets, clears, flips, present and readback.
 *
 * Step 1 of docs/plan.md. Every colour target is held as RGBA8 and nothing is written back to guest memory yet;
 * both come with step 2 (render targets and memory).
 */
#include "brr/brr.h"
#include "brr/capture.h"
#include "rsx_dispatch.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BRR_MAX_TARGETS 64
#define BRR_MAX_DISPLAY 8
#define BRR_MAX_FLIPS   16
/* Display buffers come from the game: the RSX scans out at most 1920x1080, so anything past this is a bad value. */
#define BRR_MAX_DISPLAY_DIM 4096u
/* Surfaces are at most 4096x4096 on the RSX, and an antialiased one is held at up to twice that per axis. */
#define BRR_MAX_TARGET_DIM 8192u

/* NV4097 registers read here that rsx_dispatch has no getter for. */
#define REG_SURFACE_FORMAT 0x0208
#define REG_PITCH_A        0x020C
#define REG_PITCH_B        0x021C
#define REG_COLOR_TARGET   0x0220
#define REG_PITCH_Z        0x022C
#define REG_PITCH_C        0x0280
#define REG_PITCH_D        0x0284
#define REG_SCISSOR_H      0x08C0
#define REG_SCISSOR_V      0x08C4

typedef struct target {
    uint32_t location, offset, pitch, width, height;
    SDL_GPUTexture* tex;
} target;

typedef struct display_buffer {
    uint32_t set, location, offset, pitch, width, height;
} display_buffer;

struct brr {
    rsx_raw_hooks hooks;
    rsx_dispatch* rsx;
    brr_guest_fn guest;
    void* guest_user;

    int sdl_video; /* SDL_INIT_VIDEO taken, to give back */
    SDL_GPUDevice* dev;
    SDL_Window* win;
    int win_claimed;
    SDL_GPUCommandBuffer* cmd; /* open command buffer, or NULL */
    SDL_GPUTexture* paint;     /* 1x1 colour, cleared and blitted for clears smaller than the target */

    target targets[BRR_MAX_TARGETS];
    uint32_t ntargets;

    /* The frame of the last flip, display-buffer sized. */
    SDL_GPUTexture* front;
    uint32_t front_w, front_h;
    int has_frame;

    /* Shared with the threads that call `flip` and `display_buffer`. */
    SDL_Mutex* lock;
    display_buffer disp[BRR_MAX_DISPLAY];
    uint32_t flip_queue[BRR_MAX_FLIPS];
    uint32_t nflips_queued;
    SDL_AtomicInt flips_pending;

    brr_capture* cap; /* written under `lock` */

    uint32_t last_clear;
    uint32_t flips;
};

/* ---- small helpers ------------------------------------------------------------------------------------------- */

static void warn_once(int* flag, const char* msg)
{
    if (!*flag) {
        *flag = 1;
        fprintf(stderr, "[brr] %s\n", msg);
    }
}

static void record(brr* r, uint32_t type, const uint32_t* words, uint32_t nwords, const void* bytes, uint32_t nbytes)
{
    if (!r->cap) return;
    SDL_LockMutex(r->lock);
    brr_capture_write(r->cap, type, words, nwords, bytes, nbytes);
    SDL_UnlockMutex(r->lock);
}

/* Guest memory, recorded when a capture is being made. */
static const uint8_t* guest_bytes(brr* r, uint32_t location, uint32_t offset, uint32_t size)
{
    const uint8_t* p = r->guest ? r->guest(r->guest_user, location, offset, size) : NULL;
    if (p && r->cap) {
        const uint32_t w[2] = {location, offset};
        record(r, BRR_REC_MEMORY, w, 2, p, size);
    }
    return p;
}

static SDL_GPUCommandBuffer* cmd(brr* r)
{
    if (!r->cmd) r->cmd = SDL_AcquireGPUCommandBuffer(r->dev);
    return r->cmd;
}

static void submit(brr* r)
{
    if (r->cmd) SDL_SubmitGPUCommandBuffer(r->cmd);
    r->cmd = NULL;
}

static void submit_and_wait(brr* r)
{
    if (!r->cmd) return;
    SDL_GPUFence* f = SDL_SubmitGPUCommandBufferAndAcquireFence(r->cmd);
    r->cmd = NULL;
    if (f) {
        SDL_WaitForGPUFences(r->dev, true, &f, 1);
        SDL_ReleaseGPUFence(r->dev, f);
    }
}

static SDL_GPUTexture* new_texture(brr* r, uint32_t w, uint32_t h)
{
    SDL_GPUTextureCreateInfo ci;
    SDL_zero(ci);
    ci.type = SDL_GPU_TEXTURETYPE_2D;
    ci.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    ci.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    ci.width = w;
    ci.height = h;
    ci.layer_count_or_depth = 1;
    ci.num_levels = 1;
    return SDL_CreateGPUTexture(r->dev, &ci);
}

static SDL_FColor argb_to_fcolor(uint32_t argb)
{
    SDL_FColor c;
    c.a = (float)((argb >> 24) & 0xFF) / 255.0f;
    c.r = (float)((argb >> 16) & 0xFF) / 255.0f;
    c.g = (float)((argb >> 8) & 0xFF) / 255.0f;
    c.b = (float)(argb & 0xFF) / 255.0f;
    return c;
}

/* Clear a whole texture with a render pass. */
static void clear_texture(brr* r, SDL_GPUTexture* tex, SDL_FColor color)
{
    SDL_GPUColorTargetInfo ct;
    SDL_zero(ct);
    ct.texture = tex;
    ct.clear_color = color;
    ct.load_op = SDL_GPU_LOADOP_CLEAR;
    ct.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd(r), &ct, 1, NULL);
    if (pass) SDL_EndGPURenderPass(pass);
}

static void blit(brr* r, SDL_GPUTexture* src, uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh, SDL_GPUTexture* dst,
                 uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh, SDL_GPULoadOp load, SDL_GPUFilter filter)
{
    SDL_GPUBlitInfo b;
    SDL_zero(b);
    b.source.texture = src;
    b.source.x = sx;
    b.source.y = sy;
    b.source.w = sw;
    b.source.h = sh;
    b.destination.texture = dst;
    b.destination.x = dx;
    b.destination.y = dy;
    b.destination.w = dw;
    b.destination.h = dh;
    b.load_op = load;
    b.filter = filter;
    SDL_BlitGPUTexture(cmd(r), &b);
}

/* ---- render targets ------------------------------------------------------------------------------------------ */

static target* find_target(brr* r, uint32_t location, uint32_t offset)
{
    for (uint32_t i = 0; i < r->ntargets; i++)
        if (r->targets[i].location == location && r->targets[i].offset == offset) return &r->targets[i];
    return NULL;
}

/* The target at (location, offset), made or grown to at least w x h. Contents survive growing. A target enters the
 * list only once its texture exists. */
static target* get_target(brr* r, uint32_t location, uint32_t offset, uint32_t pitch, uint32_t w, uint32_t h)
{
    target* t = find_target(r, location, offset);
    if (t && t->width >= w && t->height >= h) {
        t->pitch = pitch;
        return t;
    }
    if (w > BRR_MAX_TARGET_DIM || h > BRR_MAX_TARGET_DIM) {
        static int warned;
        warn_once(&warned, "a render target larger than 8192x8192 was asked for; it is not drawn");
        return NULL;
    }
    if (!t && r->ntargets == BRR_MAX_TARGETS) {
        static int full;
        warn_once(&full, "more render targets than BRR_MAX_TARGETS; the extra ones are not drawn");
        return NULL;
    }
    const uint32_t nw = t ? SDL_max(w, t->width) : w, nh = t ? SDL_max(h, t->height) : h;
    SDL_GPUTexture* tex = new_texture(r, nw, nh);
    if (!tex) {
        fprintf(stderr, "[brr] render target %ux%u: %s\n", nw, nh, SDL_GetError());
        return NULL;
    }
    if (!t) {
        t = &r->targets[r->ntargets++];
        SDL_zerop(t);
        t->location = location;
        t->offset = offset;
    }
    clear_texture(r, tex, argb_to_fcolor(0));
    if (t->tex) {
        SDL_GPUCopyPass* cp = SDL_BeginGPUCopyPass(cmd(r));
        SDL_GPUTextureLocation from, to;
        SDL_zero(from);
        SDL_zero(to);
        from.texture = t->tex;
        to.texture = tex;
        SDL_CopyGPUTextureToTexture(cp, &from, &to, t->width, t->height, 1, false);
        SDL_EndGPUCopyPass(cp);
        SDL_ReleaseGPUTexture(r->dev, t->tex);
    }
    t->tex = tex;
    t->width = nw;
    t->height = nh;
    t->pitch = pitch;
    return t;
}

/* ---- clears -------------------------------------------------------------------------------------------------- */

/* CLEAR_SURFACE. The area is the scissor intersected with the surface clip, as Mesa's nv30 driver bounds a
 * clear with SCISSOR_HORIZ/VERT (src/gallium/drivers/nouveau/nv30/nv30_clear.c). */
static void on_clear(void* user, const rsx_dispatch* rsx, u32 mask)
{
    brr* r = (brr*)user;
    static int warned_zs, warned_mask;
    if (mask & (RSX_CLEAR_DEPTH | RSX_CLEAR_STENCIL))
        warn_once(&warned_zs, "depth and stencil clears are not done yet (step 2: render targets and memory)");
    const u32 color_bits = mask & 0xF0u;
    if (!color_bits) return;
    if (color_bits != 0xF0u) {
        warn_once(&warned_mask, "a clear of only some colour channels is not done yet; such clears are skipped");
        return;
    }

    rsx_dsp_surface s;
    rsx_dsp_get_surface(rsx, &s);
    const u32 sh = rsx_dsp_reg(rsx, REG_SCISSOR_H), sv = rsx_dsp_reg(rsx, REG_SCISSOR_V);
    /* The scissor is in pixels; the clip is already at sample resolution for an antialiased surface. */
    const u32 x0 = SDL_max(s.clip_x, (sh & 0xFFFFu) * s.aa_sx);
    const u32 y0 = SDL_max(s.clip_y, (sv & 0xFFFFu) * s.aa_sy);
    const u32 x1 = SDL_min(s.clip_x + s.clip_w, ((sh & 0xFFFFu) + (sh >> 16)) * s.aa_sx);
    const u32 y1 = SDL_min(s.clip_y + s.clip_h, ((sv & 0xFFFFu) + (sv >> 16)) * s.aa_sy);
    const u32 argb = rsx_dsp_clear_color(rsx);
    r->last_clear = argb;
    if (x1 <= x0 || y1 <= y0) return;

    const SDL_FColor c = argb_to_fcolor(argb);
    int painted = 0;
    for (u32 i = 0; i < 4; i++) {
        if (!(s.color_target & (1u << i))) continue;
        target* t = get_target(r, s.color_location[i], s.color_offset[i], s.color_pitch[i], s.clip_x + s.clip_w,
                               s.clip_y + s.clip_h);
        if (!t) continue;
        if (x0 == 0 && y0 == 0 && x1 >= t->width && y1 >= t->height) {
            clear_texture(r, t->tex, c);
            continue;
        }
        if (!painted) {
            clear_texture(r, r->paint, c);
            painted = 1;
        }
        blit(r, r->paint, 0, 0, 1, 1, t->tex, x0, y0, x1 - x0, y1 - y0, SDL_GPU_LOADOP_LOAD, SDL_GPU_FILTER_NEAREST);
    }
}

/* ---- flips --------------------------------------------------------------------------------------------------- */

/* The front frame from guest memory, for a display buffer no render target covers: A8R8G8B8, big-endian. */
static void front_from_guest(brr* r, const display_buffer* d)
{
    /* take_flip keeps width and height within BRR_MAX_DISPLAY_DIM, so row_bytes and row_bytes * rows fit in 32 bits;
     * the span over the game's pitch is checked in 64. */
    const uint32_t rows = d->height, row_bytes = d->width * 4u;
    const uint64_t span = (uint64_t)d->pitch * (rows - 1u) + row_bytes;
    const uint8_t* src = (d->pitch >= row_bytes && span <= 0xFFFFFFFFu)
                             ? guest_bytes(r, d->location, d->offset, (uint32_t)span)
                             : NULL;
    if (!src) {
        static int warned;
        warn_once(&warned, "a flipped display buffer is neither a render target nor readable guest memory; "
                           "it shows as black");
        clear_texture(r, r->front, argb_to_fcolor(0xFF000000u));
        return;
    }
    SDL_GPUTransferBufferCreateInfo ti;
    SDL_zero(ti);
    ti.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    ti.size = row_bytes * rows;
    SDL_GPUTransferBuffer* tb = SDL_CreateGPUTransferBuffer(r->dev, &ti);
    uint8_t* dst = tb ? (uint8_t*)SDL_MapGPUTransferBuffer(r->dev, tb, false) : NULL;
    if (!dst) {
        if (tb) SDL_ReleaseGPUTransferBuffer(r->dev, tb);
        return;
    }
    for (uint32_t y = 0; y < rows; y++) {
        const uint8_t* s = src + (size_t)y * d->pitch;
        uint8_t* o = dst + (size_t)y * row_bytes;
        for (uint32_t x = 0; x < d->width; x++, s += 4, o += 4) {
            o[0] = s[1];
            o[1] = s[2];
            o[2] = s[3];
            o[3] = 0xFF;
        }
    }
    SDL_UnmapGPUTransferBuffer(r->dev, tb);
    SDL_GPUCopyPass* cp = SDL_BeginGPUCopyPass(cmd(r));
    SDL_GPUTextureTransferInfo src_info;
    SDL_GPUTextureRegion region;
    SDL_zero(src_info);
    SDL_zero(region);
    src_info.transfer_buffer = tb;
    src_info.pixels_per_row = d->width;
    src_info.rows_per_layer = rows;
    region.texture = r->front;
    region.w = d->width;
    region.h = rows;
    region.d = 1;
    SDL_UploadToGPUTexture(cp, &src_info, &region, false);
    SDL_EndGPUCopyPass(cp);
    SDL_ReleaseGPUTransferBuffer(r->dev, tb);
}

static void take_flip(brr* r, uint32_t id)
{
    display_buffer d;
    SDL_zero(d);
    SDL_LockMutex(r->lock);
    if (id < BRR_MAX_DISPLAY) d = r->disp[id];
    SDL_UnlockMutex(r->lock);
    r->flips++;
    if (!d.set || !d.width || !d.height) {
        static int warned;
        warn_once(&warned, "a flip names a display buffer that was never set; it is ignored");
        return;
    }
    if (d.width > BRR_MAX_DISPLAY_DIM || d.height > BRR_MAX_DISPLAY_DIM) {
        static int warned;
        warn_once(&warned, "a flip names a display buffer larger than 4096x4096; it is ignored");
        return;
    }
    if (!r->front || r->front_w != d.width || r->front_h != d.height) {
        if (r->front) SDL_ReleaseGPUTexture(r->dev, r->front);
        r->front = new_texture(r, d.width, d.height);
        if (!r->front) {
            fprintf(stderr, "[brr] display frame %ux%u: %s\n", d.width, d.height, SDL_GetError());
            r->front_w = r->front_h = 0;
            r->has_frame = 0;
            return;
        }
        r->front_w = d.width;
        r->front_h = d.height;
    }
    const target* t = find_target(r, d.location, d.offset);
    if (t) {
        const uint32_t w = SDL_min(d.width, t->width), h = SDL_min(d.height, t->height);
        if (w < d.width || h < d.height) clear_texture(r, r->front, argb_to_fcolor(0xFF000000u));
        blit(r, t->tex, 0, 0, w, h, r->front, 0, 0, w, h, SDL_GPU_LOADOP_LOAD, SDL_GPU_FILTER_NEAREST);
    } else {
        front_from_guest(r, &d);
    }
    r->has_frame = 1;
}

/* Flips queued by any thread, taken in order on the render thread. */
static void take_flips(brr* r)
{
    if (!SDL_GetAtomicInt(&r->flips_pending)) return;
    uint32_t q[BRR_MAX_FLIPS], n;
    SDL_LockMutex(r->lock);
    n = r->nflips_queued;
    memcpy(q, r->flip_queue, n * sizeof q[0]);
    r->nflips_queued = 0;
    SDL_SetAtomicInt(&r->flips_pending, 0);
    SDL_UnlockMutex(r->lock);
    /* A flip is recorded where it is taken, not where it was queued: then it sits between the same methods in the
     * capture as it did here, after the guest memory it read, and replay takes it at the same point. */
    for (uint32_t i = 0; i < n; i++) {
        take_flip(r, q[i]);
        record(r, BRR_REC_FLIP, &q[i], 1, NULL, 0);
    }
}

/* ---- hooks --------------------------------------------------------------------------------------------------- */

static void hook_method(void* user, uint32_t method, uint32_t arg)
{
    brr* r = (brr*)user;
    take_flips(r);
    /* Subchannels 0 and 1 carry the 3D engine (ps3recomp's walker routes them so, unless GCM_SUBCH1_2D is set).
     * The 2D engines and the driver methods on the others move here in step 2. */
    if ((method >> 13) <= 1u) rsx_dispatch_method(r->rsx, method & 0x1FFCu, arg);
    const uint32_t w[2] = {method, arg};
    record(r, BRR_REC_METHOD, w, 2, NULL, 0);
}

static void hook_flip(void* user, uint32_t buffer_id)
{
    brr* r = (brr*)user;
    SDL_LockMutex(r->lock);
    if (r->nflips_queued == BRR_MAX_FLIPS) {
        /* The render thread has fallen far behind; the oldest flip is the one that no longer matters. */
        memmove(r->flip_queue, r->flip_queue + 1, (BRR_MAX_FLIPS - 1) * sizeof r->flip_queue[0]);
        r->nflips_queued--;
    }
    r->flip_queue[r->nflips_queued++] = buffer_id;
    SDL_SetAtomicInt(&r->flips_pending, 1);
    SDL_UnlockMutex(r->lock);
}

static void hook_display_buffer(void* user, uint32_t id, uint32_t location, uint32_t offset, uint32_t pitch,
                                uint32_t width, uint32_t height)
{
    brr* r = (brr*)user;
    if (id >= BRR_MAX_DISPLAY) return;
    SDL_LockMutex(r->lock);
    r->disp[id] = (display_buffer){1, location, offset, pitch, width, height};
    const uint32_t w[6] = {id, location, offset, pitch, width, height};
    if (r->cap) brr_capture_write(r->cap, BRR_REC_DISPLAY_BUFFER, w, 6, NULL, 0);
    SDL_UnlockMutex(r->lock);
}

/* Labels and reports wait for the GPU, and render targets are written back, from step 2 on. */
static void hook_sync(void* user, uint32_t site, uint32_t arg)
{
    brr* r = (brr*)user;
    take_flips(r);
    const uint32_t w[2] = {site, arg};
    record(r, BRR_REC_SYNC, w, 2, NULL, 0);
}

static uint32_t hook_report_value(void* user, uint32_t type, uint32_t offset, uint32_t walker_value)
{
    brr* r = (brr*)user;
    const uint32_t w[3] = {type, offset, walker_value};
    record(r, BRR_REC_REPORT, w, 3, NULL, 0);
    return walker_value; /* occlusion counts come in step 6 */
}

static void hook_guest_read(void* user, uint32_t location, uint32_t offset, uint32_t pitch, uint32_t row_bytes,
                            uint32_t rows)
{
    const uint32_t w[5] = {location, offset, pitch, row_bytes, rows};
    record((brr*)user, BRR_REC_GUEST_READ, w, 5, NULL, 0);
}

static void hook_guest_wrote(void* user, uint32_t location, uint32_t offset, uint32_t pitch, uint32_t row_bytes,
                             uint32_t rows)
{
    const uint32_t w[5] = {location, offset, pitch, row_bytes, rows};
    record((brr*)user, BRR_REC_GUEST_WROTE, w, 5, NULL, 0);
}

static void hook_guest_wrote_ea(void* user, uint32_t ea, uint32_t size)
{
    const uint32_t w[2] = {ea, size};
    record((brr*)user, BRR_REC_GUEST_WROTE_EA, w, 2, NULL, 0);
}

static void hook_idle(void* user, uint32_t why)
{
    brr* r = (brr*)user;
    take_flips(r);
    submit(r);
    record(r, BRR_REC_IDLE, &why, 1, NULL, 0);
}

/* ---- lifecycle ----------------------------------------------------------------------------------------------- */

/* Registers rsx_dispatch_init leaves at 0 whose RSX reset value is not 0. Values from RPCS3's reset image
 * (rpcs3/Emu/RSX/rsx_methods.cpp), used as a reference for the numbers only. */
static void seed_reset_state(rsx_dispatch* rsx)
{
    static const u32 seeds[][2] = {
        {REG_SURFACE_FORMAT, 0x121u},  {REG_PITCH_A, 0x40u},          {REG_PITCH_B, 0x40u},
        {REG_PITCH_Z, 0x40u},          {REG_PITCH_C, 0x40u},          {REG_PITCH_D, 0x40u},
        {REG_COLOR_TARGET, 0x1u},      {REG_SCISSOR_H, 0x10000000u}, {REG_SCISSOR_V, 0x10000000u},
    };
    for (size_t i = 0; i < SDL_arraysize(seeds); i++) rsx->regs[seeds[i][0] >> 2] = seeds[i][1];
}

brr* brr_create(const brr_desc* desc)
{
    brr* r = (brr*)calloc(1, sizeof *r);
    if (!r) return NULL;
    r->guest = desc->guest;
    r->guest_user = desc->guest_user;
    r->lock = SDL_CreateMutex();
    r->rsx = (rsx_dispatch*)malloc(sizeof *r->rsx);
    if (!r->lock || !r->rsx) goto fail;

    rsx_dispatch_sink sink;
    SDL_zero(sink);
    sink.user = r;
    sink.clear = on_clear;
    rsx_dispatch_init(r->rsx, &sink);
    seed_reset_state(r->rsx);

    /* SDL3 creates a GPU device only with its video subsystem up, window or not. */
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        fprintf(stderr, "[brr] SDL video: %s\n", SDL_GetError());
        goto fail;
    }
    r->sdl_video = 1;
    r->dev = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_DXIL | SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_MSL,
                                 false, NULL);
    if (!r->dev) {
        fprintf(stderr, "[brr] GPU device: %s\n", SDL_GetError());
        goto fail;
    }
    fprintf(stderr, "[brr] GPU driver: %s\n", SDL_GetGPUDeviceDriver(r->dev));
    if (!desc->headless) {
        r->win = SDL_CreateWindow(desc->title ? desc->title : "BaiserRSXRenderer", (int)desc->width,
                                  (int)desc->height, SDL_WINDOW_RESIZABLE);
        r->win_claimed = r->win && SDL_ClaimWindowForGPUDevice(r->dev, r->win);
        if (!r->win_claimed) {
            fprintf(stderr, "[brr] window: %s\n", SDL_GetError());
            goto fail;
        }
    }
    r->paint = new_texture(r, 1, 1);
    if (!r->paint) {
        fprintf(stderr, "[brr] GPU texture: %s\n", SDL_GetError());
        goto fail;
    }

    const char* cap = desc->capture_path ? desc->capture_path : SDL_getenv("BRR_CAPTURE");
    if (cap && *cap) {
        r->cap = brr_capture_open(cap);
        if (!r->cap) fprintf(stderr, "[brr] cannot write the capture %s\n", cap);
    }

    r->hooks.abi = RSX_RAW_HOOKS_ABI;
    r->hooks.size = (uint32_t)sizeof r->hooks;
    r->hooks.user = r;
    r->hooks.method = hook_method;
    r->hooks.flip = hook_flip;
    r->hooks.display_buffer = hook_display_buffer;
    r->hooks.sync = hook_sync;
    r->hooks.report_value = hook_report_value;
    r->hooks.guest_read = hook_guest_read;
    r->hooks.guest_wrote = hook_guest_wrote;
    r->hooks.guest_wrote_ea = hook_guest_wrote_ea;
    r->hooks.idle = hook_idle;
    return r;

fail:
    brr_destroy(r);
    return NULL;
}

void brr_destroy(brr* r)
{
    if (!r) return;
    if (r->dev) {
        submit_and_wait(r);
        for (uint32_t i = 0; i < r->ntargets; i++) SDL_ReleaseGPUTexture(r->dev, r->targets[i].tex);
        if (r->front) SDL_ReleaseGPUTexture(r->dev, r->front);
        if (r->paint) SDL_ReleaseGPUTexture(r->dev, r->paint);
        if (r->win_claimed) SDL_ReleaseWindowFromGPUDevice(r->dev, r->win);
        SDL_DestroyGPUDevice(r->dev);
    }
    if (r->win) SDL_DestroyWindow(r->win);
    if (r->sdl_video) SDL_QuitSubSystem(SDL_INIT_VIDEO);
    brr_capture_close(r->cap);
    if (r->lock) SDL_DestroyMutex(r->lock);
    free(r->rsx);
    free(r);
}

const rsx_raw_hooks* brr_hooks(brr* r) { return &r->hooks; }

int brr_pump(brr* r)
{
    int closed = 0;
    SDL_Event e;
    while (r->win && SDL_PollEvent(&e)) {
        if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) closed = 1;
    }
    return closed ? -1 : 0;
}

void brr_present(brr* r)
{
    take_flips(r);
    if (!r->win) {
        submit(r);
        return;
    }
    SDL_GPUTexture* sw = NULL;
    Uint32 sw_w = 0, sw_h = 0;
    if (!SDL_WaitAndAcquireGPUSwapchainTexture(cmd(r), r->win, &sw, &sw_w, &sw_h) || !sw) {
        submit(r); /* minimised: nothing to draw into */
        return;
    }
    if (!r->has_frame) {
        clear_texture(r, sw, argb_to_fcolor(0xFF000000u));
    } else {
        /* Fit the frame in the window, keeping its shape; the rest is black. */
        uint32_t w = sw_w, h = (uint32_t)((uint64_t)sw_w * r->front_h / r->front_w);
        if (h > sw_h) {
            h = sw_h;
            w = (uint32_t)((uint64_t)sw_h * r->front_w / r->front_h);
        }
        if (!w) w = 1;
        if (!h) h = 1;
        SDL_GPUBlitInfo b;
        SDL_zero(b);
        b.source.texture = r->front;
        b.source.w = r->front_w;
        b.source.h = r->front_h;
        b.destination.texture = sw;
        b.destination.x = (sw_w - w) / 2;
        b.destination.y = (sw_h - h) / 2;
        b.destination.w = w;
        b.destination.h = h;
        b.load_op = SDL_GPU_LOADOP_CLEAR;
        b.clear_color = argb_to_fcolor(0xFF000000u);
        b.filter = SDL_GPU_FILTER_LINEAR;
        SDL_BlitGPUTexture(cmd(r), &b);
    }
    submit(r);
}

int brr_read_frame(brr* r, uint32_t* w, uint32_t* h, uint8_t** rgba)
{
    take_flips(r);
    if (!r->has_frame) {
        submit(r);
        return -1;
    }
    const uint32_t bytes = r->front_w * r->front_h * 4u;
    SDL_GPUTransferBufferCreateInfo ti;
    SDL_zero(ti);
    ti.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    ti.size = bytes;
    SDL_GPUTransferBuffer* tb = SDL_CreateGPUTransferBuffer(r->dev, &ti);
    if (!tb) return -1;
    SDL_GPUCopyPass* cp = cmd(r) ? SDL_BeginGPUCopyPass(cmd(r)) : NULL;
    if (!cp) {
        SDL_ReleaseGPUTransferBuffer(r->dev, tb);
        return -1;
    }
    SDL_GPUTextureRegion region;
    SDL_GPUTextureTransferInfo dst;
    SDL_zero(region);
    SDL_zero(dst);
    region.texture = r->front;
    region.w = r->front_w;
    region.h = r->front_h;
    region.d = 1;
    dst.transfer_buffer = tb;
    dst.pixels_per_row = r->front_w;
    dst.rows_per_layer = r->front_h;
    SDL_DownloadFromGPUTexture(cp, &region, &dst);
    SDL_EndGPUCopyPass(cp);
    submit_and_wait(r);
    const uint8_t* src = (const uint8_t*)SDL_MapGPUTransferBuffer(r->dev, tb, false);
    uint8_t* out = src ? (uint8_t*)malloc(bytes) : NULL;
    if (out) {
        memcpy(out, src, bytes);
        for (uint32_t i = 3; i < bytes; i += 4) out[i] = 0xFF;
    }
    if (src) SDL_UnmapGPUTransferBuffer(r->dev, tb);
    SDL_ReleaseGPUTransferBuffer(r->dev, tb);
    if (!out) return -1;
    *w = r->front_w;
    *h = r->front_h;
    *rgba = out;
    return 0;
}

void brr_free(void* p) { free(p); }

uint32_t brr_last_clear_color(const brr* r) { return r->last_clear; }
uint32_t brr_flip_count(const brr* r) { return r->flips; }
