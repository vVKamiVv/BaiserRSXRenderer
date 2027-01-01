/* SPDX-License-Identifier: MPL-2.0 */
/*
 * The renderer core: the hook table, the register file, render targets and their guest memory, tiles, clears,
 * draws, NV0039 copies, the shader dump, flips, present and readback.
 *
 * Render targets follow docs/plan.md, "Correct by default": each is held in its own format (surface.h), loaded from
 * guest memory when it is new or something else wrote that memory, and written back wherever something outside the
 * GPU can read it.
 */
#include "brr/brr.h"
#include "brr/capture.h"
#include "pipeline.h"
#include "rsx_dispatch.h"
#include "rsx_tiling.h"
#include "shaders/shaders.h"
#include "state.h"
#include "surface.h"
#include "vertex.h"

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
/* Local targets this small, colour or depth, are written back at each label too (docs/plan.md, "Correct by
 * default"). */
#define BRR_SMALL_TARGET 4096u

/* The engines a FIFO subchannel can drive, by the object bound to it with SET_OBJECT (method 0). */
enum { OBJ_NONE, OBJ_NV4097, OBJ_NV0039, OBJ_NV3062, OBJ_NV309E, OBJ_NV308A, OBJ_NV3089, OBJ_DRIVER };
#define BRR_MAX_PAINT 8 /* one per host texture format surface.h uses */

/* NV4097 registers read or seeded here by number. */
#define REG_SURFACE_FORMAT 0x0208
#define REG_PITCH_A        0x020C
#define REG_PITCH_B        0x021C
#define REG_COLOR_TARGET   0x0220
#define REG_PITCH_Z        0x022C
#define REG_PITCH_C        0x0280
#define REG_PITCH_D        0x0284
#define REG_WINDOW_OFFSET  0x02B8 /* x in bits 0-15, y in 16-31 */
#define REG_SCISSOR_H      0x08C0
#define REG_SCISSOR_V      0x08C4
#define REG_SHADER_PROGRAM 0x08E4 /* bits 0-1: 1 local, 2 main; the rest the offset; raw 0: no program */
#define REG_CONTROL0       0x03B0 /* bit 12: float depth (RPCS3, rpcs3/Emu/RSX/rsx_decode.h) */
#define REG_FOG_MODE          0x08CC
#define REG_TEX_COORD_CONTROL 0x0B40 /* one for each of the ten texture coordinates */
#define REG_TWO_SIDE_LIGHT    0x142C
#define REG_FREQUENCY_DIVIDER 0x1FC0 /* FREQUENCY_DIVIDER_OPERATION: a bit per attribute, 1 modulo, 0 division */

/* Depth-target pipelines, by what they do (the shaders are in src/shaders): */
enum {
    ZS_CLEAR_Z,                    /* depth clear */
    ZS_CLEAR_S,                    /* stencil clear */
    ZS_CLEAR_ZS,                   /* both */
    ZS_LOAD,                       /* guest depth in, stencil to 0 */
    ZS_LOAD_BIT0,                  /* + i: stencil bit i in */
    ZS_PACK_BIT0 = ZS_LOAD_BIT0 + 8, /* + i: stencil bit i out, into an R8 colour target */
    ZS_KINDS = ZS_PACK_BIT0 + 8
};
#define ZS_FORMATS 4 /* D16, D32, D24S8 and D32S8 */

/* One row of a target: guest memory as the renderer last saw it, and the pixels [x0, x1) the GPU drew that guest
 * memory doesn't have yet (none while x1 is 0). */
typedef struct row_state {
    uint64_t hash;
    uint16_t x0, x1;
} row_state;

typedef struct target {
    uint32_t location, offset, pitch, width, height; /* width and height in samples for an antialiased surface */
    const brr_surface_format* fmt;
    SDL_GPUTexture* tex;
    /* The bounds of the rows' drawn pixels: [dx0, dx1) x [dy0, dy1), none while dx1 is 0. */
    uint32_t dx0, dy0, dx1, dy1;
    row_state* rows; /* `height` of them; the hashes are valid while `known` */
    int known;
    uint64_t epoch; /* the page-write watch's epoch for that look, or 0 */
    int stale;      /* something may have written the memory since the look, whatever the epoch says */
    /* How its pixels lie in guest memory, TL_*. A swizzled target and a tiled one have `lin`: their rows as the RSX
     * sees them, in order and `pitch` apart, which target_mem fills. A swizzled target also has the index bits that
     * hold x and y (brr_swizzle_masks); its pitch is its row size: rows are packed. */
    uint8_t layout;
    uint8_t* lin;
    uint32_t swz_x, swz_y;
} target;

enum {
    TL_LINEAR,   /* rows `pitch` apart */
    TL_SWIZZLED, /* SURFACE_FORMAT type 2: pixels in 2D Morton order */
    TL_TILED     /* rows `pitch` apart as the RSX sees them, over a tile in main memory (rsx_tiling.h) */
};

typedef struct display_buffer {
    uint32_t set, location, offset, pitch, width, height;
} display_buffer;

/* Vertices [first, first + count) of a draw: DRAW_ARRAYS and DRAW_INDEX_ARRAY name at most 256 at a time, and a
 * primitive can go on from one batch to the next. */
typedef struct batch {
    uint32_t first, count;
} batch;

typedef enum vertex_source { VERTS_NONE, VERTS_ARRAYS, VERTS_INDEXED, VERTS_INLINE, VERTS_IMMEDIATE } vertex_source;

/* What the open VERTEX_BEGIN_END has been given, drawn at its end. */
typedef struct vertex_list {
    uint32_t prim;
    vertex_source source;
    int failed; /* too many, or out of memory: the draw is skipped */
    batch* batches;
    uint32_t nbatches, batch_cap;
    float (*imm)[16][4]; /* all attributes at each immediate vertex */
    uint32_t nimm, imm_cap;
    const uint8_t* inl; /* INLINE_ARRAY's stream */
    uint32_t inl_bytes, ninline;
    uint32_t dropped; /* the dispatcher's count of lost streams, at BEGIN */
} vertex_list;

#define BRR_MAX_VERTICES   (4u << 20)
#define BRR_MAX_IMMEDIATE  (1u << 18) /* each takes 256 bytes */
#define BRR_MAX_SPREAD     (64u << 20) /* bytes from a draw's first vertex or index in guest memory to its last */
#define BRR_DRAW_BYTES     (64u << 10) /* of GPU memory beside vertices, at most: uniforms, descriptors, commands */
#define BRR_GEOMETRY_BYTES (4u << 20) /* the least size of a submission's vertex and index block */

struct brr {
    rsx_raw_hooks hooks;
    rsx_dispatch* rsx;
    uint8_t bound[8];              /* the object on each subchannel, OBJ_* */
    uint32_t nv0039[0x0330u / 4u]; /* NV0039 registers, by method offset */
    brr_guest_fn guest;
    void* guest_user;
    brr_watch_fn watch;
    brr_clean_since_fn clean_since;

    int sdl_video; /* SDL_INIT_VIDEO taken, to give back */
    SDL_GPUDevice* dev;
    SDL_Window* win;
    int win_claimed;
    SDL_GPUCommandBuffer* cmd; /* open command buffer, or NULL */
    /* 1x1 textures, one per format, cleared and blitted for clears smaller than the target */
    SDL_GPUTexture* paint[BRR_MAX_PAINT];
    SDL_GPUTextureFormat paint_fmt[BRR_MAX_PAINT];

    /* Depth targets go through shaders: SDL3's Vulkan backend copies depth and stencil to and from buffers both at
     * once, which Vulkan forbids, and Direct3D 12 copies depth only as whole subresources. Made at the first depth
     * clear or draw: zs_state 1 when ready, -1 when this GPU can't have them. */
    int zs_state;
    int no_d24s8;
    float bias_unit; /* what a depth offset is multiplied by for this driver */
    SDL_GPUShader* sh[4]; /* fullscreen, const, load, pack */
    SDL_GPUSampler* nearest;
    SDL_GPUGraphicsPipeline* pack_pipe;
    SDL_GPUTextureFormat zs_fmt[ZS_FORMATS];
    SDL_GPUGraphicsPipeline* zs_pipe[ZS_FORMATS][ZS_KINDS];

    vertex_list verts;
    brr_pipelines* pipelines; /* made at the first draw */
    char* shader_cache_dir;
    SDL_GPUTexture* white;    /* 1x1, for textures that are not done yet */
    /* The vertices and indices of the open command buffer's draws, written at geo_map and uploaded before it runs. */
    SDL_GPUCommandBuffer* geo_cmd;
    SDL_GPUTransferBuffer* geo_up;
    SDL_GPUBuffer* geo;
    uint8_t* geo_map; /* NULL when there is no block */
    uint32_t geo_size, geo_used;

    target targets[BRR_MAX_TARGETS];
    uint32_t ntargets;
    rsx_tile tiles[RSX_TILE_COUNT]; /* the bound tiles over main memory, by index; size 0 when unbound */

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
    /* Tile changes, which come from guest threads: each changed tile's hook arguments, index first, and a bit per
     * changed tile. take_tiles applies them to `tiles` on the render thread. */
    uint32_t tile_queue[RSX_TILE_COUNT][6];
    uint32_t tiles_queued;
    SDL_AtomicInt tiles_pending;

    brr_capture* cap; /* written under `lock` */

    int dump;             /* BRR_SHADER_DUMP is set */
    uint64_t dumped[256]; /* ids of the programs printed so far */
    uint32_t ndumped;

    uint64_t cmd_bytes; /* transient GPU memory the open command buffer holds (spent) */
    uint32_t cmd_samplers; /* sampler bindings in the open command buffer (samplers) */
    uint64_t gpu_bytes; /* the same of those submitted since budget_fence */
    SDL_GPUFence* budget_fence;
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
static uint8_t* guest_bytes(brr* r, uint32_t location, uint32_t offset, uint32_t size)
{
    uint8_t* p = r->guest ? r->guest(r->guest_user, location, offset, size) : NULL;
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

/* The draws' vertices go up in a command buffer of their own, submitted first: a copy can't stand inside a render
 * pass, and this way none has to be ended for one. */
static void upload_geometry(brr* r)
{
    if (!r->geo_map) return;
    SDL_UnmapGPUTransferBuffer(r->dev, r->geo_up);
    SDL_GPUCopyPass* cp = SDL_BeginGPUCopyPass(r->geo_cmd);
    const SDL_GPUTransferBufferLocation from = {r->geo_up, 0};
    const SDL_GPUBufferRegion to = {r->geo, 0, r->geo_used};
    SDL_UploadToGPUBuffer(cp, &from, &to, false);
    SDL_EndGPUCopyPass(cp);
    SDL_SubmitGPUCommandBuffer(r->geo_cmd);
    SDL_ReleaseGPUTransferBuffer(r->dev, r->geo_up);
    SDL_ReleaseGPUBuffer(r->dev, r->geo);
    r->geo_up = NULL;
    r->geo = NULL;
    r->geo_map = NULL;
}

/* Textures and buffers released while a command buffer uses them live until it completes. Past this much, the buffer
 * is submitted, and each time this much has been submitted, the GPU must have finished what came before it: a run of
 * loads or draws with nothing between them that waits can't take all GPU memory. */
#define BRR_CMD_BUDGET (256ull << 20)
static void submit(brr* r)
{
    upload_geometry(r);
    r->cmd_samplers = 0;
    if (!r->cmd) return;
    r->gpu_bytes += r->cmd_bytes;
    r->cmd_bytes = 0;
    if (r->gpu_bytes <= BRR_CMD_BUDGET) {
        SDL_SubmitGPUCommandBuffer(r->cmd);
        r->cmd = NULL;
        return;
    }
    SDL_GPUFence* f = SDL_SubmitGPUCommandBufferAndAcquireFence(r->cmd);
    r->cmd = NULL;
    r->gpu_bytes = 0;
    if (r->budget_fence) {
        SDL_WaitForGPUFences(r->dev, true, &r->budget_fence, 1);
        SDL_ReleaseGPUFence(r->dev, r->budget_fence);
    }
    r->budget_fence = f;
}

static void spent(brr* r, uint64_t bytes)
{
    r->cmd_bytes += bytes;
    if (r->cmd_bytes > BRR_CMD_BUDGET) submit(r);
}

/* Called before a draw that binds up to n samplers. On Direct3D 12, SDL 3.4.22 keeps the samplers of a command buffer
 * in a heap of 2048 and writes past its end when a draw's don't fit in the rest
 * (D3D12_INTERNAL_WriteGPUDescriptors), so the command buffer is submitted first. */
#define BRR_CMD_SAMPLERS 2048u
static void samplers(brr* r, uint32_t n)
{
    if (r->cmd_samplers + n > BRR_CMD_SAMPLERS) submit(r);
    r->cmd_samplers += n;
}

static void submit_and_wait(brr* r)
{
    if (!r->cmd) return;
    upload_geometry(r);
    SDL_GPUFence* f = SDL_SubmitGPUCommandBufferAndAcquireFence(r->cmd);
    r->cmd = NULL;
    r->cmd_bytes = 0;
    r->cmd_samplers = 0;
    if (f) {
        SDL_WaitForGPUFences(r->dev, true, &f, 1);
        SDL_ReleaseGPUFence(r->dev, f);
    }
}

static int is_zs(SDL_GPUTextureFormat f)
{
    return f >= SDL_GPU_TEXTUREFORMAT_D16_UNORM && f <= SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT;
}

/* Integer textures are only drawn into and downloaded: Direct3D 12 can't sample them. */
static SDL_GPUTextureUsageFlags usage_of(SDL_GPUTextureFormat f)
{
    if (f == SDL_GPU_TEXTUREFORMAT_R32_UINT) return SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    return (is_zs(f) ? SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET : SDL_GPU_TEXTUREUSAGE_COLOR_TARGET) |
           SDL_GPU_TEXTUREUSAGE_SAMPLER;
}

static SDL_GPUTexture* new_texture(brr* r, SDL_GPUTextureFormat format, uint32_t w, uint32_t h)
{
    const SDL_GPUTextureUsageFlags usage = usage_of(format);
    if (!SDL_GPUTextureSupportsFormat(r->dev, format, SDL_GPU_TEXTURETYPE_2D, usage)) {
        SDL_SetError("texture format %d can't be a render target on this GPU", (int)format);
        return NULL;
    }
    SDL_GPUTextureCreateInfo ci;
    SDL_zero(ci);
    ci.type = SDL_GPU_TEXTURETYPE_2D;
    ci.format = format;
    ci.usage = usage;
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
    samplers(r, 1);
    SDL_BlitGPUTexture(cmd(r), &b);
}

/* ---- render targets ------------------------------------------------------------------------------------------ */

static uint32_t row_bytes(const target* t) { return t->width * t->fmt->bpp; }

static uint64_t span_of(uint32_t pitch, uint32_t rbytes, uint32_t rows)
{
    return rows ? (uint64_t)pitch * (rows - 1u) + rbytes : 0;
}

static uint64_t target_span(const target* t) { return span_of(t->pitch, row_bytes(t), t->height); }

/* Guest memory at (location, offset), or NULL where it is not mapped. `look` records the read in a capture: every read
 * whose bytes the renderer uses is one, so replay finds the same bytes; a pointer that is only written through is
 * not. */
static uint8_t* guest_at(brr* r, uint32_t location, uint32_t offset, uint32_t size, int look)
{
    if (look) return guest_bytes(r, location, offset, size);
    return r->guest ? r->guest(r->guest_user, location, offset, size) : NULL;
}

/* Whether the target's rows fit in guest memory's 4 GB without overlapping. */
static int target_fits(const target* t)
{
    const uint64_t span = target_span(t);
    return t->pitch >= row_bytes(t) && span <= 0xFFFFFFFFu && (uint64_t)t->offset + span <= 0x100000000ull;
}

/* ---- tiled main memory --------------------------------------------------------------------------------------- */

/* A bound tile over main memory lays out the RSX's view of that memory in bands of 64 rows (rsx_tiling.h). Every RSX
 * client, render targets and NV0039 included, reads and writes that memory through the tile, while the CPU and SPUs
 * see the bytes where they lie. Tiles over local memory change nothing the CPU sees, and are not kept. */

/* The tile over byte `offset` of `location`, or NULL. */
static const rsx_tile* tile_at(const brr* r, uint32_t location, uint32_t offset)
{
    if (location != RSX_RAW_LOCATION_MAIN) return NULL;
    for (uint32_t i = 0; i < RSX_TILE_COUNT; i++)
        if (r->tiles[i].size && offset - r->tiles[i].offset < r->tiles[i].size) return &r->tiles[i];
    return NULL;
}

/* Whether [offset, offset + size) of `location` touches a tile. */
static int touches_tile(const brr* r, uint32_t location, uint32_t offset, uint64_t size)
{
    for (uint32_t i = 0; location == RSX_RAW_LOCATION_MAIN && i < RSX_TILE_COUNT; i++) {
        const rsx_tile* t = &r->tiles[i];
        if (t->size && t->offset < (uint64_t)offset + size && offset < (uint64_t)t->offset + t->size) return 1;
    }
    return 0;
}

/* The guest bytes [*lo, *lo + *len) that hold the RSX's view of [offset, offset + size): the range itself, widened
 * over each tile it touches to whole bands of 64 rows, rounded out to the 64 KB groups whose four 16 KB blocks the
 * banks interleave, as in ps3recomp's rsx_tiling_footprint. 0 when they don't fit in 4 GB. */
static int tile_window(const brr* r, uint32_t location, uint32_t offset, uint64_t size, uint32_t* lo, uint32_t* len)
{
    uint64_t l = offset, h = (uint64_t)offset + size;
    for (uint32_t i = 0; location == RSX_RAW_LOCATION_MAIN && i < RSX_TILE_COUNT; i++) {
        const rsx_tile* t = &r->tiles[i];
        const uint64_t t0 = t->offset, t1 = t0 + t->size, band = 64ull * t->pitch;
        if (!t->size || t0 >= (uint64_t)offset + size || offset >= t1) continue;
        const uint64_t a = offset > t0 ? offset : t0, b = (uint64_t)offset + size < t1 ? (uint64_t)offset + size : t1;
        const uint64_t fl = (t0 + (a - t0) / band * band) & ~0xFFFFull;
        const uint64_t fh = (t0 + (b - t0 + band - 1u) / band * band + 0xFFFFu) & ~0xFFFFull;
        if ((fl > t0 ? fl : t0) < l) l = fl > t0 ? fl : t0;
        if ((fh < t1 ? fh : t1) > h) h = fh < t1 ? fh : t1;
    }
    if (h - l > 0xFFFFFFFFu) return 0;
    *lo = (uint32_t)l;
    *len = (uint32_t)(h - l);
    return 1;
}

/* Bytes [offset, offset + n) of the RSX's view of `location` between `buf` and guest memory `g`, which holds the
 * guest bytes [lo, lo + len): into `buf` when `in`. A tile keeps each 32 aligned bytes together. A byte whose place
 * the window doesn't hold reads as 0 and is not written. */
static void view_copy(const brr* r, uint32_t location, uint8_t* g, uint32_t lo, uint32_t len, uint32_t offset,
                      uint8_t* buf, uint32_t n, int in)
{
    for (uint64_t pos = offset, end = (uint64_t)offset + n; pos < end;) {
        const uint32_t run = (uint32_t)SDL_min(32u - (pos & 31u), end - pos);
        const rsx_tile* t = tile_at(r, location, (uint32_t)pos);
        const uint32_t a = t ? rsx_tile_address(t, (uint32_t)pos) : (uint32_t)pos;
        uint8_t* b = buf + (pos - offset);
        if ((!t || a != RSX_TILE_NO_ADDRESS) && a - lo < len && run <= len - (a - lo)) {
            if (in) memcpy(b, g + (a - lo), run);
            else memcpy(g + (a - lo), b, run);
        } else if (in) {
            memset(b, 0, run);
        }
        pos += run;
    }
}

/* The guest bytes [*lo, *lo + *len) the target's pixels lie in; 0 when its rows don't fit in 4 GB. */
static int target_window(const brr* r, const target* t, uint32_t* lo, uint32_t* len)
{
    if (!target_fits(t)) return 0;
    if (t->layout == TL_TILED) return tile_window(r, t->location, t->offset, target_span(t), lo, len);
    *lo = t->offset;
    *len = (uint32_t)target_span(t);
    return 1;
}

/* Pixels [x0, x1) of row y between a swizzled or tiled target's guest memory `g`, which holds the guest bytes
 * [lo, lo + len) of target_window, and its rows in `lin`: into `lin` when `in`. */
static void layout_row(const brr* r, const target* t, uint8_t* g, uint32_t lo, uint32_t len, uint32_t y, uint32_t x0,
                       uint32_t x1, int in)
{
    const uint32_t bpp = t->fmt->bpp;
    uint8_t* row = t->lin + (size_t)y * t->pitch;
    if (t->layout == TL_TILED) {
        view_copy(r, t->location, g, lo, len, t->offset + y * t->pitch + x0 * bpp, row + (size_t)x0 * bpp,
                  (x1 - x0) * bpp, in);
        return;
    }
    const uint32_t mx = t->swz_x, sy = brr_deposit(y, t->swz_y);
    for (uint32_t x = x0, sx = brr_deposit(x0, mx); x < x1; x++, sx = ((sx | ~mx) + 1u) & mx) {
        uint8_t* p = g + (size_t)(sx | sy) * bpp;
        if (in) memcpy(row + (size_t)x * bpp, p, bpp);
        else memcpy(p, row + (size_t)x * bpp, bpp);
    }
}

/* Whether all of the target's guest memory is mapped, without reading it. */
static int target_mapped(brr* r, const target* t)
{
    uint32_t lo, len;
    return target_window(r, t, &lo, &len) && guest_at(r, t->location, lo, len, 0) != NULL;
}

/* Rows [y0, y0 + rows) of the target's guest memory, from pixel 0 of row y0, or NULL where that memory is not mapped
 * or the target's rows would overlap. `look` as in guest_at. */
static uint8_t* target_mem(brr* r, const target* t, uint32_t y0, uint32_t rows, int look)
{
    const uint32_t rb = row_bytes(t);
    if (!rows || (uint64_t)y0 + rows > t->height || !target_fits(t)) return NULL;
    if (t->lin) {
        /* The rows of a swizzled or tiled target are spread over its memory: they come out of it into `lin`. */
        uint32_t lo, len;
        uint8_t* g = target_window(r, t, &lo, &len) ? guest_at(r, t->location, lo, len, look) : NULL;
        if (!g) return NULL;
        for (uint32_t y = y0; y < y0 + rows; y++) layout_row(r, t, g, lo, len, y, 0, t->width, 1);
        return t->lin + (size_t)y0 * t->pitch;
    }
    return guest_at(r, t->location, t->offset + y0 * t->pitch, (uint32_t)span_of(t->pitch, rb, rows), look);
}

static uint64_t watch_target(brr* r, const target* t)
{
    uint32_t lo, len;
    return r->watch && target_window(r, t, &lo, &len) ? r->watch(r->guest_user, t->location, lo, len) : 0;
}

static int target_clean(brr* r, const target* t)
{
    uint32_t lo, len;
    return t->epoch && r->clean_since && target_window(r, t, &lo, &len) &&
           r->clean_since(r->guest_user, t->location, lo, len, t->epoch);
}

/* ---- depth targets ------------------------------------------------------------------------------------------ */

/* The shaders, a sampler for texel reads and D24S8's support, once. Shaders come as DXIL or SPIR-V. */
static int zs_init(brr* r)
{
    if (r->zs_state) return r->zs_state > 0;
    r->zs_state = -1;
    const SDL_GPUShaderFormat have = SDL_GetGPUShaderFormats(r->dev);
    const int spv = (have & SDL_GPU_SHADERFORMAT_SPIRV) != 0;
    if (!spv && !(have & SDL_GPU_SHADERFORMAT_DXIL)) {
        fprintf(stderr, "[brr] this GPU driver takes neither DXIL nor SPIR-V; draws and depth and stencil clears are "
                        "skipped\n");
        return 0;
    }
    static const struct {
        const unsigned char *dxil, *spv;
        size_t ndxil, nspv;
        SDL_GPUShaderStage stage;
        Uint32 samplers;
    } k[4] = {
        {brr_sh_fullscreen_dxil, brr_sh_fullscreen_spv, sizeof brr_sh_fullscreen_dxil, sizeof brr_sh_fullscreen_spv,
         SDL_GPU_SHADERSTAGE_VERTEX, 0},
        {brr_sh_const_dxil, brr_sh_const_spv, sizeof brr_sh_const_dxil, sizeof brr_sh_const_spv,
         SDL_GPU_SHADERSTAGE_FRAGMENT, 0},
        {brr_sh_load_dxil, brr_sh_load_spv, sizeof brr_sh_load_dxil, sizeof brr_sh_load_spv,
         SDL_GPU_SHADERSTAGE_FRAGMENT, 2},
        {brr_sh_pack_dxil, brr_sh_pack_spv, sizeof brr_sh_pack_dxil, sizeof brr_sh_pack_spv,
         SDL_GPU_SHADERSTAGE_FRAGMENT, 1},
    };
    for (int i = 0; i < 4; i++) {
        SDL_GPUShaderCreateInfo ci;
        SDL_zero(ci);
        ci.code = spv ? k[i].spv : k[i].dxil;
        ci.code_size = spv ? k[i].nspv : k[i].ndxil;
        ci.entrypoint = "main";
        ci.format = spv ? SDL_GPU_SHADERFORMAT_SPIRV : SDL_GPU_SHADERFORMAT_DXIL;
        ci.stage = k[i].stage;
        ci.num_samplers = k[i].samplers;
        ci.num_uniform_buffers = k[i].stage == SDL_GPU_SHADERSTAGE_FRAGMENT;
        r->sh[i] = SDL_CreateGPUShader(r->dev, &ci);
        if (!r->sh[i]) {
            fprintf(stderr, "[brr] depth-target shader %d: %s\n", i, SDL_GetError());
            return 0;
        }
    }
    SDL_GPUSamplerCreateInfo si;
    SDL_zero(si);
    si.min_filter = si.mag_filter = SDL_GPU_FILTER_NEAREST;
    si.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    si.address_mode_u = si.address_mode_v = si.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    r->nearest = SDL_CreateGPUSampler(r->dev, &si);
    if (!r->nearest) return 0;
    /* NVIDIA's Vulkan driver counts a depth offset in units of 2^-23 for D24S8 and 2^-15 for D16, twice Direct3D's
     * (seen for D24S8 in RPCS3's VKDraw.cpp too; tests/draw.c measures both). */
    const char* driver = SDL_GetStringProperty(SDL_GetGPUDeviceProperties(r->dev),
                                               SDL_PROP_GPU_DEVICE_DRIVER_NAME_STRING, "");
    r->bias_unit = !strcmp(SDL_GetGPUDeviceDriver(r->dev), "vulkan") && !strcmp(driver, "NVIDIA") ? 0.5f : 1.0f;
    /* D24S8 is optional on some GPUs; D32S8 holds Z24S8 there (docs/plan.md, "SDL3's GPU API"). */
    r->no_d24s8 = !SDL_GPUTextureSupportsFormat(r->dev, SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT,
                                                SDL_GPU_TEXTURETYPE_2D,
                                                usage_of(SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT));
    r->zs_state = 1;
    return 1;
}

static int has_stencil(SDL_GPUTextureFormat f)
{
    return f == SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT || f == SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT;
}

/* The pipeline of `kind` for a depth texture format, made at first use. */
static SDL_GPUGraphicsPipeline* zs_pipe(brr* r, SDL_GPUTextureFormat fmt, int kind)
{
    uint32_t i = 0;
    while (i < ZS_FORMATS && r->zs_fmt[i] && r->zs_fmt[i] != fmt) i++;
    if (i == ZS_FORMATS) return NULL;
    r->zs_fmt[i] = fmt;
    if (r->zs_pipe[i][kind]) return r->zs_pipe[i][kind];

    SDL_GPUGraphicsPipelineCreateInfo pi;
    SDL_GPUColorTargetDescription ct;
    SDL_zero(pi);
    SDL_zero(ct);
    pi.vertex_shader = r->sh[0];
    pi.fragment_shader = kind >= ZS_LOAD && kind < ZS_PACK_BIT0 ? r->sh[2] : r->sh[1];
    pi.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    SDL_GPUDepthStencilState* ds = &pi.depth_stencil_state;
    /* Depth writes need the depth test on; ALWAYS passes everything. */
    ds->enable_depth_test = ds->enable_depth_write = kind == ZS_CLEAR_Z || kind == ZS_CLEAR_ZS || kind == ZS_LOAD;
    ds->compare_op = SDL_GPU_COMPAREOP_ALWAYS;
    ds->enable_stencil_test = has_stencil(fmt) && kind != ZS_CLEAR_Z;
    SDL_GPUStencilOpState so;
    so.fail_op = so.depth_fail_op = SDL_GPU_STENCILOP_KEEP;
    so.pass_op = SDL_GPU_STENCILOP_REPLACE;
    so.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
    ds->compare_mask = ds->write_mask = 0xFF;
    if (kind >= ZS_LOAD_BIT0 && kind < ZS_PACK_BIT0) ds->write_mask = (Uint8)(1u << (kind - ZS_LOAD_BIT0));
    if (kind >= ZS_PACK_BIT0) {
        /* Passes where the bit is set, each adding the bit's value to the R8 target. */
        so.pass_op = SDL_GPU_STENCILOP_KEEP;
        so.compare_op = SDL_GPU_COMPAREOP_EQUAL;
        ds->compare_mask = (Uint8)(1u << (kind - ZS_PACK_BIT0));
        ds->write_mask = 0;
        ct.format = SDL_GPU_TEXTUREFORMAT_R8_UNORM;
        ct.blend_state.enable_blend = true;
        ct.blend_state.src_color_blendfactor = ct.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.src_alpha_blendfactor = ct.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.color_blend_op = ct.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
        pi.target_info.color_target_descriptions = &ct;
        pi.target_info.num_color_targets = 1;
    }
    ds->front_stencil_state = ds->back_stencil_state = so;
    pi.target_info.has_depth_stencil_target = true;
    pi.target_info.depth_stencil_format = fmt;
    r->zs_pipe[i][kind] = SDL_CreateGPUGraphicsPipeline(r->dev, &pi);
    if (!r->zs_pipe[i][kind]) fprintf(stderr, "[brr] depth-target pipeline %d: %s\n", kind, SDL_GetError());
    return r->zs_pipe[i][kind];
}

/* The pipeline that writes a depth texture's depth as guest bits into an R32_UINT target. */
static SDL_GPUGraphicsPipeline* pack_pipe(brr* r)
{
    if (r->pack_pipe) return r->pack_pipe;
    SDL_GPUGraphicsPipelineCreateInfo pi;
    SDL_GPUColorTargetDescription ct;
    SDL_zero(pi);
    SDL_zero(ct);
    pi.vertex_shader = r->sh[0];
    pi.fragment_shader = r->sh[3];
    pi.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    ct.format = SDL_GPU_TEXTUREFORMAT_R32_UINT;
    pi.target_info.color_target_descriptions = &ct;
    pi.target_info.num_color_targets = 1;
    r->pack_pipe = SDL_CreateGPUGraphicsPipeline(r->dev, &pi);
    if (!r->pack_pipe) fprintf(stderr, "[brr] depth write-back pipeline: %s\n", SDL_GetError());
    return r->pack_pipe;
}

/* One draw of the full-target triangle over [x0, x1) x [y0, y1) of a w x h pass. */
static void zs_draw(SDL_GPURenderPass* pass, SDL_GPUGraphicsPipeline* p, uint32_t w, uint32_t h, uint32_t x0,
                    uint32_t y0, uint32_t x1, uint32_t y1)
{
    const SDL_GPUViewport vp = {0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
    const SDL_Rect sc = {(int)x0, (int)y0, (int)(x1 - x0), (int)(y1 - y0)};
    SDL_BindGPUGraphicsPipeline(pass, p);
    SDL_SetGPUViewport(pass, &vp);
    SDL_SetGPUScissor(pass, &sc);
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
}

static SDL_GPURenderPass* zs_pass(brr* r, const target* t, SDL_GPULoadOp load, const SDL_GPUColorTargetInfo* ct)
{
    SDL_GPUDepthStencilTargetInfo dt;
    SDL_zero(dt);
    dt.texture = t->tex;
    dt.load_op = dt.stencil_load_op = load;
    dt.store_op = dt.stencil_store_op = SDL_GPU_STOREOP_STORE;
    return cmd(r) ? SDL_BeginGPURenderPass(cmd(r), ct, ct ? 1 : 0, &dt) : NULL;
}

/* A guest depth word's depth and stencil: Z16 is all depth, Z24S8 depth << 8 | stencil. The clear value is one. */
static uint32_t zs_depth(const brr_surface_format* f, uint32_t word)
{
    return f->bpp == 2 ? word & 0xFFFFu : word >> 8;
}

/* CLEAR_SURFACE's depth and stencil over [x0, x1) x [y0, y1): the clear value's bits, as recorded on a PS3. */
static int zs_clear(brr* r, target* t, int z, int s, uint32_t raw, uint32_t x0, uint32_t y0, uint32_t x1,
                    uint32_t y1)
{
    s = s && t->fmt->stencil;
    if (!z && !s) return 0;
    SDL_GPUGraphicsPipeline* p = zs_pipe(r, t->fmt->sdl, z && s ? ZS_CLEAR_ZS : z ? ZS_CLEAR_Z : ZS_CLEAR_S);
    SDL_GPURenderPass* pass = p ? zs_pass(r, t, SDL_GPU_LOADOP_LOAD, NULL) : NULL;
    if (!pass) return 0;
    const struct {
        float colour[4], depth, pad[3];
    } u = {{0}, brr_depth_to_host(t->fmt, zs_depth(t->fmt, raw)), {0}};
    SDL_PushGPUFragmentUniformData(cmd(r), 0, &u, sizeof u);
    SDL_SetGPUStencilReference(pass, (Uint8)raw);
    zs_draw(pass, p, t->width, t->height, x0, y0, x1, y1);
    SDL_EndGPURenderPass(pass);
    return 1;
}

static uint32_t get_be(const uint8_t* p, uint32_t bpp)
{
    return bpp == 2 ? ((uint32_t)p[0] << 8) | p[1]
                    : ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* Guest memory into pixels [x0, x1) of rows [y0, y1) of a depth target; `mem` is pixel (x0, y0). The host depth
 * values and stencil bytes go up as two textures of the rectangle, and draws write them into the target. */
static void zs_load(brr* r, target* t, const uint8_t* mem, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    const uint32_t w = x1 - x0, h = y1 - y0, bpp = t->fmt->bpp;
    samplers(r, 2 * 9); /* both textures, for the depth and each stencil bit */
    SDL_GPUTexture* zt = new_texture(r, SDL_GPU_TEXTUREFORMAT_R32_FLOAT, w, h);
    SDL_GPUTexture* st = new_texture(r, SDL_GPU_TEXTUREFORMAT_R8_UNORM, w, h);
    SDL_GPUTransferBufferCreateInfo ti;
    SDL_zero(ti);
    ti.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    ti.size = w * h * 5u; /* at most 8192 x 8192 x 5 bytes */
    SDL_GPUTransferBuffer* tb = zt && st ? SDL_CreateGPUTransferBuffer(r->dev, &ti) : NULL;
    uint8_t* dst = tb ? (uint8_t*)SDL_MapGPUTransferBuffer(r->dev, tb, false) : NULL;
    SDL_GPUGraphicsPipeline* p0 = dst ? zs_pipe(r, t->fmt->sdl, ZS_LOAD) : NULL;
    if (!p0) {
        if (dst) SDL_UnmapGPUTransferBuffer(r->dev, tb);
        fprintf(stderr, "[brr] depth target load %ux%u: %s\n", w, h, SDL_GetError());
    } else {
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                const uint32_t word = get_be(mem + (size_t)y * t->pitch + (size_t)x * bpp, bpp);
                const float z = brr_depth_to_host(t->fmt, zs_depth(t->fmt, word));
                memcpy(dst + ((size_t)y * w + x) * 4u, &z, 4);
                dst[(size_t)w * h * 4u + (size_t)y * w + x] = t->fmt->stencil ? (uint8_t)word : 0;
            }
        SDL_UnmapGPUTransferBuffer(r->dev, tb);
        SDL_GPUCopyPass* cp = cmd(r) ? SDL_BeginGPUCopyPass(cmd(r)) : NULL;
        for (int i = 0; cp && i < 2; i++) {
            SDL_GPUTextureTransferInfo src;
            SDL_GPUTextureRegion region;
            SDL_zero(src);
            SDL_zero(region);
            src.transfer_buffer = tb;
            src.offset = i ? w * h * 4u : 0;
            src.pixels_per_row = w;
            src.rows_per_layer = h;
            region.texture = i ? st : zt;
            region.w = w;
            region.h = h;
            region.d = 1;
            SDL_UploadToGPUTexture(cp, &src, &region, false);
        }
        if (cp) SDL_EndGPUCopyPass(cp);
        SDL_GPURenderPass* pass = cp ? zs_pass(r, t, SDL_GPU_LOADOP_LOAD, NULL) : NULL;
        if (pass) {
            const SDL_GPUTextureSamplerBinding b[2] = {{zt, r->nearest}, {st, r->nearest}};
            SDL_BindGPUFragmentSamplers(pass, 0, b, 2);
            for (uint32_t i = 0; i <= (t->fmt->stencil ? 8u : 0u); i++) {
                const struct {
                    int32_t origin[2];
                    uint32_t bit, pad;
                } u = {{(int32_t)x0, (int32_t)y0}, i ? 1u << (i - 1) : 0u, 0};
                SDL_GPUGraphicsPipeline* p = i ? zs_pipe(r, t->fmt->sdl, ZS_LOAD_BIT0 + (int)i - 1) : p0;
                if (!p) break;
                SDL_PushGPUFragmentUniformData(cmd(r), 0, &u, sizeof u);
                SDL_SetGPUStencilReference(pass, i ? 0xFF : 0x00);
                zs_draw(pass, p, t->width, t->height, x0, y0, x1, y1);
            }
            SDL_EndGPURenderPass(pass);
        }
    }
    if (tb) SDL_ReleaseGPUTransferBuffer(r->dev, tb);
    if (zt) SDL_ReleaseGPUTexture(r->dev, zt);
    if (st) SDL_ReleaseGPUTexture(r->dev, st);
    spent(r, (uint64_t)w * h * 10u);
}

/* A depth target's drawn bounds as guest bits for write-back: depth into out[0] (R32_UINT), stencil into out[1]
 * (R8_UNORM, for formats with stencil), both sized to the bounds' far corner so they line up with the target. */
static int zs_pack(brr* r, target* t, SDL_GPUTexture* out[2])
{
    const uint32_t w = t->dx1, h = t->dy1;
    samplers(r, 1);
    SDL_GPUGraphicsPipeline* pp = pack_pipe(r);
    out[0] = pp ? new_texture(r, SDL_GPU_TEXTUREFORMAT_R32_UINT, w, h) : NULL;
    out[1] = out[0] && t->fmt->stencil ? new_texture(r, SDL_GPU_TEXTUREFORMAT_R8_UNORM, w, h) : NULL;
    if (!out[0] || (t->fmt->stencil && !out[1])) {
        fprintf(stderr, "[brr] depth target write-back %ux%u: %s\n", w, h, SDL_GetError());
        return 0;
    }
    SDL_GPUColorTargetInfo ct;
    SDL_zero(ct);
    ct.texture = out[0];
    ct.load_op = SDL_GPU_LOADOP_DONT_CARE;
    ct.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass* pass = cmd(r) ? SDL_BeginGPURenderPass(cmd(r), &ct, 1, NULL) : NULL;
    if (!pass) return 0;
    const SDL_GPUTextureSamplerBinding b = {t->tex, r->nearest};
    const uint32_t u[4] = {t->fmt->zeta - 1u, 0, 0, 0};
    SDL_BindGPUFragmentSamplers(pass, 0, &b, 1);
    SDL_PushGPUFragmentUniformData(cmd(r), 0, u, sizeof u);
    zs_draw(pass, pp, w, h, t->dx0, t->dy0, t->dx1, t->dy1);
    SDL_EndGPURenderPass(pass);
    if (!t->fmt->stencil) return 1;
    ct.texture = out[1];
    ct.load_op = SDL_GPU_LOADOP_CLEAR;
    pass = zs_pass(r, t, SDL_GPU_LOADOP_LOAD, &ct);
    if (!pass) return 0;
    SDL_SetGPUStencilReference(pass, 0xFF);
    for (uint32_t i = 0; i < 8; i++) {
        SDL_GPUGraphicsPipeline* p = zs_pipe(r, t->fmt->sdl, ZS_PACK_BIT0 + (int)i);
        if (!p) {
            SDL_EndGPURenderPass(pass);
            return 0; /* no partial stencil goes back */
        }
        const float u2[8] = {(float)(1u << i) / 255.0f, 0, 0, 0, 0, 0, 0, 0};
        SDL_PushGPUFragmentUniformData(cmd(r), 0, u2, sizeof u2);
        zs_draw(pass, p, w, h, t->dx0, t->dy0, t->dx1, t->dy1);
    }
    SDL_EndGPURenderPass(pass);
    return 1;
}

/* `n` pixels of a depth target's write-back into guest memory: `i` is the first one's index in the w x h download,
 * which holds the depth words, then the stencil bytes. */
static void zs_to_mem(const brr_surface_format* f, const uint8_t* src, uint32_t w, uint32_t h, size_t i, uint8_t* mem,
                      uint32_t n)
{
    for (uint32_t k = 0; k < n; k++, mem += f->bpp) {
        uint32_t d;
        memcpy(&d, src + (i + k) * 4u, 4);
        const uint32_t word = f->stencil ? (d << 8) | src[(size_t)w * h * 4u + i + k] : d;
        for (uint32_t b = 0; b < f->bpp; b++) mem[b] = (uint8_t)(word >> (8 * (f->bpp - 1 - b)));
    }
}

/* Guest memory into pixels [x0, x1) of rows [y0, y1). `mem` is pixel (x0, y0), with rows the target's pitch apart. */
static void upload_rect(brr* r, target* t, const uint8_t* mem, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    if (t->fmt->zeta) {
        zs_load(r, t, mem, x0, y0, x1, y1);
        return;
    }
    const uint32_t w = x1 - x0, h = y1 - y0, bpp = t->fmt->bpp;
    SDL_GPUTransferBufferCreateInfo ti;
    SDL_zero(ti);
    ti.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    ti.size = SDL_max(w * h * bpp, 4u); /* at most 8192 x 8192 x 16 bytes; SDL takes no less than 4 */
    SDL_GPUTransferBuffer* tb = SDL_CreateGPUTransferBuffer(r->dev, &ti);
    uint8_t* dst = tb ? (uint8_t*)SDL_MapGPUTransferBuffer(r->dev, tb, false) : NULL;
    if (!dst) {
        fprintf(stderr, "[brr] render target upload %ux%u: %s\n", w, h, SDL_GetError());
        if (tb) SDL_ReleaseGPUTransferBuffer(r->dev, tb);
        return;
    }
    for (uint32_t y = 0; y < h; y++)
        brr_mem_to_host(t->fmt, mem + (size_t)y * t->pitch, dst + (size_t)y * w * bpp, w);
    SDL_UnmapGPUTransferBuffer(r->dev, tb);
    SDL_GPUCopyPass* cp = cmd(r) ? SDL_BeginGPUCopyPass(cmd(r)) : NULL;
    if (cp) {
        SDL_GPUTextureTransferInfo src;
        SDL_GPUTextureRegion region;
        SDL_zero(src);
        SDL_zero(region);
        src.transfer_buffer = tb;
        src.pixels_per_row = w;
        src.rows_per_layer = h;
        region.texture = t->tex;
        region.x = x0;
        region.y = y0;
        region.w = w;
        region.h = h;
        region.d = 1;
        SDL_UploadToGPUTexture(cp, &src, &region, false);
        SDL_EndGPUCopyPass(cp);
    }
    SDL_ReleaseGPUTransferBuffer(r->dev, tb);
    spent(r, (uint64_t)w * h * bpp);
}

/* The target's drawn bounds, from its rows. */
static void drawn_bounds(target* t)
{
    t->dx0 = t->dy0 = t->dx1 = t->dy1 = 0;
    for (uint32_t y = 0; y < t->height; y++) {
        const row_state* rs = &t->rows[y];
        if (!rs->x1) continue;
        if (!t->dx1) {
            t->dx0 = rs->x0;
            t->dx1 = rs->x1;
            t->dy0 = y;
        }
        t->dx0 = SDL_min(t->dx0, rs->x0);
        t->dx1 = SDL_max(t->dx1, rs->x1);
        t->dy1 = y + 1;
    }
}

/* Remember rows [y0, y1) of guest memory as they are now; `mem` is row y0. */
static void remember(target* t, const uint8_t* mem, uint32_t y0, uint32_t y1)
{
    for (uint32_t y = y0; y < y1; y++) t->rows[y].hash = brr_hash(mem + (size_t)(y - y0) * t->pitch, row_bytes(t));
}

/* The whole target from guest memory, or cleared to 0 where its memory is not mapped. */
static void load_target(brr* r, target* t)
{
    t->epoch = watch_target(r, t); /* before the read: a write after it is a later epoch */
    const uint8_t* mem = target_mem(r, t, 0, t->height, 1);
    t->known = mem != NULL;
    if (!mem) {
        SDL_GPURenderPass* pass = t->fmt->zeta ? zs_pass(r, t, SDL_GPU_LOADOP_CLEAR, NULL) : NULL;
        if (pass) SDL_EndGPURenderPass(pass);
        else if (!t->fmt->zeta) clear_texture(r, t->tex, argb_to_fcolor(0));
        return;
    }
    upload_rect(r, t, mem, 0, 0, t->width, t->height);
    remember(t, mem, 0, t->height);
}

/* Rows of guest memory that something else wrote since the renderer last looked are loaded into the target. The
 * page-write watch, when there is one, skips the look while nothing has written the target's pages; without it,
 * every check hashes the target's memory, and a capture records all of it.
 * shortcut: every draw checks its targets, which costs 0.5 ms for each 1280x720 one without a watch; check once between
 * two points where the game can order its writes when a port has to run without the watch.
 * shortcut: a row is the unit, so a row the GPU drew into and the game also wrote comes from memory whole; per-page
 * epochs from the watch would narrow that if a game shows it. */
static void validate(brr* r, target* t)
{
    if (!t->known || (!t->stale && target_clean(r, t))) return;
    t->epoch = watch_target(r, t);
    t->stale = 0;
    const uint8_t* mem = target_mem(r, t, 0, t->height, 1);
    if (!mem) return;
    const uint32_t rb = row_bytes(t);
    uint32_t run = UINT32_MAX;
    int undrawn = 0;
    for (uint32_t y = 0; y <= t->height; y++) {
        int changed = 0;
        if (y < t->height) {
            const uint64_t h = brr_hash(mem + (size_t)y * t->pitch, rb);
            changed = h != t->rows[y].hash;
            t->rows[y].hash = h;
            if (changed && t->rows[y].x1) {
                t->rows[y].x0 = t->rows[y].x1 = 0; /* the row is memory's now */
                undrawn = 1;
            }
        }
        if (changed && run == UINT32_MAX) run = y;
        if (!changed && run != UINT32_MAX) {
            upload_rect(r, t, mem + (size_t)run * t->pitch, 0, run, t->width, y);
            run = UINT32_MAX;
        }
    }
    if (undrawn) drawn_bounds(t);
}

/* What the GPU drew into each of `ts` that guest memory doesn't have yet, written back in one batch. When anything
 * was written, the GPU is idle afterwards. */
static void write_back(brr* r, target* const* ts, uint32_t n)
{
    SDL_GPUTransferBuffer* tbs[BRR_MAX_TARGETS] = {NULL};
    /* Depth targets go back through textures of guest bits, drawn before the copy pass. */
    SDL_GPUTexture* packs[BRR_MAX_TARGETS][2] = {{NULL}};
    int packed[BRR_MAX_TARGETS] = {0};
    for (uint32_t i = 0; i < n; i++)
        if (ts[i]->fmt->zeta && ts[i]->dx1 && target_mapped(r, ts[i]))
            packed[i] = zs_pack(r, ts[i], packs[i]);
    SDL_GPUCopyPass* cp = NULL;
    uint32_t pending = 0;
    for (uint32_t i = 0; i < n; i++) {
        const target* t = ts[i];
        if (!t->dx1 || !target_mapped(r, t) || (t->fmt->zeta && !packed[i])) continue;
        if (!cp) cp = cmd(r) ? SDL_BeginGPUCopyPass(cmd(r)) : NULL;
        if (!cp) break;
        const uint32_t w = t->dx1 - t->dx0, h = t->dy1 - t->dy0;
        SDL_GPUTransferBufferCreateInfo ti;
        SDL_zero(ti);
        ti.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
        /* A depth target's download is its depth words, then its stencil bytes. */
        ti.size = SDL_max(w * h * (t->fmt->zeta ? 4u + t->fmt->stencil : t->fmt->bpp), 4u);
        tbs[i] = SDL_CreateGPUTransferBuffer(r->dev, &ti);
        if (!tbs[i]) {
            fprintf(stderr, "[brr] render target write-back %ux%u: %s\n", w, h, SDL_GetError());
            continue;
        }
        for (int k = 0; k < (t->fmt->zeta ? 1 + t->fmt->stencil : 1); k++) {
            SDL_GPUTextureRegion region;
            SDL_GPUTextureTransferInfo dst;
            SDL_zero(region);
            SDL_zero(dst);
            region.texture = t->fmt->zeta ? packs[i][k] : t->tex;
            region.x = t->dx0;
            region.y = t->dy0;
            region.w = w;
            region.h = h;
            region.d = 1;
            dst.transfer_buffer = tbs[i];
            dst.offset = k ? w * h * 4u : 0;
            dst.pixels_per_row = w;
            dst.rows_per_layer = h;
            SDL_DownloadFromGPUTexture(cp, &region, &dst);
        }
        pending++;
    }
    if (cp) SDL_EndGPUCopyPass(cp);
    uint64_t freed = 0;
    for (uint32_t i = 0; i < n; i++)
        for (int k = 0; k < 2; k++)
            if (packs[i][k]) {
                SDL_ReleaseGPUTexture(r->dev, packs[i][k]);
                freed += (uint64_t)ts[i]->width * ts[i]->height * (k ? 1u : 4u);
            }
    if (!pending) {
        spent(r, freed);
        return;
    }
    submit(r);
    SDL_WaitForGPUIdle(r->dev);
    /* The watch sees the renderer's own writes too, and targets can share pages: ask it about every target first,
     * write them all, then start it again on each. */
    int was_clean[BRR_MAX_TARGETS];
    for (uint32_t i = 0; i < n; i++) was_clean[i] = tbs[i] && target_clean(r, ts[i]);
    for (uint32_t i = 0; i < n; i++) {
        if (!tbs[i]) continue;
        target* t = ts[i];
        const uint32_t w = t->dx1 - t->dx0, h = t->dy1 - t->dy0, bpp = t->fmt->bpp, rb = row_bytes(t);
        /* The drawn rows, from row dy0; a swizzled or tiled target's go into `lin`, then each drawn pixel to its place
         * in guest memory. */
        uint8_t* mem = target_mem(r, t, t->dy0, t->dy1 - t->dy0, 0);
        uint32_t glo = 0, glen = 0;
        uint8_t* g = mem && t->lin && target_window(r, t, &glo, &glen) ? guest_at(r, t->location, glo, glen, 0) : NULL;
        const uint8_t* src = (const uint8_t*)SDL_MapGPUTransferBuffer(r->dev, tbs[i], false);
        if (mem && src && (!t->lin || g)) {
            /* Only the pixels drawn in each row go back. A row that something else also wrote since the last look
             * keeps its old hash, so the next validate loads the merged row. */
            for (uint32_t y = t->dy0; y < t->dy1; y++) {
                row_state* rs = &t->rows[y];
                if (!rs->x1) continue;
                uint8_t* m = mem + (size_t)(y - t->dy0) * t->pitch;
                const int other_wrote = t->known && brr_hash(m, rb) != rs->hash;
                const size_t first = (size_t)(y - t->dy0) * w + (rs->x0 - t->dx0);
                if (t->fmt->zeta)
                    zs_to_mem(t->fmt, src, w, h, first, m + (size_t)rs->x0 * bpp, rs->x1 - rs->x0);
                else
                    brr_host_to_mem(t->fmt, src + first * bpp, m + (size_t)rs->x0 * bpp, rs->x1 - rs->x0);
                if (g) layout_row(r, t, g, glo, glen, y, rs->x0, rs->x1, 0);
                if (other_wrote) t->stale = 1;
                else if (t->known) rs->hash = brr_hash(m, rb);
                rs->x0 = rs->x1 = 0;
            }
            if (!t->known) {
                /* Loaded as zeroes while its memory was unmapped: the rows not drawn come from memory now. */
                for (uint32_t y = 0; y < t->height; y++) t->rows[y].hash = 0;
                t->known = t->stale = 1;
            }
            t->dx0 = t->dy0 = t->dx1 = t->dy1 = 0;
        }
        if (src) SDL_UnmapGPUTransferBuffer(r->dev, tbs[i]);
        if (!mem || !src || (t->lin && !g)) {
            SDL_ReleaseGPUTransferBuffer(r->dev, tbs[i]);
            tbs[i] = NULL; /* nothing written: the watch stays as it was */
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        if (!tbs[i]) continue;
        ts[i]->epoch = watch_target(r, ts[i]);
        ts[i]->stale |= !was_clean[i];
        SDL_ReleaseGPUTransferBuffer(r->dev, tbs[i]);
    }
}

/* What a target's texture takes at most, for the command buffer's budget: depth formats hold up to 8 bytes a pixel. */
static uint64_t target_bytes(const target* t)
{
    return (uint64_t)t->width * t->height * (t->fmt->zeta ? 8u : t->fmt->bpp);
}

static void drop_target(brr* r, target* t)
{
    SDL_ReleaseGPUTexture(r->dev, t->tex);
    spent(r, target_bytes(t));
    free(t->rows);
    free(t->lin);
    *t = r->targets[--r->ntargets];
}

static int overlaps(const target* t, uint32_t location, uint32_t offset, uint64_t size)
{
    return t->location == location && (uint64_t)t->offset < (uint64_t)offset + size &&
           (uint64_t)offset < (uint64_t)t->offset + target_span(t);
}

/* Write back the targets over [offset, offset + size), so guest memory there holds what the GPU drew. With `drop`,
 * they are dropped too, all but `keep`, which may move in the list. */
static void flush_range(brr* r, uint32_t location, uint32_t offset, uint64_t size, int drop, const target* keep)
{
    target* hit[BRR_MAX_TARGETS];
    uint32_t n = 0;
    for (uint32_t i = 0; i < r->ntargets; i++)
        if (&r->targets[i] != keep && overlaps(&r->targets[i], location, offset, size)) hit[n++] = &r->targets[i];
    if (!n) return;
    write_back(r, hit, n);
    if (!drop) return;
    for (uint32_t i = r->ntargets; i-- > 0;)
        if (&r->targets[i] != keep && overlaps(&r->targets[i], location, offset, size)) drop_target(r, &r->targets[i]);
}

static target* find_target(brr* r, uint32_t location, uint32_t offset)
{
    for (uint32_t i = 0; i < r->ntargets; i++)
        if (r->targets[i].location == location && r->targets[i].offset == offset) return &r->targets[i];
    return NULL;
}

/* The layout a surface of `rows` rows of `rbytes` bytes needs, into *layout: one whose rows touch a tile in main memory
 * is held as the RSX sees them, so it is drawn only where its rows fit and their bytes are mapped, for its copy of
 * them to be filled. 0 when it is not drawn, said once when `warn`. shortcut: a swizzled surface over a tile is not
 * drawn; code it when a game makes one. */
static int surface_layout(brr* r, uint32_t location, uint32_t offset, uint32_t pitch, uint32_t rbytes, uint32_t rows,
                          int swz, uint8_t* layout, int warn)
{
    const uint64_t span = span_of(pitch, rbytes, rows);
    uint32_t lo, len;
    *layout = swz ? TL_SWIZZLED : TL_LINEAR;
    if (!touches_tile(r, location, offset, span)) return 1;
    if (swz) {
        static int warned;
        if (warn) warn_once(&warned, "a swizzled surface over a tile in main memory is not done; it is not drawn");
        return 0;
    }
    if (pitch < rbytes || span > 0xFFFFFFFFu || (uint64_t)offset + span > 0x100000000ull ||
        !tile_window(r, location, offset, span, &lo, &len) || !guest_at(r, location, lo, len, 0)) {
        static int warned;
        if (warn) warn_once(&warned, "a render target over a tile whose rows overlap or are not mapped is not drawn");
        return 0;
    }
    *layout = TL_TILED;
    return 1;
}

/* The target a surface names, at least w x h, checked against guest memory. A new one is loaded from guest memory.
 * A target of another format, pitch or layout at the same place, and any other target over its memory, is written
 * back and dropped first, so aliased surfaces meet in guest memory. A swizzled target (`swz`) is exactly w x h, both
 * powers of two, with packed rows: its layout depends on its size, so one of another size is dropped too.
 * shortcut: aliasing round-trips through guest memory; copy between the textures on the GPU if games show the cost. */
static target* bind_target(brr* r, uint32_t location, uint32_t offset, uint32_t pitch, const brr_surface_format* fmt,
                           uint32_t w, uint32_t h, int swz)
{
    if (!w || !h) return NULL;
    if (w > BRR_MAX_TARGET_DIM || h > BRR_MAX_TARGET_DIM) {
        static int warned;
        warn_once(&warned, "a render target larger than 8192x8192 was asked for; it is not drawn");
        return NULL;
    }
    target* t = find_target(r, location, offset);
    /* The layout it needs: a linear surface of the same format and pitch as the target there covers both sizes, unless
     * the larger can't be drawn over a tile; then, and for any other surface, its own size. */
    const int same = t && t->fmt == fmt && t->pitch == pitch;
    uint8_t want = TL_LINEAR;
    const int grows = same && !swz &&
                      surface_layout(r, location, offset, pitch, SDL_max(w, t->width) * fmt->bpp,
                                     SDL_max(h, t->height), 0, &want, 0);
    if (!grows && !surface_layout(r, location, offset, pitch, w * fmt->bpp, h, swz, &want, 1)) return NULL;
    /* A depth target that grows goes the same way: SDL3 can't copy part of one depth texture into another. */
    if (t && (!same || (!swz && !grows) || t->layout != want || (swz && (w != t->width || h != t->height)) ||
              (fmt->zeta && (w > t->width || h > t->height)))) {
        if (grows && t->layout == want) {
            /* It covers both sizes from now on, so sizes that take turns don't reload it at every clear. */
            w = SDL_max(w, t->width);
            h = SDL_max(h, t->height);
        }
        write_back(r, &t, 1);
        drop_target(r, t);
        t = NULL;
        if (!surface_layout(r, location, offset, pitch, w * fmt->bpp, h, swz, &want, 1)) return NULL;
    }
    const uint32_t nw = t ? SDL_max(w, t->width) : w, nh = t ? SDL_max(h, t->height) : h;
    flush_range(r, location, offset, span_of(pitch, nw * fmt->bpp, nh), 1, t);
    t = find_target(r, location, offset);
    if (t) validate(r, t);
    if (t && t->width >= w && t->height >= h) return t;
    if (!t && r->ntargets == BRR_MAX_TARGETS) {
        static int full;
        warn_once(&full, "more render targets than BRR_MAX_TARGETS; the extra ones are not drawn");
        return NULL;
    }
    const uint64_t span = span_of(pitch, nw * fmt->bpp, nh); /* a tiled target's lies in mapped memory */
    SDL_GPUTexture* tex = new_texture(r, fmt->sdl, nw, nh);
    row_state* rows = tex ? (row_state*)calloc(nh, sizeof *rows) : NULL;
    uint8_t* lin = rows && want != TL_LINEAR ? (uint8_t*)malloc((size_t)span) : NULL;
    if (!rows || (want != TL_LINEAR && !lin)) {
        fprintf(stderr, "[brr] render target %ux%u: %s\n", nw, nh, tex ? "out of memory" : SDL_GetError());
        if (tex) SDL_ReleaseGPUTexture(r->dev, tex);
        free(rows);
        return NULL;
    }
    if (!t) {
        t = &r->targets[r->ntargets++];
        SDL_zerop(t);
        t->location = location;
        t->offset = offset;
        t->pitch = pitch;
        t->fmt = fmt;
        t->tex = tex;
        t->rows = rows;
        t->width = nw;
        t->height = nh;
        t->layout = want;
        t->lin = lin;
        if (swz)
            brr_swizzle_masks((uint32_t)SDL_MostSignificantBitIndex32(nw), (uint32_t)SDL_MostSignificantBitIndex32(nh),
                              &t->swz_x, &t->swz_y);
        load_target(r, t);
        return t;
    }
    /* Grown: what the GPU holds stays, and the new part comes from guest memory. */
    const uint32_t ow = t->width, oh = t->height;
    clear_texture(r, tex, argb_to_fcolor(0));
    SDL_GPUCopyPass* cp = cmd(r) ? SDL_BeginGPUCopyPass(cmd(r)) : NULL;
    if (cp) {
        SDL_GPUTextureLocation from, to;
        SDL_zero(from);
        SDL_zero(to);
        from.texture = t->tex;
        to.texture = tex;
        SDL_CopyGPUTextureToTexture(cp, &from, &to, ow, oh, 1, false);
        SDL_EndGPUCopyPass(cp);
    }
    SDL_ReleaseGPUTexture(r->dev, t->tex);
    spent(r, target_bytes(t));
    memcpy(rows, t->rows, oh * sizeof *rows); /* the drawn pixels stay drawn */
    free(t->rows);
    free(t->lin); /* a tiled target's rows come out of memory again below, into the grown `lin` */
    t->lin = lin;
    t->layout = want;
    t->tex = tex;
    t->rows = rows;
    t->width = nw;
    t->height = nh;
    t->epoch = watch_target(r, t);
    t->stale = 0;
    const uint8_t* mem = target_mem(r, t, 0, nh, 1);
    t->known = mem != NULL;
    if (mem) {
        if (nw > ow) upload_rect(r, t, mem + (size_t)ow * fmt->bpp, ow, 0, nw, oh);
        if (nh > oh) upload_rect(r, t, mem + (size_t)oh * pitch, 0, oh, nw, nh);
        remember(t, mem, 0, nh);
    }
    return t;
}

static void mark_drawn(target* t, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    x1 = SDL_min(x1, t->width);
    y1 = SDL_min(y1, t->height);
    if (x1 <= x0 || y1 <= y0) return;
    for (uint32_t y = y0; y < y1; y++) {
        row_state* rs = &t->rows[y];
        rs->x0 = (uint16_t)(rs->x1 ? SDL_min(rs->x0, x0) : x0);
        rs->x1 = (uint16_t)SDL_max(rs->x1, x1);
    }
    if (!t->dx1) {
        t->dx0 = x0;
        t->dy0 = y0;
        t->dx1 = x1;
        t->dy1 = y1;
        return;
    }
    t->dx0 = SDL_min(t->dx0, x0);
    t->dy0 = SDL_min(t->dy0, y0);
    t->dx1 = SDL_max(t->dx1, x1);
    t->dy1 = SDL_max(t->dy1, y1);
}

/* Bytes [lo, hi) of the target's memory, relative to its offset, as runs of whole pixels in rows; consecutive rows
 * with the same run go up as one rectangle. */
typedef struct span_rect {
    uint32_t x0, x1, y0, y1;
    uint32_t uploads; /* rectangles uploaded so far for one write */
    int read;         /* a swizzled or tiled target's rows are in `lin` for this write */
    int look;         /* record the reads: what was written came from outside the renderer */
} span_rect;

/* A write whose runs make more rectangles than this goes up as their bounding rectangle, so one call can't make the
 * renderer upload millions of times. shortcut: that rectangle may cover pixels the GPU drew and the write didn't;
 * upload the runs from one buffer when a game loses drawn pixels to it. */
#define BRR_MAX_WRITE_RECTS 64u

/* Rows of the rectangle that hold no pixels the GPU drew come from memory whole, so other writes to them since the
 * last look come too; drawn rows take only the written pixels. Each upload counts towards BRR_MAX_WRITE_RECTS; past
 * it, the rest of the rectangle goes up as written in one upload. shortcut: in a drawn row, and in every row past the
 * cap, earlier writes by something else elsewhere in the row are taken as seen; keep seen spans, not rows, when a game
 * shows stale pixels from it. */
static void upload_written(brr* r, target* t, span_rect* q)
{
    /* A swizzled target's written pixels lie anywhere in its rows, and a tiled target's rows anywhere in its tile's
     * bands: all of them come out of memory at the write's first rectangle, in one recorded read. */
    if (t->lin && !q->read) {
        if (!target_mem(r, t, 0, t->height, q->look)) return;
        q->read = 1;
    }
    const uint8_t* mem =
        t->lin ? t->lin + (size_t)q->y0 * t->pitch : target_mem(r, t, q->y0, q->y1 - q->y0, q->look);
    if (!mem) return;
    for (uint32_t y = q->y0; y < q->y1;) {
        q->uploads++;
        if (q->uploads > BRR_MAX_WRITE_RECTS) {
            upload_rect(r, t, mem + (size_t)(y - q->y0) * t->pitch + (size_t)q->x0 * t->fmt->bpp, q->x0, y, q->x1,
                        q->y1);
            break;
        }
        const int drawn = t->rows[y].x1 != 0;
        uint32_t end = y + 1;
        while (end < q->y1 && (t->rows[end].x1 != 0) == drawn) end++;
        const uint32_t x0 = drawn ? q->x0 : 0, x1 = drawn ? q->x1 : t->width;
        upload_rect(r, t, mem + (size_t)(y - q->y0) * t->pitch + (size_t)x0 * t->fmt->bpp, x0, y, x1, end);
        y = end;
    }
    if (t->known) remember(t, mem, q->y0, q->y1);
}

/* One written rectangle: it joins `q` when it continues `q` down, or once `q` is past BRR_MAX_WRITE_RECTS; otherwise
 * `q` goes up and the rectangle takes its place. */
static void written_rect(brr* r, target* t, span_rect* q, uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1)
{
    if (q->x1 && q->x0 == x0 && q->x1 == x1 && q->y1 == y0) {
        q->y1 = y1;
        return;
    }
    if (q->x1 && q->uploads >= BRR_MAX_WRITE_RECTS) {
        q->x0 = SDL_min(q->x0, x0);
        q->x1 = SDL_max(q->x1, x1);
        q->y0 = SDL_min(q->y0, y0);
        q->y1 = SDL_max(q->y1, y1);
        return;
    }
    if (q->x1) upload_written(r, t, q);
    q->x0 = x0;
    q->x1 = x1;
    q->y0 = y0;
    q->y1 = y1;
}

static void written_bytes(brr* r, target* t, uint64_t lo, uint64_t hi, span_rect* q)
{
    const uint32_t rb = row_bytes(t), bpp = t->fmt->bpp;
    if (t->layout == TL_SWIZZLED) {
        /* The pixels of a swizzled target that one write reaches: an aligned run of 2^k of them is a rectangle on the
         * surface, so the write splits into at most two such runs per size. */
        for (uint64_t p = lo / bpp, p1 = (hi + bpp - 1) / bpp; p < p1;) {
            uint32_t k = 0;
            while (!(p & ((2ull << k) - 1)) && p + (2ull << k) <= p1) k++;
            const uint32_t i = (uint32_t)p, last = (1u << k) - 1u;
            const uint32_t x0 = brr_extract(i, t->swz_x), y0 = brr_extract(i, t->swz_y);
            written_rect(r, t, q, x0, x0 + brr_extract(last, t->swz_x) + 1u, y0, y0 + brr_extract(last, t->swz_y) + 1u);
            p += 1ull << k;
        }
        return;
    }
    for (uint64_t a = lo; a < hi;) {
        const uint32_t y = (uint32_t)(a / t->pitch);
        const uint64_t start = (uint64_t)y * t->pitch, b0 = a - start, b1 = SDL_min(hi - start, (uint64_t)rb);
        a = start + t->pitch;
        if (b0 >= rb) continue;
        written_rect(r, t, q, (uint32_t)(b0 / bpp), (uint32_t)((b1 + bpp - 1) / bpp), y, y + 1);
    }
}

/* Guest memory the walker wrote, `rows` runs of `rbytes` bytes `pitch` apart, into target `t`: exactly the pixels
 * written, so what the GPU drew next to them stays. */
static void wrote_into(brr* r, target* t, uint32_t offset, uint32_t pitch, uint32_t rbytes, uint32_t rows, int look)
{
    if (!rbytes || !rows || t->pitch < row_bytes(t)) return;
    const uint64_t t0 = t->offset, t1 = t0 + target_span(t);
    span_rect q = {0, 0, 0, 0, 0, 0, look};
    if (pitch <= rbytes) {
        /* Runs that touch or overlap are one run. */
        const uint64_t lo = SDL_max((uint64_t)offset, t0), hi = SDL_min(offset + span_of(pitch, rbytes, rows), t1);
        if (lo < hi) written_bytes(r, t, lo - t0, hi - t0, &q);
    } else {
        /* Only the runs that reach the target. */
        uint64_t j0 = (uint64_t)offset + rbytes > t0 ? 0 : (t0 - offset - rbytes) / pitch + 1;
        uint64_t j1 = t1 > offset ? SDL_min((uint64_t)rows, (t1 - offset - 1) / pitch + 1) : 0;
        if (j1 > j0 + 65536u) {
            /* shortcut: very many short runs count as one run from the first to the last; split them
             * when a game writes that shape. */
            const uint64_t lo = SDL_max(offset + j0 * pitch, t0), hi = SDL_min(offset + (j1 - 1) * pitch + rbytes, t1);
            if (lo < hi) written_bytes(r, t, lo - t0, hi - t0, &q);
            j1 = j0;
        }
        for (uint64_t j = j0; j < j1; j++) {
            const uint64_t a = offset + j * pitch, lo = SDL_max(a, t0), hi = SDL_min(a + rbytes, t1);
            if (lo < hi) written_bytes(r, t, lo - t0, hi - t0, &q);
        }
    }
    if (q.x1) upload_written(r, t, &q);
}

/* A 1x1 texture of the format, cleared to `c`, to blit over part of a target. */
static SDL_GPUTexture* paint_for(brr* r, const brr_surface_format* fmt, SDL_FColor c)
{
    uint32_t i = 0;
    while (i < BRR_MAX_PAINT && r->paint[i] && r->paint_fmt[i] != fmt->sdl) i++;
    if (i == BRR_MAX_PAINT) return NULL;
    if (!r->paint[i]) {
        r->paint[i] = new_texture(r, fmt->sdl, 1, 1);
        if (!r->paint[i]) return NULL;
        r->paint_fmt[i] = fmt->sdl;
    }
    clear_texture(r, r->paint[i], c);
    return r->paint[i];
}

/* ---- clears -------------------------------------------------------------------------------------------------- */

/* A surface's target: its pitch and the clip's far corner, or for a swizzled surface (`sw` x `sh`, 0 when linear)
 * its size and packed rows. */
static target* surface_target(brr* r, const rsx_dsp_surface* s, uint32_t location, uint32_t offset, uint32_t pitch,
                              const brr_surface_format* fmt, uint32_t sw, uint32_t sh)
{
    if (sw && fmt->bpp > 4) {
        /* shortcut: texels wider than 4 bytes swizzle in 4-byte units (docs/plan.md, "Hardware facts"); do that
         * when a game draws to one. */
        static int warned;
        warn_once(&warned, "a swizzled surface of a wide float format is not done; it is not drawn");
        return NULL;
    }
    if (sw) return bind_target(r, location, offset, sw * fmt->bpp, fmt, sw, sh, 1);
    return bind_target(r, location, offset, pitch, fmt, s->clip_x + s->clip_w, s->clip_y + s->clip_h, 0);
}

/* The surfaces a clear or a draw goes to. WINDOW_OFFSET moves where they start in memory (RPCS3, RSXGraphEngine.cpp,
 * which found a game that declares its surfaces with it alone). It counts pixels here in both directions; with two rows
 * of samples a pixel RPCS3 counts rows of samples, and which one the RSX does is open. */
static void take_surface(const rsx_dispatch* rsx, rsx_dsp_surface* s)
{
    rsx_dsp_get_surface(rsx, s);
    const u32 x = (rsx_dsp_reg(rsx, REG_WINDOW_OFFSET) & 0xFFFFu) * s->aa_sx;
    const u32 y = (rsx_dsp_reg(rsx, REG_WINDOW_OFFSET) >> 16) * s->aa_sy;
    const brr_surface_format *cf = brr_color_format(s->color_format), *zf = brr_zeta_format(s->depth_format, 0, 0);
    for (u32 i = 0; i < 4 && cf; i++) s->color_offset[i] += y * s->color_pitch[i] + x * cf->bpp;
    if (zf) s->zeta_offset += y * s->zeta_pitch + x * zf->bpp;
}

/* The size of a swizzled surface, or 0 x 0 for another: 2^w x 2^h, from SURFACE_FORMAT bits 16-23 and 24-31. Its depth
 * surface is swizzled too: the type field is one for both (Mesa's nv30 driver, nv30_state_validate.c), which never
 * swizzles an antialiased surface (nv30_miptree.c). 0 when it can't be drawn. */
static int surface_swizzle(const rsx_dispatch* rsx, const rsx_dsp_surface* s, u32* w, u32* h)
{
    static int warned;
    const u32 f = rsx_dsp_reg(rsx, REG_SURFACE_FORMAT), lw = (f >> 16) & 0xFFu, lh = f >> 24;
    *w = *h = 0;
    if (s->raster_type != 2) return 1;
    if (s->aa_sx * s->aa_sy != 1 || lw > 13 || lh > 13 || rsx_dsp_reg(rsx, REG_WINDOW_OFFSET)) {
        warn_once(&warned, "a swizzled surface that is antialiased, over 8192x8192 or moved by WINDOW_OFFSET is not "
                           "done; its clears and draws are skipped");
        return 0;
    }
    *w = 1u << lw;
    *h = 1u << lh;
    return 1;
}

/* The depth and stencil part of CLEAR_SURFACE, into the zeta surface (SURFACE_ZETA_OFFSET, SURFACE_PITCH_Z). */
static void clear_zeta(brr* r, const rsx_dispatch* rsx, const rsx_dsp_surface* s, u32 mask, u32 x0, u32 y0, u32 x1,
                       u32 y1, u32 sw, u32 sh)
{
    if (!zs_init(r)) return;
    const brr_surface_format* fmt =
        brr_zeta_format(s->depth_format, (rsx_dsp_reg(rsx, REG_CONTROL0) >> 12) & 1u, r->no_d24s8);
    if (!fmt) return; /* no depth surface */
    target* t = surface_target(r, s, s->zeta_location, s->zeta_offset, s->zeta_pitch, fmt, sw, sh);
    if (t && zs_clear(r, t, (mask & RSX_CLEAR_DEPTH) != 0, (mask & RSX_CLEAR_STENCIL) != 0,
                      rsx_dsp_clear_zstencil(rsx), x0, y0, x1, y1))
        mark_drawn(t, x0, y0, x1, y1);
}

/* CLEAR_SURFACE. The area is the scissor intersected with the surface clip, as Mesa's nv30 driver bounds a
 * clear with SCISSOR_HORIZ/VERT (src/gallium/drivers/nouveau/nv30/nv30_clear.c). */
static void on_clear(void* user, const rsx_dispatch* rsx, u32 mask)
{
    brr* r = (brr*)user;
    static int warned_mask;
    const u32 color_bits = mask & 0xF0u;
    if (color_bits && color_bits != 0xF0u)
        warn_once(&warned_mask, "a clear of only some colour channels is not done yet; such clears are skipped");
    const int zs = (mask & (RSX_CLEAR_DEPTH | RSX_CLEAR_STENCIL)) != 0, colour = color_bits == 0xF0u;
    if (!zs && !colour) return;

    rsx_dsp_surface s;
    take_surface(rsx, &s);
    const u32 sh = rsx_dsp_reg(rsx, REG_SCISSOR_H), sv = rsx_dsp_reg(rsx, REG_SCISSOR_V);
    /* The scissor is in pixels; the clip is already at sample resolution for an antialiased surface. */
    const u32 x0 = SDL_max(s.clip_x, (sh & 0xFFFFu) * s.aa_sx);
    const u32 y0 = SDL_max(s.clip_y, (sv & 0xFFFFu) * s.aa_sy);
    u32 x1 = SDL_min(s.clip_x + s.clip_w, ((sh & 0xFFFFu) + (sh >> 16)) * s.aa_sx);
    u32 y1 = SDL_min(s.clip_y + s.clip_h, ((sv & 0xFFFFu) + (sv >> 16)) * s.aa_sy);
    const u32 argb = rsx_dsp_clear_color(rsx);
    if (colour) r->last_clear = argb;
    u32 sw, swh;
    if (!surface_swizzle(rsx, &s, &sw, &swh)) return;
    if (sw) {
        x1 = SDL_min(x1, sw);
        y1 = SDL_min(y1, swh);
    }
    if (x1 <= x0 || y1 <= y0) return;
    if (zs) clear_zeta(r, rsx, &s, mask, x0, y0, x1, y1, sw, swh);
    if (!colour) return;

    const brr_surface_format* fmt = brr_color_format(s.color_format);
    if (!fmt || !fmt->clears) {
        static int warned;
        warn_once(&warned, "a colour clear of G8B8 or a wide float surface format is not done yet; it is skipped");
        return;
    }
    const SDL_FColor c = brr_clear_value(fmt, argb);
    SDL_GPUTexture* paint = NULL;
    for (u32 i = 0; i < 4; i++) {
        if (!(s.color_target & (1u << i))) continue;
        target* t = surface_target(r, &s, s.color_location[i], s.color_offset[i], s.color_pitch[i], fmt, sw, swh);
        if (!t) continue;
        if (x0 == 0 && y0 == 0 && x1 >= t->width && y1 >= t->height) {
            clear_texture(r, t->tex, c);
        } else {
            if (!paint) paint = paint_for(r, fmt, c);
            if (!paint) continue;
            blit(r, paint, 0, 0, 1, 1, t->tex, x0, y0, x1 - x0, y1 - y0, SDL_GPU_LOADOP_LOAD, SDL_GPU_FILTER_NEAREST);
        }
        mark_drawn(t, x0, y0, x1, y1);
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
        r->front = new_texture(r, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, d.width, d.height);
        if (!r->front) {
            fprintf(stderr, "[brr] display frame %ux%u: %s\n", d.width, d.height, SDL_GetError());
            r->front_w = r->front_h = 0;
            r->has_frame = 0;
            return;
        }
        r->front_w = d.width;
        r->front_h = d.height;
    }
    target* t = find_target(r, d.location, d.offset);
    if (t && t->layout != TL_SWIZZLED && t->pitch == d.pitch && t->width >= d.width && t->height >= d.height &&
        (t->fmt->rsx == 4 || t->fmt->rsx == 5 || t->fmt->rsx == 8)) {
        validate(r, t);
        blit(r, t->tex, 0, 0, d.width, d.height, r->front, 0, 0, d.width, d.height, SDL_GPU_LOADOP_LOAD,
             SDL_GPU_FILTER_NEAREST);
    } else {
        /* The display reads guest memory there, so what the GPU drew over it goes back first. */
        flush_range(r, d.location, d.offset, span_of(d.pitch, d.width * 4u, d.height), 0, NULL);
        front_from_guest(r, &d);
    }
    r->has_frame = 1;
}

/* Whether a drawn target over the old or new range of a tile in `changed` (bits) has bytes in guest [lo, lo + len),
 * with the old tiles still in r->tiles: the write-back of a tile change could reach those bytes. */
static int change_reaches(brr* r, const rsx_tile* next, uint32_t changed, uint32_t lo, uint32_t len)
{
    for (uint32_t i = 0; i < r->ntargets; i++) {
        const target* t = &r->targets[i];
        uint32_t tlo, tlen;
        if (!t->dx1 || !target_window(r, t, &tlo, &tlen) || tlo >= (uint64_t)lo + len || lo >= (uint64_t)tlo + tlen)
            continue;
        for (uint32_t j = 0; j < RSX_TILE_COUNT; j++)
            if ((changed >> j & 1u) && (overlaps(t, RSX_RAW_LOCATION_MAIN, r->tiles[j].offset, r->tiles[j].size) ||
                                        overlaps(t, RSX_RAW_LOCATION_MAIN, next[j].offset, next[j].size)))
                return 1;
    }
    return 0;
}

/* Tile changes queued by guest threads, taken on the render thread. The targets over each changed tile's old and new
 * ranges go back to memory through the tiles as they were, and are dropped, so they come back through the new tiles
 * when next used: from the change on, the RSX reads and writes those bytes through the new tiles. The SDK has a tile's
 * offset and size be multiples of 64 KB (CELL_GCM_TILE_ALIGN_OFFSET and CELL_GCM_TILE_ALIGN_SIZE, as RPCS3's
 * rpcs3/Emu/RSX/gcm_enums.h lists them, read for the values only) and its pitch one cellGcmSetTile takes
 * (rsx_tiling.h). The tile's last band of 64 rows must also end below 4 GB, where the formula's block numbers fit. Any
 * other tile is taken as unbound, though ps3recomp's walker takes it. A tile is recorded where it is taken, like a
 * flip.
 *
 * `keep` is a walker write, {location, offset, pitch, row bytes, rows}, made before a change was taken: the walker
 * wrote through the new tiles already, so its bytes stay over what the targets put back where those reach them. */
static void take_tiles(brr* r, const uint32_t* keep)
{
    if (!SDL_GetAtomicInt(&r->tiles_pending)) return;
    uint32_t q[RSX_TILE_COUNT][6], bits;
    SDL_LockMutex(r->lock);
    bits = r->tiles_queued;
    memcpy(q, r->tile_queue, sizeof q);
    r->tiles_queued = 0;
    SDL_SetAtomicInt(&r->tiles_pending, 0);
    SDL_UnlockMutex(r->lock);
    rsx_tile next[RSX_TILE_COUNT];
    memcpy(next, r->tiles, sizeof next);
    for (uint32_t i = 0; i < RSX_TILE_COUNT; i++) {
        if (!(bits >> i & 1u)) continue;
        const uint32_t* a = q[i];
        rsx_tile t = {a[2], a[3], a[4], a[5] & 3u};
        if (a[1] != RSX_RAW_LOCATION_MAIN || !t.size || !t.pitch) {
            t.size = 0;
        } else if (((t.offset | t.size) & 0xFFFFu) || (uint64_t)t.offset + t.size + 64ull * t.pitch > 0x100000000ull ||
                   rsx_tile_address(&t, t.offset) == RSX_TILE_NO_ADDRESS) {
            static int warned;
            warn_once(&warned, "a tile with an offset, size or pitch that libgcm does not take, or that ends within "
                               "a band of 4 GB, is taken as unbound");
            t.size = 0;
        }
        if (!t.size) t = (rsx_tile){0, 0, 0, 0};
        next[i] = t;
    }
    rsx_tile old[RSX_TILE_COUNT];
    memcpy(old, r->tiles, sizeof old);
    uint32_t changed = 0;
    for (uint32_t i = 0; i < RSX_TILE_COUNT; i++)
        if ((bits >> i & 1u) && memcmp(&next[i], &old[i], sizeof next[i])) changed |= 1u << i;
    uint8_t *kept = NULL, *kg = NULL;
    uint32_t klo = 0, klen = 0;
    const uint64_t kspan = keep ? span_of(keep[2], keep[3], keep[4]) : 0;
    if (changed && keep && keep[0] == RSX_RAW_LOCATION_MAIN && keep[3] && keep[4] &&
        (keep[2] >= keep[3] || keep[4] == 1) && (uint64_t)keep[1] + kspan <= 0x100000000ull) {
        memcpy(r->tiles, next, sizeof next);
        const int win = tile_window(r, keep[0], keep[1], kspan, &klo, &klen);
        memcpy(r->tiles, old, sizeof old);
        if (win && change_reaches(r, next, changed, klo, klen) && (kg = guest_at(r, keep[0], klo, klen, 0)) &&
            (kept = (uint8_t*)malloc((size_t)keep[3] * keep[4]))) {
            memcpy(r->tiles, next, sizeof next);
            for (uint32_t y = 0; y < keep[4]; y++)
                view_copy(r, keep[0], kg, klo, klen, keep[1] + y * keep[2], kept + (size_t)y * keep[3], keep[3], 1);
            memcpy(r->tiles, old, sizeof old);
        }
    }
    for (uint32_t i = 0; i < RSX_TILE_COUNT; i++) {
        if (!(changed >> i & 1u)) continue;
        if (old[i].size) flush_range(r, RSX_RAW_LOCATION_MAIN, old[i].offset, old[i].size, 1, NULL);
        if (next[i].size) flush_range(r, RSX_RAW_LOCATION_MAIN, next[i].offset, next[i].size, 1, NULL);
    }
    memcpy(r->tiles, next, sizeof next);
    for (uint32_t i = 0; i < RSX_TILE_COUNT; i++)
        if (bits >> i & 1u) record(r, BRR_REC_TILE, q[i], 6, NULL, 0);
    /* Mapped again: brr_desc.guest doesn't promise a pointer outlasts the calls the flushes made. */
    if (kept && (kg = guest_at(r, keep[0], klo, klen, 0)))
        for (uint32_t y = 0; y < keep[4]; y++)
            view_copy(r, keep[0], kg, klo, klen, keep[1] + y * keep[2], kept + (size_t)y * keep[3], keep[3], 0);
    if (kept && kg) guest_bytes(r, keep[0], klo, klen); /* replay puts the kept bytes back after the write-back too */
    free(kept);
}

/* Flips queued by any thread, taken in order on the render thread. */
static void take_flips(brr* r)
{
    take_tiles(r, NULL);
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

/* ---- the 2D engines ------------------------------------------------------------------------------------------ */

/* libgcm's object handles and the subchannels it binds them to before the game runs, from RPCS3's reset image
 * (rpcs3/Emu/RSX/rsx_methods.cpp, read for facts only); PSL1GHT's librsx uses the same subchannels. A SET_OBJECT in
 * the FIFO binds another. */
static const uint32_t libgcm_objects[8] = {0x31337000u, 0x31337303u, 0,           0x313371C3u,
                                           0x31337A73u, 0x31337808u, 0x3137AF00u, 0xCAFEBABEu};

static uint8_t object_of(uint32_t handle)
{
    switch (handle) {
    case 0x31337000u: return OBJ_NV4097;
    case 0x31337303u: return OBJ_NV0039;
    case 0x313371C3u: return OBJ_NV3062;
    case 0x31337A73u: return OBJ_NV309E;
    case 0x31337808u: return OBJ_NV308A;
    case 0x3137AF00u: return OBJ_NV3089;
    case 0xCAFEBABEu: return OBJ_DRIVER; /* the driver methods, which the walker runs */
    default: return OBJ_NONE;
    }
}

/* The targets over guest memory that a CPU copy wrote, `rows` runs of `rbytes` bytes `pitch` apart, take the bytes.
 * `look` records the bytes they read for replay: not for the renderer's own copies, which replay makes again. */
static void into_targets(brr* r, uint32_t location, uint32_t offset, uint32_t pitch, uint32_t rbytes, uint32_t rows,
                         int look)
{
    const uint64_t size = span_of(pitch, rbytes, rows);
    for (uint32_t i = 0; i < r->ntargets; i++)
        if (overlaps(&r->targets[i], location, offset, size))
            wrote_into(r, &r->targets[i], offset, pitch, rbytes, rows, look);
}

/* NV0039 (memory to memory), by method offset. Facts from RPCS3 (rpcs3/Emu/RSX/NV47/HW/nv0039.cpp) and PSL1GHT's
 * rsxSetTransferData, read for facts only. */
#define NV0039_DMA_IN        0x0184u
#define NV0039_DMA_OUT       0x0188u
#define NV0039_OFFSET_IN     0x030Cu
#define NV0039_OFFSET_OUT    0x0310u
#define NV0039_PITCH_IN      0x0314u
#define NV0039_PITCH_OUT     0x0318u
#define NV0039_LINE_LENGTH   0x031Cu
#define NV0039_LINE_COUNT    0x0320u
#define NV0039_FORMAT        0x0324u
#define NV0039_BUFFER_NOTIFY 0x0328u
/* libgcm splits a copy into at most 2047 lines of at most 0x3FFFFF bytes, with pitches within +-32768 (PSL1GHT), so
 * none reaches 64 MB of work; one that does is a bad value. */
#define BRR_MAX_COPY (64ull << 20)

static int dma_location(uint32_t dma, uint32_t* location)
{
    if (dma != 0xFEED0000u && dma != 0xFEED0001u) return 0;
    *location = dma == 0xFEED0001u ? RSX_RAW_LOCATION_MAIN : RSX_RAW_LOCATION_LOCAL;
    return 1;
}

/* The bytes [*lo, *lo + *span) that `rows` runs of `rbytes` bytes, `pitch` apart from `offset` (either way), touch:
 * 0 when they leave a location's 4 GB. */
static int run_bytes(uint32_t offset, int32_t pitch, uint32_t rbytes, uint32_t rows, uint32_t* lo, uint64_t* span)
{
    const int64_t first = (int64_t)offset + (pitch < 0 ? (int64_t)pitch * (rows - 1u) : 0);
    const uint64_t s = (uint64_t)(pitch < 0 ? -(int64_t)pitch : pitch) * (rows - 1u) + rbytes;
    if (first < 0 || s > 0xFFFFFFFFull || (uint64_t)first + s > 0x100000000ull) return 0;
    *lo = (uint32_t)first;
    *span = s;
    return 1;
}

/* The copy below when its source or destination touches a tile: a line at a time, as the RSX sees memory. `s` and `d`
 * hold the guest bytes [ilo, ilo + ilen) and [olo, olo + olen) the two sides lie in. Every source line comes out
 * first, so a destination over the source takes the source as it was, as below; each destination line is read and
 * put back whole, so the bytes its stride skips stay. */
static void nv0039_tiled(brr* r, uint32_t lin, uint8_t* s, uint32_t ilo, uint32_t ilen, uint32_t lout, uint8_t* d,
                         uint32_t olo, uint32_t olen)
{
    const uint32_t* g = r->nv0039;
    const uint32_t len = g[NV0039_LINE_LENGTH >> 2], rows = g[NV0039_LINE_COUNT >> 2];
    const uint32_t fin = g[NV0039_FORMAT >> 2] & 0xFFu, fout = (g[NV0039_FORMAT >> 2] >> 8) & 0xFFu;
    const int64_t pin = (int32_t)g[NV0039_PITCH_IN >> 2], pout = (int32_t)g[NV0039_PITCH_OUT >> 2];
    const uint32_t sl = (len - 1u) * fin + 1u, dl = (len - 1u) * fout + 1u;
    uint8_t* src = (uint8_t*)malloc((size_t)len * rows);
    uint8_t* line = (uint8_t*)malloc(SDL_max(sl, dl));
    if (src && line) {
        for (uint32_t y = 0; y < rows; y++) {
            view_copy(r, lin, s, ilo, ilen, (uint32_t)(g[NV0039_OFFSET_IN >> 2] + y * pin), line, sl, 1);
            for (uint32_t x = 0; x < len; x++) src[(size_t)y * len + x] = line[(size_t)x * fin];
        }
        for (uint32_t y = 0; y < rows; y++) {
            const uint32_t at = (uint32_t)(g[NV0039_OFFSET_OUT >> 2] + y * pout);
            view_copy(r, lout, d, olo, olen, at, line, dl, 1);
            for (uint32_t x = 0; x < len; x++) line[(size_t)x * fout] = src[(size_t)y * len + x];
            view_copy(r, lout, d, olo, olen, at, line, dl, 0);
        }
    }
    free(src);
    free(line);
}

/* BUFFER_NOTIFY: LINE_COUNT lines of LINE_LENGTH bytes from OFFSET_IN to OFFSET_OUT, lines PITCH_IN and PITCH_OUT
 * bytes apart (signed). FORMAT's low byte is the source's byte stride and the next byte the destination's: one byte is
 * read every in-stride bytes and written every out-stride bytes. ps3recomp's walker does nothing for NV0039, so the
 * copy is made here, on the CPU, with the targets on both sides kept in step. */
static void nv0039_copy(brr* r)
{
    static int bad, unmapped;
    const uint32_t* g = r->nv0039;
    const uint32_t len = g[NV0039_LINE_LENGTH >> 2], rows = g[NV0039_LINE_COUNT >> 2];
    const uint32_t fin = g[NV0039_FORMAT >> 2] & 0xFFu, fout = (g[NV0039_FORMAT >> 2] >> 8) & 0xFFu;
    const int32_t pin = (int32_t)g[NV0039_PITCH_IN >> 2], pout = (int32_t)g[NV0039_PITCH_OUT >> 2];
    if (!len || !rows) return;
    uint32_t lin, lout, in, out;
    uint64_t sin, sout;
    if (!dma_location(g[NV0039_DMA_IN >> 2], &lin) || !dma_location(g[NV0039_DMA_OUT >> 2], &lout) || fin - 1u > 3u ||
        fout - 1u > 3u || (uint64_t)len * rows > BRR_MAX_COPY ||
        !run_bytes(g[NV0039_OFFSET_IN >> 2], pin, (len - 1u) * fin + 1u, rows, &in, &sin) ||
        !run_bytes(g[NV0039_OFFSET_OUT >> 2], pout, (len - 1u) * fout + 1u, rows, &out, &sout) ||
        sin > BRR_MAX_COPY || sout > BRR_MAX_COPY) {
        warn_once(&bad, "an NV0039 copy with a DMA, format or size the renderer does not take is skipped");
        return;
    }
    /* The guest bytes each side lies in: its range, or over a tile, the bands of the tile that hold it. */
    uint32_t ilo, ilen, olo, olen;
    if (!tile_window(r, lin, in, sin, &ilo, &ilen) || !tile_window(r, lout, out, sout, &olo, &olen) ||
        !guest_at(r, lin, ilo, ilen, 0) || !guest_at(r, lout, olo, olen, 0)) {
        warn_once(&unmapped, "an NV0039 copy outside mapped guest memory is skipped");
        return;
    }
    /* What the GPU drew on both sides goes back first: the targets over the destination then take whole pixels from
     * guest memory, and a copy may write only some bytes of a pixel, or skip bytes. Both sides are recorded before the
     * copy writes, so replay has them as they were; what the copy changes, replay makes again. */
    flush_range(r, lin, in, sin, 0, NULL);
    flush_range(r, lout, out, sout, 0, NULL);
    uint8_t* s = guest_at(r, lin, ilo, ilen, 1);
    uint8_t* d = guest_at(r, lout, olo, olen, 1);
    if (!s || !d) return;
    const uint32_t ap = (uint32_t)(pout < 0 ? -(int64_t)pout : pout), rb = (len - 1u) * fout + 1u;
    if (touches_tile(r, lin, in, sin) || touches_tile(r, lout, out, sout)) {
        nv0039_tiled(r, lin, s, ilo, ilen, lout, d, olo, olen);
        into_targets(r, lout, out, ap, rb, rows, 0);
        return;
    }
    /* A source and destination that overlap in the host's memory go through a copy of the source, as in RPCS3. */
    const int overlap = (uintptr_t)s < (uintptr_t)d + sout && (uintptr_t)d < (uintptr_t)s + sin;
    s += g[NV0039_OFFSET_IN >> 2] - in;
    d += g[NV0039_OFFSET_OUT >> 2] - out;
    uint8_t* tmp = NULL;
    uint32_t step = fin;
    int64_t sp = pin;
    if (overlap) {
        tmp = (uint8_t*)malloc((size_t)len * rows);
        if (!tmp) return;
        for (uint32_t y = 0; y < rows; y++)
            for (uint32_t x = 0; x < len; x++) tmp[(size_t)y * len + x] = s[(int64_t)y * pin + (int64_t)x * fin];
        s = tmp;
        step = 1;
        sp = len;
    }
    for (uint32_t y = 0; y < rows; y++) {
        const uint8_t* sr = s + (int64_t)y * sp;
        uint8_t* dr = d + (int64_t)y * pout;
        if (step == 1 && fout == 1) memcpy(dr, sr, len);
        else
            for (uint32_t x = 0; x < len; x++) dr[(size_t)x * fout] = sr[(size_t)x * step];
    }
    free(tmp);
    into_targets(r, lout, out, ap, rb, rows, 0);
}

/* ---- shader dump --------------------------------------------------------------------------------------------- */

/* BRR_SHADER_DUMP: each new program's disassembly, at its first draw. A capture holds every guest byte it reads,
 * so brr_replay prints the same. */
static void dump_one(brr* r, const char* kind, const brr_prog* p)
{
    static int full;
    for (uint32_t i = 0; i < r->ndumped; i++)
        if (r->dumped[i] == p->id) return;
    if (r->ndumped == SDL_arraysize(r->dumped)) {
        warn_once(&full, "shader dump: more than 256 programs, later ones are not printed");
        return;
    }
    const size_t n = brr_prog_text(p, BRR_TEXT_ASM, NULL, 0);
    char* text = (char*)malloc(n + 1);
    if (!text) return;
    brr_prog_text(p, BRR_TEXT_ASM, text, n + 1);
    r->dumped[r->ndumped++] = p->id;
    fprintf(stderr, "[brr] %s program %016llx:\n%s", kind, (unsigned long long)p->id, text);
    free(text);
}

/* ---- draws --------------------------------------------------------------------------------------------------- */

/* A copy of `size` guest bytes as the RSX sees them, what it has drawn included; to free. The game may write them
 * meanwhile: one copy is both what a capture holds and what is used. NULL when they are not all mapped. */
static uint8_t* rsx_bytes(brr* r, uint32_t location, uint32_t offset, uint32_t size)
{
    const int tiled = touches_tile(r, location, offset, size);
    uint32_t lo = offset, len = size;
    flush_range(r, location, offset, size, 0, NULL);
    if (tiled && !tile_window(r, location, offset, size, &lo, &len)) return NULL;
    uint8_t* g = guest_at(r, location, lo, len, 0);
    uint8_t* raw = g ? (uint8_t*)malloc(len) : NULL;
    if (!raw) return NULL;
    memcpy(raw, g, len);
    const uint32_t w[2] = {location, lo};
    record(r, BRR_REC_MEMORY, w, 2, raw, len);
    if (!tiled) return raw;
    uint8_t* bytes = (uint8_t*)malloc(size);
    if (bytes) view_copy(r, location, raw, lo, len, offset, bytes, size, 1);
    free(raw);
    return bytes;
}

/* The fragment program SHADER_PROGRAM names, fetched in growing windows until the decoder finds its END. 0 when there
 * is none or it can't be decoded, and says so. */
static int fetch_fp(brr* r, const rsx_dispatch* rsx, brr_prog* p)
{
    static int bad_location, unmapped, bad[8]; /* one per BRR_DECODE_* code */
    /* Read raw: rsx_dsp_fragment_program reads locations 0 and 3 as local. */
    const uint32_t v = rsx_dsp_reg(rsx, REG_SHADER_PROGRAM), offset = v & ~3u;
    if (!v) return 0;
    if ((v & 3u) - 1u > 1u) {
        warn_once(&bad_location,
                  "SHADER_PROGRAM names neither local nor main memory; the fragment program is not decoded");
        return 0;
    }
    const uint32_t location = (v & 3u) == 2u ? RSX_RAW_LOCATION_MAIN : RSX_RAW_LOCATION_LOCAL;
    const uint32_t wins[] = {256, 1024, 4096, 16384, 65536, brr_policy_default.fp_max_slots * 16u};
    for (size_t i = 0; i < SDL_arraysize(wins); i++) {
        const uint32_t win = (uint32_t)SDL_min((uint64_t)wins[i], 0x100000000ull - offset);
        /* shortcut: a program whose window runs past the end of mapped memory is skipped; upgrade to page-sized
         * windows when one shows up */
        uint8_t* bytes = rsx_bytes(r, location, offset, win);
        if (!bytes) {
            warn_once(&unmapped, "a fragment program reaches unmapped guest memory and is not decoded");
            return 0;
        }
        const int rc = brr_fp_decode(p, bytes, win, &brr_policy_default);
        free(bytes);
        if (!rc) return 1;
        if (rc != BRR_DECODE_NEED_MORE) {
            char msg[128];
            snprintf(msg, sizeof msg, "a fragment program is not decoded: %s", brr_prog_error(rc));
            warn_once(&bad[(rc + 4) & 7], msg);
            return 0;
        }
    }
    return 0;
}

/* Room for `count` elements of `size` bytes in a list that grows; 0 when memory runs out. */
static int grow(void** list, uint32_t* cap, uint32_t count, size_t size)
{
    if (count <= *cap) return 1;
    const uint32_t want = SDL_max(count, *cap * 2 + 16);
    void* p = realloc(*list, want * size);
    if (!p) return 0;
    *list = p;
    *cap = want;
    return 1;
}

static void on_begin(void* user, const rsx_dispatch* rsx, u32 prim)
{
    vertex_list* v = &((brr*)user)->verts;
    v->dropped = rsx->inline_dropped;
    v->prim = prim;
    v->source = VERTS_NONE;
    v->nbatches = v->nimm = v->failed = 0;
}

/* A draw takes its vertices from one source: when the game mixes them, only the last one's count. */
static vertex_list* vertices_from(brr* r, vertex_source source)
{
    vertex_list* v = &r->verts;
    if (v->source != source) v->nbatches = v->nimm = 0;
    v->source = source;
    return v;
}

static void add_batch(brr* r, vertex_source source, uint32_t first, uint32_t count)
{
    vertex_list* v = vertices_from(r, source);
    batch* last = v->nbatches ? &v->batches[v->nbatches - 1] : NULL;
    if (last && last->first + last->count == first) {
        last->count += count;
    } else if (v->nbatches < BRR_MAX_VERTICES &&
               grow((void**)&v->batches, &v->batch_cap, v->nbatches + 1, sizeof *v->batches)) {
        v->batches[v->nbatches++] = (batch){first, count};
    } else {
        v->failed = 1;
    }
}

static void on_draw_arrays(void* user, const rsx_dispatch* rsx, u32 first, u32 count)
{
    (void)rsx;
    add_batch((brr*)user, VERTS_ARRAYS, first, count);
}

static void on_draw_index_array(void* user, const rsx_dispatch* rsx, u32 first, u32 count)
{
    (void)rsx;
    add_batch((brr*)user, VERTS_INDEXED, first, count);
}

static void on_inline_array(void* user, const rsx_dispatch* rsx, const u8* data, u32 bytes)
{
    vertex_list* v = vertices_from((brr*)user, VERTS_INLINE);
    (void)rsx;
    v->inl = data; /* the dispatcher's own buffer, which stays until the next BEGIN */
    v->inl_bytes = bytes;
}

/* An attribute's value for all vertices. brr_create gives each its reset value, (0, 0, 0, 1), so zeros are the game's:
 * rsx_dsp_vertex_default takes them for registers never written. */
static void attribute_value(const rsx_dispatch* rsx, uint32_t i, float out[4])
{
    memcpy(out, &rsx->regs[(0x1C00u + 16u * i) >> 2], 16);
}

static void on_immediate_vertex(void* user, const rsx_dispatch* rsx)
{
    vertex_list* v = vertices_from((brr*)user, VERTS_IMMEDIATE);
    if (v->nimm == BRR_MAX_IMMEDIATE || !grow((void**)&v->imm, &v->imm_cap, v->nimm + 1, sizeof *v->imm)) {
        v->failed = 1;
        return;
    }
    for (u32 i = 0; i < 16; i++) attribute_value(rsx, i, v->imm[v->nimm][i]);
    v->nimm++;
}

/* One vertex attribute of a draw: an array in guest memory or in the inline stream, or one value for all vertices. */
typedef struct attribute {
    uint32_t type, size, stride;
    uint32_t frequency, modulo; /* frequency 0: one element a vertex, at (number + base) & wrap */
    uint32_t base, wrap;
    uint32_t location;
    uint64_t at;         /* the address of element 0 */
    const uint8_t* data; /* element `lo`; NULL when `value` stands for all */
    uint32_t lo, hi;     /* the elements read */
    float value[4];
} attribute;

/* A run of guest bytes several attributes share when they are interleaved. */
typedef struct byte_run {
    uint32_t location;
    uint64_t lo, hi;
    uint8_t* bytes;
} byte_run;

/* FREQUENCY_DIVIDER_OPERATION: an attribute with a divider repeats every `frequency` vertices (its bit set) or holds
 * one element for `frequency` of them. Frequency 1 with its bit set is one element for the whole draw, as ps3recomp
 * found in a game (rsx_vertex_formats.h); RPCS3 reads it as one a vertex. */
static uint32_t element_of(const attribute* a, uint32_t vertex)
{
    if (!a->frequency) return (vertex + a->base) & a->wrap;
    return a->modulo ? vertex % a->frequency : vertex / a->frequency;
}

/* Reads the guest memory of the arrays among the n attributes, for vertices lo to hi. The runs go to `runs`, at most
 * one an attribute, to free. 0 when some of it can't be read. */
static int fetch_arrays(brr* r, attribute* at, uint32_t n, uint32_t lo, uint32_t hi, byte_run* runs, uint32_t* nruns)
{
    static int unmapped;
    for (uint32_t i = 0; i < n; i++) {
        attribute* a = &at[i];
        if (!a->type) continue;
        if (!a->frequency) {
            a->lo = element_of(a, lo);
            a->hi = element_of(a, hi);
            if (a->hi < a->lo || hi - lo > a->wrap) { /* the numbers wrap: any element may be read */
                a->lo = 0;
                a->hi = a->wrap;
            }
        } else {
            a->lo = a->modulo ? 0 : lo / a->frequency;
            a->hi = a->modulo ? SDL_min(hi, a->frequency - 1) : hi / a->frequency;
        }
        byte_run run = {a->location, a->at + (uint64_t)a->lo * a->stride,
                        a->at + (uint64_t)a->hi * a->stride + brr_vertex_bytes(a->type, a->size), NULL};
        for (uint32_t k = 0; k < *nruns;) {
            if (runs[k].location != run.location || runs[k].lo > run.hi || run.lo > runs[k].hi) {
                k++;
                continue;
            }
            run.lo = SDL_min(run.lo, runs[k].lo);
            run.hi = SDL_max(run.hi, runs[k].hi);
            runs[k] = runs[--*nruns];
            k = 0;
        }
        runs[(*nruns)++] = run;
    }
    for (uint32_t k = 0; k < *nruns; k++) {
        /* shortcut: vertices spread over more than BRR_MAX_SPREAD are not drawn; read only the elements the indices
         * name when a game has such a draw */
        if (runs[k].hi - runs[k].lo <= BRR_MAX_SPREAD && runs[k].hi <= 0x100000000ull)
            runs[k].bytes = rsx_bytes(r, runs[k].location, (uint32_t)runs[k].lo, (uint32_t)(runs[k].hi - runs[k].lo));
        if (!runs[k].bytes) {
            warn_once(&unmapped, "a draw's vertices reach unmapped guest memory or lie too far apart; it is skipped");
            return 0;
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        const uint64_t first = at[i].at + (uint64_t)at[i].lo * at[i].stride;
        for (uint32_t k = 0; k < *nruns && at[i].type; k++)
            if (runs[k].location == at[i].location && first >= runs[k].lo && first < runs[k].hi)
                at[i].data = runs[k].bytes + (first - runs[k].lo);
    }
    return 1;
}

/* The draw's vertex numbers in order, and the points, lines or triangles they form as places in that order. */
typedef struct vertex_order {
    uint32_t* number; /* one for each vertex */
    uint32_t* corner; /* the list */
    uint32_t nvertices, ncorners;
    uint32_t lo, hi; /* the least and the greatest number */
} vertex_order;

static int order_vertices(brr* r, const rsx_dispatch* rsx, const vertex_list* v, vertex_order* o)
{
    static int unmapped, too_many;
    uint64_t total = v->source == VERTS_IMMEDIATE ? v->nimm : v->source == VERTS_INLINE ? v->ninline : 0;
    for (uint32_t b = 0; b < v->nbatches; b++) total += v->batches[b].count;
    if (total > BRR_MAX_VERTICES) warn_once(&too_many, "a draw of over 4 million vertices is not done; it is skipped");
    if (!total || total > BRR_MAX_VERTICES) return 0;
    const size_t max = brr_prim_max(v->prim, (size_t)total);
    o->number = (uint32_t*)malloc((size_t)(total + max) * sizeof *o->number);
    if (!o->number) return 0;
    o->corner = o->number + total;
    o->lo = 0xFFFFFFFFu;

    if (v->source != VERTS_INDEXED) {
        uint32_t n = 0;
        if (v->source == VERTS_ARRAYS) {
            for (uint32_t b = 0; b < v->nbatches; b++)
                for (uint32_t i = 0; i < v->batches[b].count; i++) o->number[n++] = v->batches[b].first + i;
        } else {
            for (; n < total; n++) o->number[n] = n;
        }
        o->nvertices = n;
        o->ncorners = (uint32_t)brr_prim_list(v->prim, 0, n, o->corner);
    } else {
        rsx_dsp_index_array ia;
        rsx_dsp_get_index_array(rsx, &ia);
        const uint32_t size = ia.is_u32 ? 4 : 2, stop = rsx_dsp_restart_index(rsx);
        const int restart = rsx_dsp_restart_index_enabled(rsx, (int)ia.is_u32);
        uint32_t n = 0, start = 0;
        uint64_t lo = UINT64_MAX, hi = 0; /* read at once: a batch may be one index, and reading a tile costs */
        for (uint32_t b = 0; b < v->nbatches; b++) {
            const uint64_t at = ia.offset + (uint64_t)v->batches[b].first * size;
            lo = SDL_min(lo, at);
            hi = SDL_max(hi, at + (uint64_t)v->batches[b].count * size);
        }
        uint8_t* all = hi - lo <= BRR_MAX_SPREAD && hi <= 0x100000000ull
                           ? rsx_bytes(r, ia.location, (uint32_t)lo, (uint32_t)(hi - lo)) : NULL;
        if (!all) {
            warn_once(&unmapped, "a draw's indices reach unmapped guest memory or lie too far apart; it is skipped");
            return 0;
        }
        for (uint32_t b = 0; b < v->nbatches; b++) {
            const uint8_t* p = all + (ia.offset + (uint64_t)v->batches[b].first * size - lo);
            for (uint32_t i = 0; i < v->batches[b].count; i++) {
                const uint32_t index = get_be(p + (size_t)i * size, size);
                if (restart && index == stop) {
                    o->ncorners += (uint32_t)brr_prim_list(v->prim, start, n - start, o->corner + o->ncorners);
                    start = n;
                } else {
                    o->number[n++] = index;
                }
            }
        }
        free(all);
        o->nvertices = n;
        o->ncorners += (uint32_t)brr_prim_list(v->prim, start, n - start, o->corner + o->ncorners);
    }
    for (uint32_t i = 0; i < o->nvertices; i++) {
        o->lo = SDL_min(o->lo, o->number[i]);
        o->hi = SDL_max(o->hi, o->number[i]);
    }
    return o->ncorners != 0;
}

/* Room for a draw in the open command buffer: for its samplers, and for `bytes` of vertices and indices in the block
 * that goes up before it; *offset is their place in r->geo. NULL when it can't be had. Nothing may submit between this
 * and the draw. */
static uint8_t* geometry(brr* r, uint32_t bytes, uint32_t nsampler, uint32_t* offset)
{
    bytes = (bytes + 15u) & ~15u;
    if (r->geo_map && bytes > r->geo_size - r->geo_used) submit(r);
    samplers(r, nsampler);
    if (!r->geo_map) {
        /* shortcut: a new pair of buffers for each submission; keep a ring of them when making them shows up in a
         * profile */
        r->geo_size = SDL_max(bytes, BRR_GEOMETRY_BYTES);
        r->geo_used = 0;
        const SDL_GPUTransferBufferCreateInfo ti = {SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, r->geo_size, 0};
        /* SDL_gpu.h calls these two usages together invalid, but SDL 3.4.22 takes them, in its debug mode too, and
         * both its drivers here join the two states; a newer SDL that refuses needs a second buffer. */
        const SDL_GPUBufferCreateInfo bi = {SDL_GPU_BUFFERUSAGE_VERTEX | SDL_GPU_BUFFERUSAGE_INDEX, r->geo_size, 0};
        r->geo_up = SDL_CreateGPUTransferBuffer(r->dev, &ti);
        r->geo = SDL_CreateGPUBuffer(r->dev, &bi);
        /* The upload's command buffer comes first: without it, draws would read memory nothing was written to. */
        r->geo_cmd = r->geo_up && r->geo ? SDL_AcquireGPUCommandBuffer(r->dev) : NULL;
        r->geo_map = r->geo_cmd ? (uint8_t*)SDL_MapGPUTransferBuffer(r->dev, r->geo_up, false) : NULL;
        if (!r->geo_map) {
            fprintf(stderr, "[brr] vertex memory: %s\n", SDL_GetError());
            if (r->geo_cmd) SDL_CancelGPUCommandBuffer(r->geo_cmd);
            if (r->geo_up) SDL_ReleaseGPUTransferBuffer(r->dev, r->geo_up);
            if (r->geo) SDL_ReleaseGPUBuffer(r->dev, r->geo);
            r->geo_up = NULL;
            r->geo = NULL;
            return NULL;
        }
        r->cmd_bytes += 2ull * r->geo_size;
    }
    *offset = r->geo_used;
    r->geo_used += bytes;
    return r->geo_map + *offset;
}

/* The colour targets a draw writes, then its depth target or NULL. 0 when one can't be had. */
static int bind_draw_targets(brr* r, const rsx_dsp_surface* s, const brr_surface_format* cf,
                             const brr_surface_format* zf, uint32_t sw, uint32_t sh, target* out[5], uint32_t* ncolor)
{
    static int overlap;
    /* Twice when one is missing: a target that was larger before keeps its size, so the next one over its old part
     * drops it, and the second time it is made as large as it is now. */
    for (int round = 0; round < 2; round++) {
        uint32_t location[5], offset[5], n = 0, found = 0;
        for (uint32_t i = 0; cf && i < 4; i++) {
            if (!(s->color_target & (1u << i))) continue;
            location[n] = s->color_location[i];
            offset[n] = s->color_offset[i];
            if (!surface_target(r, s, location[n], offset[n], s->color_pitch[i], cf, sw, sh)) return 0;
            n++;
        }
        *ncolor = n;
        if (zf) {
            location[n] = s->zeta_location;
            offset[n] = s->zeta_offset;
            if (!surface_target(r, s, location[n], offset[n], s->zeta_pitch, zf, sw, sh)) return 0;
            n++;
        }
        if (!n) return 0;
        /* Looked up again: binding one target moves the others in the list, and drops those it overlaps. */
        out[*ncolor] = NULL;
        for (uint32_t i = 0; i < n; i++) {
            out[i] = find_target(r, location[i], offset[i]);
            for (uint32_t k = 0; k < i; k++)
                if (out[k] == out[i]) out[i] = NULL;
            found += out[i] != NULL;
        }
        if (found == n) return 1;
    }
    warn_once(&overlap, "a draw whose colour or depth surfaces overlap is not done; it is skipped");
    return 0;
}

/* Where each of the vertex program's inputs comes from, lowest first; returns how many there are. */
static uint32_t find_attributes(const rsx_dispatch* rsx, vertex_list* v, uint16_t inputs, attribute at[16])
{
    const uint32_t dividers = rsx_dsp_reg(rsx, REG_FREQUENCY_DIVIDER), base = rsx_dsp_vertex_data_base_offset(rsx);
    const int arrays = v->source == VERTS_ARRAYS || v->source == VERTS_INDEXED;
    static int type0;
    uint32_t n = 0, stream = 0; /* bytes of one inline vertex so far */
    for (uint32_t i = 0; i < 16; i++) {
        attribute a;
        rsx_dsp_vertex_attr va;
        SDL_zero(a);
        rsx_dsp_get_vertex_attr(rsx, i, &va);
        const uint32_t bytes = brr_vertex_bytes(va.type, va.size);
        if (!va.type && va.size && inputs >> i & 1u && v->source != VERTS_IMMEDIATE)
            warn_once(&type0, "a vertex array of type 0 is not read; its attribute keeps one value for all vertices");
        if (bytes && v->source != VERTS_IMMEDIATE) {
            a.type = va.type;
            a.size = va.size;
            a.wrap = 0xFFFFFFFFu;
        }
        if (arrays) {
            a.stride = va.stride;
            a.location = va.location;
            a.at = rsx_dsp_resolve_vertex_offset(base, va.offset);
            a.modulo = dividers >> i & 1u;
            a.frequency = va.frequency == 1 && !a.modulo ? 0 : va.frequency;
            if (v->source == VERTS_INDEXED) {
                a.base = rsx_dsp_vertex_data_base_index(rsx);
                a.wrap = 0xFFFFFu;
            }
        } else if (a.type) {
            a.data = v->inl + stream; /* the attributes the stream holds follow each other in each vertex */
            stream += bytes;
        }
        attribute_value(rsx, i, a.value);
        if (inputs >> i & 1u) at[n++] = a;
    }
    if (!arrays)
        for (uint32_t i = 0; i < n; i++) at[i].stride = stream;
    v->ninline = v->source == VERTS_INLINE && stream ? v->inl_bytes / stream : 0;
    return n;
}

/* The draw's vertices as float4 for each input, and its indices, in the submission's block. */
static int put_vertices(brr* r, const rsx_dispatch* rsx, uint16_t inputs, uint32_t nsampler, uint32_t* vertices,
                        uint32_t* indices, uint32_t* nindices)
{
    vertex_list* v = &r->verts;
    attribute at[16];
    byte_run runs[16];
    vertex_order o;
    uint32_t nruns = 0;
    SDL_zero(o);
    const uint32_t n = find_attributes(rsx, v, inputs, at);
    int ok = order_vertices(r, rsx, v, &o);
    if (ok && (v->source == VERTS_ARRAYS || v->source == VERTS_INDEXED))
        ok = fetch_arrays(r, at, n, o.lo, o.hi, runs, &nruns);
    if (ok) {
        const uint32_t vbytes = o.nvertices * n * 16, ibytes = o.ncorners * 4;
        uint8_t* p = geometry(r, vbytes + ibytes, nsampler, vertices);
        ok = p != NULL;
        *indices = *vertices + vbytes;
        *nindices = o.ncorners;
        for (uint32_t a = 0, i = 0; ok && i < 16; i++) {
            if (!(inputs >> i & 1u)) continue;
            for (uint32_t k = 0; k < o.nvertices; k++) {
                float f[4];
                if (at[a].data) {
                    const uint32_t e = element_of(&at[a], o.number[k]) - at[a].lo;
                    brr_vertex_decode(at[a].type, at[a].size, at[a].data + (size_t)e * at[a].stride, f);
                } else {
                    memcpy(f, v->source == VERTS_IMMEDIATE ? v->imm[k][i] : at[a].value, sizeof f);
                }
                memcpy(p + ((size_t)k * n + a) * 16, f, sizeof f);
            }
            a++;
        }
        if (ok) memcpy(p + vbytes, o.corner, ibytes);
    }
    for (uint32_t i = 0; i < nruns; i++) free(runs[i].bytes);
    free(o.number);
    return ok;
}

/* What the fragment program's text depends on. */
static void shader_key(brr_hlsl_key* k, const rsx_dispatch* rsx, uint32_t ncolor)
{
    /* shortcut: every texture unit is 2D and white until textures are done (docs/plan.md, step 4) */
    SDL_zerop(k);
    k->control = (uint8_t)(rsx_dsp_shader_control(rsx) & BRR_FS_CONTROL_MASK);
    k->ncolor = (uint8_t)ncolor;
    k->two_side = rsx_dsp_reg(rsx, REG_TWO_SIDE_LIGHT) & 1u;
    k->fog_mode = (uint16_t)rsx_dsp_reg(rsx, REG_FOG_MODE);
    for (uint32_t i = 0; i < 10; i++)
        k->texcoord_2d |= (uint16_t)((rsx_dsp_reg(rsx, REG_TEX_COORD_CONTROL + 4 * i) & 1u) << i);
}

static void bind_white(brr* r, SDL_GPURenderPass* pass, const brr_shader* sh, int vertex)
{
    static int white;
    SDL_GPUTextureSamplerBinding b[16];
    if (sh->nsampler) warn_once(&white, "textures are not done yet; each one reads as white");
    for (uint32_t i = 0; i < sh->nsampler; i++) b[i] = (SDL_GPUTextureSamplerBinding){r->white, r->nearest};
    if (sh->nsampler && vertex) SDL_BindGPUVertexSamplers(pass, 0, b, sh->nsampler);
    else if (sh->nsampler) SDL_BindGPUFragmentSamplers(pass, 0, b, sh->nsampler);
}

/* shortcut: a render pass for each draw; keep one open while the targets stay the same when draws are measured
 * (docs/plan.md, step 5) */
static void draw(brr* r, const rsx_dispatch* rsx, const brr_prog* vp, const brr_prog* fp)
{
    static int no_format, no_depth;
    rsx_dsp_surface s;
    uint32_t sw, sh, ncolor, vertices, indices, nindices;
    brr_pipeline_key key;
    SDL_zero(key);
    key.corners = brr_prim_corners(r->verts.prim);
    take_surface(rsx, &s);
    if (!key.corners || !surface_swizzle(rsx, &s, &sw, &sh) || !zs_init(r)) return;

    brr_draw_state_get(&key.state, rsx, key.corners == 3);
    SDL_GPUDepthStencilState* zs = &key.state.zs;
    uint32_t written = 0; /* colour channels of any target */
    for (uint32_t i = 0; i < 4; i++) written |= key.state.blend[i].color_write_mask;
    const brr_surface_format *cf = NULL, *zf = NULL;
    if (s.color_target & 0xFu && written) {
        cf = brr_color_format(s.color_format);
        if (!cf || cf->rsx == 9) { /* B8 takes the blue output, and its texture holds red */
            warn_once(&no_format, "a draw to a B8 or G8B8 surface is not done yet; it is skipped");
            return;
        }
    }
    if (zs->enable_depth_test || zs->enable_stencil_test) {
        zf = brr_zeta_format(s.depth_format, (rsx_dsp_reg(rsx, REG_CONTROL0) >> 12) & 1u, r->no_d24s8);
        if (zf && zf->zeta == 4) { /* its texture holds the guest's bits, not depths */
            warn_once(&no_depth, "a draw to a 24-bit float depth surface is not done yet; it is skipped");
            return;
        }
    }
    /* What a test that is off holds makes no difference, and must not make another pipeline. */
    if (!zf || !zs->enable_depth_test) {
        zs->enable_depth_test = zs->enable_depth_write = false;
        zs->compare_op = SDL_GPU_COMPAREOP_INVALID;
    }
    if (!zf || !has_stencil(zf->sdl) || !zs->enable_stencil_test) {
        zs->enable_stencil_test = false;
        zs->compare_mask = zs->write_mask = 0;
        SDL_zero(zs->front_stencil_state);
        SDL_zero(zs->back_stencil_state);
    }
    if (zf && (zf->sdl == SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT || zf->sdl == SDL_GPU_TEXTUREFORMAT_D16_UNORM))
        key.state.raster.depth_bias_constant_factor *= r->bias_unit;

    target* t[5];
    if (!bind_draw_targets(r, &s, cf, zf, sw, sh, t, &ncolor)) return;
    target* z = zf ? t[ncolor] : NULL;
    uint32_t w = z ? z->width : 0xFFFFFFFFu, h = z ? z->height : 0xFFFFFFFFu;
    for (uint32_t i = 0; i < ncolor; i++) {
        w = SDL_min(w, t[i]->width);
        h = SDL_min(h, t[i]->height);
    }
    brr_draw_view view;
    brr_draw_view_get(&view, rsx, &s, w, h);
    if (view.x1 <= view.x0 || view.y1 <= view.y0 || (view.cull_all && key.corners == 3)) return;

    brr_hlsl_key hk;
    shader_key(&hk, rsx, ncolor);
    if (!r->pipelines) {
        r->pipelines = brr_pipelines_open(r->dev);
        if (!r->pipelines) return;
        brr_pipelines_set_cache_dir(r->pipelines, r->shader_cache_dir);
    }
    brr_pipelines_trim(r->pipelines);
    key.vs = brr_shader_get(r->pipelines, vp, &hk);
    key.fs = brr_shader_get(r->pipelines, fp, &hk);
    if (!key.vs || !key.fs || !key.vs->gpu || !key.fs->gpu) return;
    for (uint32_t i = 0; i < 4; i++) {
        if (i < ncolor) key.color[i] = t[i]->fmt->sdl;
        else SDL_zero(key.state.blend[i]);
    }
    key.ncolor = ncolor;
    key.zeta = z ? z->fmt->sdl : SDL_GPU_TEXTUREFORMAT_INVALID;
    if (!r->white) {
        r->white = new_texture(r, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, 1, 1);
        if (!r->white) return;
        clear_texture(r, r->white, (SDL_FColor){1, 1, 1, 1});
    }
    if (!put_vertices(r, rsx, key.vs->inputs, key.vs->nsampler + key.fs->nsampler, &vertices, &indices, &nindices) ||
        !cmd(r))
        return;
    /* After the vertices: SDL frees dropped pipelines when something is submitted, and a draw without vertices never
     * leads to that. */
    SDL_GPUGraphicsPipeline* pipeline = brr_pipeline_get(r->pipelines, &key);
    if (!pipeline) return;

    float inline_const[BRR_HLSL_FS_CONSTS][4] = {{0}};
    for (uint32_t i = 0, k = 0; i < fp->nslots && k < BRR_HLSL_FS_CONSTS; i++)
        if (fp->is_data[i]) memcpy(inline_const[k++], fp->words[i], 16);
    SDL_PushGPUVertexUniformData(cmd(r), 0, &view.vs, sizeof view.vs);
    SDL_PushGPUFragmentUniformData(cmd(r), 0, &view.fs, sizeof view.fs);
    for (uint32_t i = 1; i < key.vs->nuniform; i++)
        SDL_PushGPUVertexUniformData(cmd(r), i, rsx->constants[(i - 1) * BRR_HLSL_CBUF], BRR_HLSL_CBUF * 16);
    for (uint32_t i = 1; i < key.fs->nuniform; i++)
        SDL_PushGPUFragmentUniformData(cmd(r), i, inline_const[(i - 1) * BRR_HLSL_CBUF], BRR_HLSL_CBUF * 16);

    SDL_GPUColorTargetInfo ct[4];
    SDL_GPUDepthStencilTargetInfo dt;
    SDL_zeroa(ct);
    SDL_zero(dt);
    for (uint32_t i = 0; i < ncolor; i++) {
        ct[i].texture = t[i]->tex;
        ct[i].load_op = SDL_GPU_LOADOP_LOAD;
    }
    dt.texture = z ? z->tex : NULL;
    dt.load_op = dt.stencil_load_op = SDL_GPU_LOADOP_LOAD;
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd(r), ct, ncolor, z ? &dt : NULL);
    if (!pass) return;
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    const SDL_GPUViewport vp_host = {0, 0, (float)w, (float)h, view.min_depth, view.max_depth};
    const SDL_Rect scissor = {(int)view.x0, (int)view.y0, (int)(view.x1 - view.x0), (int)(view.y1 - view.y0)};
    SDL_SetGPUViewport(pass, &vp_host);
    SDL_SetGPUScissor(pass, &scissor);
    SDL_SetGPUBlendConstants(pass, view.blend_constant);
    SDL_SetGPUStencilReference(pass, view.stencil_ref);
    if (key.vs->inputs) SDL_BindGPUVertexBuffers(pass, 0, &(SDL_GPUBufferBinding){r->geo, vertices}, 1);
    SDL_BindGPUIndexBuffer(pass, &(SDL_GPUBufferBinding){r->geo, indices}, SDL_GPU_INDEXELEMENTSIZE_32BIT);
    bind_white(r, pass, key.vs, 1);
    bind_white(r, pass, key.fs, 0);
    SDL_DrawGPUIndexedPrimitives(pass, nindices, 1, 0, 0, 0);
    SDL_EndGPURenderPass(pass);

    for (uint32_t i = 0; i < ncolor; i++)
        if (key.state.blend[i].color_write_mask) mark_drawn(t[i], view.x0, view.y0, view.x1, view.y1);
    if (z && (zs->enable_depth_write || (zs->enable_stencil_test && zs->write_mask)))
        mark_drawn(z, view.x0, view.y0, view.x1, view.y1);
    spent(r, BRR_DRAW_BYTES);
}

/* At VERTEX_BEGIN_END(0), and earlier for batches that a method would change (ends_batches): the state is the draw's,
 * and its vertices have all arrived.
 * shortcut: both programs are decoded again at each draw, 11 us for 40 instructions each; keep the decoded ones when
 * draws are measured (docs/plan.md, step 5) */
static void on_end(void* user, const rsx_dispatch* rsx)
{
    static int bad[8], failed; /* one per BRR_DECODE_* code */
    brr* r = (brr*)user;
    brr_prog vp, fp;
    SDL_zero(fp);
    const int rc = brr_vp_decode(&vp, rsx->vp, rsx_dsp_vp_start(rsx), &brr_policy_default);
    if (rc) {
        char msg[128];
        snprintf(msg, sizeof msg, "a vertex program is not decoded: %s", brr_prog_error(rc));
        warn_once(&bad[(rc + 4) & 7], msg);
    } else if (r->dump) {
        dump_one(r, "vertex", &vp);
    }
    const int have_fp = fetch_fp(r, rsx, &fp);
    if (have_fp && r->dump) dump_one(r, "fragment", &fp);
    /* The dispatcher drops an inline stream over 64 KiB, but passes on what follows, from the middle of a vertex. */
    if (r->verts.failed || rsx->inline_dropped != r->verts.dropped)
        warn_once(&failed, "a draw has too many vertices, or memory ran out; it is skipped");
    else if (!rc && have_fp && r->verts.source) draw(r, rsx, &vp, &fp);
    r->verts.source = VERTS_NONE; /* the dispatcher reports an end with no begin too: nothing is drawn twice */
    if (!rc) brr_prog_free(&vp);
    if (have_fp) brr_prog_free(&fp);
}

/* ---- hooks --------------------------------------------------------------------------------------------------- */

/* Whether a method changes what the batches waiting for END were given with: the vertex base offset, the base index,
 * the arrays' offsets and the vertex program's constants may change between two batches of one BEGIN/END (RPCS3 cuts
 * the draw at the same ones, draw_call.inc.h). */
static int ends_batches(const brr* r, uint32_t m, uint32_t arg)
{
    if (!r->rsx->in_begin_end || (r->verts.source != VERTS_ARRAYS && r->verts.source != VERTS_INDEXED)) return 0;
    if (m >= 0x1F00u && m < 0x1F80u) return 1;
    return (m == 0x1738u || m == 0x173Cu || (m >= 0x1680u && m < 0x16C0u)) && rsx_dsp_reg(r->rsx, m) != arg;
}

static void hook_method(void* user, uint32_t method, uint32_t arg)
{
    brr* r = (brr*)user;
    take_flips(r);
    /* The object bound to the subchannel says which engine the method is for. NV3062, NV309E, NV308A and NV3089 stay
     * the walker's CPU copies for now, and the driver methods on subchannel 7 are the walker's. */
    const uint32_t sub = (method >> 13) & 7u, m = method & 0x1FFCu;
    if (m == 0) {
        static int unknown;
        r->bound[sub] = object_of(arg);
        if (!r->bound[sub])
            warn_once(&unknown, "a SET_OBJECT names an object the renderer does not know; its methods are ignored");
    } else if (r->bound[sub] == OBJ_NV4097) {
        if (ends_batches(r, m, arg)) on_end(r, r->rsx);
        rsx_dispatch_method(r->rsx, m, arg);
    } else if (r->bound[sub] == OBJ_NV0039 && m < sizeof r->nv0039) {
        r->nv0039[m >> 2] = arg;
        if (m == NV0039_BUFFER_NOTIFY) nv0039_copy(r);
    }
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

/* Before a label, report or other write that the game can order against GPU output: the targets that the PPU and
 * SPUs may read are written back, and the GPU work before the write finishes (docs/plan.md, "Correct by default"). */
static void hook_sync(void* user, uint32_t site, uint32_t arg)
{
    brr* r = (brr*)user;
    take_flips(r);
    target* ts[BRR_MAX_TARGETS];
    uint32_t n = 0;
    for (uint32_t i = 0; i < r->ntargets; i++) {
        target* t = &r->targets[i];
        if (t->dx1 && (t->location == RSX_RAW_LOCATION_MAIN || t->width * t->height <= BRR_SMALL_TARGET)) ts[n++] = t;
    }
    write_back(r, ts, n);
    submit(r);
    SDL_WaitForGPUIdle(r->dev);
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

/* The walker is about to read guest memory for a CPU copy: what the GPU drew there goes back first. */
static void hook_guest_read(void* user, uint32_t location, uint32_t offset, uint32_t pitch, uint32_t rbytes,
                            uint32_t rows)
{
    brr* r = (brr*)user;
    take_flips(r);
    flush_range(r, location, offset, span_of(pitch, rbytes, rows), 0, NULL);
    const uint32_t w[5] = {location, offset, pitch, rbytes, rows};
    record(r, BRR_REC_GUEST_READ, w, 5, NULL, 0);
}

/* The walker wrote guest memory in a CPU copy: the targets over it take the written pixels. */
static void hook_guest_wrote(void* user, uint32_t location, uint32_t offset, uint32_t pitch, uint32_t rbytes,
                             uint32_t rows)
{
    brr* r = (brr*)user;
    const uint32_t w[5] = {location, offset, pitch, rbytes, rows};
    take_tiles(r, w);
    /* The bytes are in memory already: the targets take them before a queued flip can look at either. */
    into_targets(r, location, offset, pitch, rbytes, rows, 1);
    record(r, BRR_REC_GUEST_WROTE, w, 5, NULL, 0);
    take_flips(r);
}

/* An SPU wrote guest memory. It comes from an SPU thread, where no GPU work can be done, and names a guest address
 * rather than an RSX offset; the next check of a target over it finds the write instead (validate).
 * shortcut: SPU writes into render targets land a row at a time at the next check; queue them for the render thread
 * if a game's SPUs write into targets the GPU draws next to. */
static void hook_guest_wrote_ea(void* user, uint32_t ea, uint32_t size)
{
    const uint32_t w[2] = {ea, size};
    record((brr*)user, BRR_REC_GUEST_WROTE_EA, w, 2, NULL, 0);
}

/* A tile change, from a guest thread: queued for take_tiles, the latest per tile. */
static void hook_tile(void* user, uint32_t index, uint32_t location, uint32_t offset, uint32_t size, uint32_t pitch,
                      uint32_t bank)
{
    brr* r = (brr*)user;
    if (index >= RSX_TILE_COUNT) return;
    const uint32_t w[6] = {index, location, offset, size, pitch, bank};
    SDL_LockMutex(r->lock);
    memcpy(r->tile_queue[index], w, sizeof w);
    r->tiles_queued |= 1u << index;
    SDL_SetAtomicInt(&r->tiles_pending, 1);
    SDL_UnlockMutex(r->lock);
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
        /* Blending: one, zero, add. */
        {0x0314u, 0x00010001u},        {0x0320u, 0x80068006u},
        /* Stencil, front then back: always, masks all on, keep. */
        {0x032Cu, 0xFFu},              {0x0330u, 0x207u},             {0x0338u, 0xFFu},
        {0x033Cu, 0x1E00u},            {0x0340u, 0x1E00u},            {0x0344u, 0x1E00u},
        {0x034Cu, 0xFFu},              {0x0350u, 0x207u},             {0x0358u, 0xFFu},
        {0x035Cu, 0x1E00u},            {0x0360u, 0x1E00u},            {0x0364u, 0x1E00u},
        /* CLIP_MAX 1.0; depth LESS with writes on; the viewport's rectangle at its largest; cull back faces. */
        {0x0398u, 0x3F800000u},        {0x0A6Cu, 0x201u},             {0x0A70u, 1u},
        {0x0A00u, 0x10000000u},        {0x0A04u, 0x10000000u},        {0x1830u, 0x405u},
        /* VIEWPORT_TRANSLATE and VIEWPORT_SCALE: 2048, 2048, 0.5, 0. */
        {0x0A20u, 0x45000000u},        {0x0A24u, 0x45000000u},        {0x0A28u, 0x3F000000u},
        {0x0A30u, 0x45000000u},        {0x0A34u, 0x45000000u},        {0x0A38u, 0x3F000000u},
        {REG_FOG_MODE, 0x800u},        {0x1DB0u, 0xFFFFFFFFu}, /* RESTART_INDEX */
        {0x1D88u, 0x1000u}, /* SHADER_WINDOW: the origin at the bottom, height 0 */
    };
    for (size_t i = 0; i < SDL_arraysize(seeds); i++) rsx->regs[seeds[i][0] >> 2] = seeds[i][1];
    /* VTX_ATTR_4F: (0, 0, 0, 1) for each attribute. */
    for (u32 i = 0; i < 16; i++) rsx->regs[(0x1C00u + i * 16u + 12u) >> 2] = 0x3F800000u;
}

brr* brr_create(const brr_desc* desc)
{
    brr* r = (brr*)calloc(1, sizeof *r);
    if (!r) return NULL;
    r->guest = desc->guest;
    r->guest_user = desc->guest_user;
    r->watch = desc->watch;
    r->clean_since = desc->clean_since;
    r->lock = SDL_CreateMutex();
    r->rsx = (rsx_dispatch*)malloc(sizeof *r->rsx);
    if (!r->lock || !r->rsx) goto fail;

    rsx_dispatch_sink sink;
    SDL_zero(sink);
    sink.user = r;
    sink.clear = on_clear;
    sink.begin = on_begin;
    sink.end = on_end;
    sink.draw_arrays = on_draw_arrays;
    sink.draw_index_array = on_draw_index_array;
    sink.inline_array = on_inline_array;
    sink.immediate_vertex = on_immediate_vertex;
    const char* dump = SDL_getenv("BRR_SHADER_DUMP");
    r->dump = dump && *dump && strcmp(dump, "0");
    rsx_dispatch_init(r->rsx, &sink);
    seed_reset_state(r->rsx);
    for (uint32_t i = 0; i < 8; i++) r->bound[i] = object_of(libgcm_objects[i]);
    r->nv0039[NV0039_DMA_IN >> 2] = 0xFEED0001u;
    r->nv0039[NV0039_DMA_OUT >> 2] = 0xFEED0000u;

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

    const char* dir = desc->shader_cache_dir ? desc->shader_cache_dir : SDL_getenv("BRR_SHADER_CACHE");
    if (dir && *dir) r->shader_cache_dir = SDL_strdup(dir);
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
    r->hooks.tile = hook_tile;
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
        for (uint32_t i = 0; i < r->ntargets; i++) {
            SDL_ReleaseGPUTexture(r->dev, r->targets[i].tex);
            free(r->targets[i].rows);
            free(r->targets[i].lin);
        }
        if (r->front) SDL_ReleaseGPUTexture(r->dev, r->front);
        if (r->white) SDL_ReleaseGPUTexture(r->dev, r->white);
        upload_geometry(r); /* frees its block */
        if (r->budget_fence) SDL_ReleaseGPUFence(r->dev, r->budget_fence);
        brr_pipelines_close(r->pipelines);
        for (uint32_t i = 0; i < BRR_MAX_PAINT; i++)
            if (r->paint[i]) SDL_ReleaseGPUTexture(r->dev, r->paint[i]);
        for (uint32_t i = 0; i < ZS_FORMATS; i++)
            for (int k = 0; k < ZS_KINDS; k++)
                if (r->zs_pipe[i][k]) SDL_ReleaseGPUGraphicsPipeline(r->dev, r->zs_pipe[i][k]);
        if (r->pack_pipe) SDL_ReleaseGPUGraphicsPipeline(r->dev, r->pack_pipe);
        for (int i = 0; i < 4; i++)
            if (r->sh[i]) SDL_ReleaseGPUShader(r->dev, r->sh[i]);
        if (r->nearest) SDL_ReleaseGPUSampler(r->dev, r->nearest);
        if (r->win_claimed) SDL_ReleaseWindowFromGPUDevice(r->dev, r->win);
        SDL_DestroyGPUDevice(r->dev);
    }
    if (r->win) SDL_DestroyWindow(r->win);
    SDL_free(r->shader_cache_dir);
    if (r->sdl_video) SDL_QuitSubSystem(SDL_INIT_VIDEO);
    brr_capture_close(r->cap);
    free(r->verts.batches);
    free(r->verts.imm);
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
    samplers(r, 1); /* the blit's: the window's texture belongs to the command buffer it is had with */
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
