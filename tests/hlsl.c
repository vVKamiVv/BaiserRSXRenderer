/* SPDX-License-Identifier: MPL-2.0 */
/*
 * brr_hlsl_test: the HLSL emitter end to end. Hand-encoded programs are decoded, emitted, compiled by DXC and drawn,
 * and one pixel of each target is compared with values worked out by hand from the instruction's definition, or
 * measured on a real RSX (RPCS3 issue #19778). SDL_GPU_DRIVER picks the driver, and with it DXIL or SPIR-V; a later
 * part compiles the cgcomp fixtures and random programs to both, and the last one tests the helper that runs DXC.
 */
#include "dxc.h"
#include "dxc_pipe.h"
#include "hlsl.h"
#include "pipeline.h"
#include "programs_cgcomp.h"
#include "shader_cache.h"

#include <SDL3/SDL.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#endif

static int g_failures;
#define CHECK(cond, ...)                                         \
    do {                                                         \
        if (!(cond)) {                                           \
            g_failures++;                                        \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                        \
            fputc('\n', stderr);                                 \
        }                                                        \
    } while (0)

#define INF INFINITY
#define NOT NAN

static float fbits(uint32_t u)
{
    float f;
    memcpy(&f, &u, 4);
    return f;
}

/* ---- fragment program encoder: fields of RPCS3 RSXFragmentProgram.h ---- */

typedef struct code { uint32_t w[1700][4]; uint32_t n; uint32_t* last; } code;

#define FSW(x, y, z, w) ((uint32_t)((x) | (y) << 2 | (z) << 4 | (w) << 6))
#define ID FSW(0, 1, 2, 3)
#define R(n) ((uint32_t)(n) << 2 | ID << 9)
#define H(n) (R(n) | 1u << 8)
#define IN (1u | ID << 9) /* the input W0 13-16 selects */
#define K (2u | ID << 9)  /* the constant in the slot after */
#define FNEG (1u << 17)
#define SWZ(o, x, y, z, w) (((o) & ~(0xFFu << 9)) | FSW(x, y, z, w) << 9)
#define DR(n) ((uint32_t)(n) << 1)
#define DH(n) (DR(n) | 1u << 7)
#define NODST (0x3Fu << 1 | 1u << 30)
enum { FL = 0, LT = 1, EQ = 2, LE = 3, GT = 4, NE = 5, GE = 6, TR = 7 };
enum { WPOS = 0, COL0 = 1, COL1 = 2, FOGC = 3, TEX0 = 4, FACING = 14 };

static uint32_t* op(code* c, uint32_t opcode, uint32_t dst, uint32_t s0, uint32_t s1, uint32_t s2)
{
    uint32_t* w = c->last = c->w[c->n++];
    w[0] = dst | 0xFu << 9 | (opcode & 63) << 24;
    w[1] = s0 | (uint32_t)TR << 18 | ID << 21;
    w[2] = s1 | (opcode >> 6) << 31;
    w[3] = s2;
    return w;
}
static uint32_t* mov(code* c, uint32_t dst, uint32_t s0)
{
    return op(c, 0x01, dst, s0, 0, 0);
}
/* MOV dst, {x, y, z, w} */
static uint32_t* movk(code* c, uint32_t dst, float x, float y, float z, float w)
{
    const float v[4] = {x, y, z, w};
    uint32_t* i = mov(c, dst, K);
    memcpy(c->w[c->n++], v, 16);
    return i;
}
static uint32_t* input(uint32_t* w, uint32_t n) { w[0] |= n << 13; return w; }
static uint32_t* mask(uint32_t* w, uint32_t m) { w[0] = (w[0] & ~(0xFu << 9)) | m << 9; return w; }
static uint32_t* prec(uint32_t* w, uint32_t p) { w[0] |= p << 22; return w; }
static uint32_t* sat(uint32_t* w) { w[0] |= 1u << 31; return w; }
static uint32_t* setcc(uint32_t* w) { w[0] |= 1u << 8; return w; }
static uint32_t* scale(uint32_t* w, uint32_t s) { w[2] |= s << 28; return w; }
static uint32_t* cond(uint32_t* w, uint32_t c, uint32_t swz)
{
    w[1] = (w[1] & ~(0x7FFu << 18)) | c << 18 | swz << 21;
    return w;
}
/* Flow ops have no destination; else, end and loop offsets are in dwords from the program's start. */
static uint32_t* flow(code* c, uint32_t opcode, uint32_t cnd)
{
    return cond(op(c, opcode, NODST, 0, 0, 0), cnd, FSW(0, 0, 0, 0));
}
static uint32_t* loop(code* c, uint32_t opcode, uint32_t count, uint32_t init, uint32_t incr)
{
    uint32_t* w = flow(c, opcode, TR);
    w[2] |= count << 2 | init << 10 | incr << 19;
    return w;
}

static int decode_fp(brr_prog* p, code* c)
{
    static uint8_t m[sizeof c->w];
    c->last[0] |= 1; /* END */
    for (uint32_t i = 0; i < c->n * 4; i++) {
        const uint32_t w = c->w[i / 4][i % 4];
        m[4 * i] = (uint8_t)(w >> 8), m[4 * i + 1] = (uint8_t)w;
        m[4 * i + 2] = (uint8_t)(w >> 24), m[4 * i + 3] = (uint8_t)(w >> 16);
    }
    return brr_fp_decode(p, m, c->n * 16, &brr_policy_default);
}

/* ---- vertex program encoder: envytools docs/hw/graph/xf/isa.rst, Curie column, bit 0 = END ---- */

#define F(bit, width) ((bit) | (width) << 8)
enum {
    V_END = F(0, 1), V_CIN = F(1, 1), V_DST = F(2, 5), V_STMP = F(7, 6), V_VMASK = F(13, 4), V_SMASK = F(17, 4),
    V_S2 = F(21, 17), V_S1 = F(38, 17), V_S0 = F(55, 17), V_INPUT = F(72, 4), V_CIDX = F(76, 10), V_VOP = F(86, 5),
    V_SOP = F(91, 5), V_ASWZ = F(96, 2), V_CCSWZ = F(98, 8), V_COND = F(106, 3), V_TEST = F(109, 1),
    V_CC14 = F(110, 1), V_VTMP = F(111, 6), V_ASEL = F(120, 1), V_SAT = F(122, 1), V_IIN = F(123, 1),
    V_CC29 = F(125, 1), V_VRES = F(126, 1), V_TARGET = F(29, 9), V_TARGET9 = F(119, 1), V_BBIT = F(23, 5),
    V_BIF = F(28, 1),
};
#define VSW(x, y, z, w) ((uint32_t)((x) << 6 | (y) << 4 | (z) << 2 | (w)))
#define VID VSW(0, 1, 2, 3)
#define T(r) (1u | (uint32_t)(r) << 2 | VID << 8)
#define V (2u | VID << 8)
#define C (3u | VID << 8)
#define SETCC V_CC14, 1, V_CC29, 1

typedef struct store { uint32_t w[BRR_VP_SLOTS][4]; uint32_t n; } store;

static void set(uint32_t w[4], uint32_t f, uint32_t v)
{
    for (uint32_t k = 0; k < f >> 8; k++) {
        const uint32_t n = (f & 0xFF) + k;
        w[3 - n / 32] = (w[3 - n / 32] & ~(1u << n % 32)) | (v >> k & 1u) << n % 32;
    }
}
/* One slot of field and value pairs, up to a field 0, over a slot that does nothing. */
static void slot(store* s, ...)
{
    uint32_t* w = s->w[s->n++];
    va_list a;
    memset(w, 0, 16);
    set(w, V_VTMP, 0x3F), set(w, V_STMP, 0x3F), set(w, V_DST, 0x1F), set(w, V_COND, TR), set(w, V_CCSWZ, VID);
    set(w, V_S0, V), set(w, V_S1, V), set(w, V_S2, V);
    va_start(a, s);
    for (int f; (f = va_arg(a, int)) != 0;)
        set(w, (uint32_t)f, (uint32_t)va_arg(a, int));
    va_end(a);
}
/* One slot of a vector op writing r<dst> or, from O up, o[dst - O]. */
enum { O = 0x100, O_TEX0 = O + 7 };
static void vec(store* s, uint32_t opcode, uint32_t dst, uint32_t s0, uint32_t s1, uint32_t s2, uint32_t cidx)
{
    const int o = dst >= O;
    slot(s, V_VOP, opcode, V_VMASK, 0xF, o ? V_DST : V_VTMP, dst & 0xFF, V_VRES, o, V_S0, s0, V_S1, s1, V_S2, s2,
         V_CIDX, cidx, 0);
}
static void vend(store* s)
{
    set(s->w[s->n - 1], V_END, 1);
}

/* ---- the GPU ---- */

static SDL_GPUDevice* g_dev;
static brr_dxc* g_dxc;
static int g_spirv;
enum { ATTRS = 16, SIDE = 4 };

/* Everything a draw uses besides its programs; reset() gives the defaults. */
static struct {
    brr_hlsl_key key;
    brr_hlsl_policy pol;
    brr_policy dec; /* the vertex program is decoded with this, from slot `start` */
    uint32_t start;
    brr_vs_state vs;
    brr_fs_state fs;
    float in[ATTRS][4]; /* v[1..15], the same at each vertex */
    float w;            /* clip w; the depth is always 0.5 */
    int flip;           /* wind the triangle the other way, so its back faces */
    int depth;          /* test depth LESS against a buffer cleared to 0.5 */
    float c[512][4];
    double tol;
} g;
static float g_out[4][4];
static SDL_GPUTexture* g_tex[6]; /* by BRR_DIM_*, then a 2D and a cube depth texture */
static SDL_GPUSampler* g_samp[2];

static void reset(void)
{
    memset(&g, 0, sizeof g);
    g.key.control = 0x40;
    g.key.ncolor = 1;
    g.key.fog_mode = BRR_FOG_LINEAR;
    g.pol = brr_hlsl_policy_default;
    g.dec = brr_policy_default;
    g.vs.pos_scale[0] = g.vs.pos_scale[1] = g.vs.pos_scale[2] = 1.0f;
    g.fs.wpos[0] = g.fs.wpos[1] = 1.0f;
    for (int i = 0; i < ATTRS; i++)
        g.in[i][3] = 1.0f;
    g.w = 1.0f;
}

static brr_shader build(const char* name, const brr_prog* p)
{
    brr_shader shader = {0};
    brr_hlsl h;
    const int e = brr_hlsl_emit(&h, p, &g.key, &g.pol);
    CHECK(e == BRR_HLSL_OK, "%s: emit gives %d", name, e);
    if (e != BRR_HLSL_OK)
        return shader;
    SDL_GPUShaderCreateInfo ci;
    SDL_zero(ci);
    void* bin = brr_dxc_compile(g_dxc, p->stage, g_spirv, h.text, h.len, &ci.code_size);
    CHECK(bin, "%s: %s\n%s", name, SDL_GetError(), h.text);
    ci.code = bin;
    ci.entrypoint = "main";
    ci.format = g_spirv ? SDL_GPU_SHADERFORMAT_SPIRV : SDL_GPU_SHADERFORMAT_DXIL;
    ci.stage = p->stage == BRR_VERTEX ? SDL_GPU_SHADERSTAGE_VERTEX : SDL_GPU_SHADERSTAGE_FRAGMENT;
    ci.num_samplers = h.nsampler;
    ci.num_uniform_buffers = h.nuniform;
    shader.gpu = bin ? SDL_CreateGPUShader(g_dev, &ci) : NULL;
    CHECK(shader.gpu || !bin, "%s: shader: %s", name, SDL_GetError());
    shader.inputs = p->inputs;
    shader.nuniform = h.nuniform;
    shader.nsampler = h.nsampler;
    memcpy(shader.unit, h.unit, sizeof shader.unit);
    brr_hlsl_free(&h);
    SDL_free(bin);
    return shader;
}

static SDL_GPUTexture* texture(SDL_GPUTextureType type, SDL_GPUTextureFormat f, SDL_GPUTextureUsageFlags use,
                               Uint32 side, Uint32 layers, Uint32 levels)
{
    SDL_GPUTextureCreateInfo ti;
    SDL_zero(ti);
    ti.type = type;
    ti.format = f;
    ti.usage = use;
    ti.width = ti.height = side;
    ti.layer_count_or_depth = layers;
    ti.num_levels = levels;
    SDL_GPUTexture* t = SDL_CreateGPUTexture(g_dev, &ti);
    CHECK(t, "texture: %s", SDL_GetError());
    return t;
}

static SDL_GPUDepthStencilTargetInfo depth_target(SDL_GPUTexture* t)
{
    SDL_GPUDepthStencilTargetInfo dt;
    SDL_zero(dt);
    dt.texture = t;
    dt.clear_depth = 0.5f;
    dt.load_op = SDL_GPU_LOADOP_CLEAR;
    dt.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
    dt.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
    return dt;
}

/* Samplers get the unit's texture by the key: its dimension, or the depth texture when it compares. */
static void bind_textures(SDL_GPURenderPass* rp, const brr_shader* h, int vertex)
{
    SDL_GPUTextureSamplerBinding b[16];
    for (uint32_t i = 0; i < h->nsampler; i++) {
        const uint32_t u = h->unit[i], dim = g.key.tex_dim[u];
        const int cmp = !vertex && g.key.shadow >> u & 1 && dim != BRR_DIM_3D;
        b[i].texture = g_tex[!cmp ? dim : dim == BRR_DIM_CUBE ? 5 : 4];
        b[i].sampler = g_samp[cmp];
    }
    if (h->nsampler && vertex)
        SDL_BindGPUVertexSamplers(rp, 0, b, h->nsampler);
    else if (h->nsampler)
        SDL_BindGPUFragmentSamplers(rp, 0, b, h->nsampler);
}

/* Draws a triangle over SIDE x SIDE targets cleared to -99 and reads pixel (1, 1) of each into g_out. */
static void draw_shaders(const char* name, const brr_prog* fp, const brr_shader* vs, const brr_shader* fs)
{
    static const float corner[3][2] = {{-1, -1}, {3, -1}, {-1, 3}}; /* counter-clockwise with y up */
    float vb[3][ATTRS][4];
    static float k[BRR_HLSL_FS_CONSTS][4];
    memset(g_out, 0x7B, sizeof g_out);
    if (!vs->gpu || !fs->gpu) return;
    for (int i = 0; i < 3; i++) {
        memcpy(vb[i], g.in, sizeof vb[i]);
        const float* p = corner[g.flip ? 2 - i : i];
        vb[i][0][0] = p[0] * g.w, vb[i][0][1] = p[1] * g.w, vb[i][0][2] = 0.5f * g.w, vb[i][0][3] = g.w;
    }
    for (uint32_t i = 0, n = 0; i < fp->nslots; i++)
        if (fp->is_data[i])
            memcpy(k[n++], fp->words[i], 16);

    const SDL_GPUVertexBufferDescription bd = {0, sizeof vb[0], SDL_GPU_VERTEXINPUTRATE_VERTEX, 0};
    SDL_GPUVertexAttribute at[ATTRS];
    for (Uint32 i = 0; i < ATTRS; i++)
        at[i] = (SDL_GPUVertexAttribute){i, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, i * 16};
    SDL_GPUColorTargetDescription cd[4];
    SDL_GPUGraphicsPipelineCreateInfo pi;
    SDL_zero(cd);
    SDL_zero(pi);
    for (int i = 0; i < 4; i++)
        cd[i].format = SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT;
    pi.vertex_shader = vs->gpu;
    pi.fragment_shader = fs->gpu;
    pi.vertex_input_state = (SDL_GPUVertexInputState){&bd, 1, at, ATTRS};
    pi.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    pi.target_info.color_target_descriptions = cd;
    pi.target_info.num_color_targets = g.key.ncolor;
    if (g.depth) {
        pi.depth_stencil_state.enable_depth_test = true;
        pi.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS;
        pi.target_info.has_depth_stencil_target = true;
        pi.target_info.depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
    }
    SDL_GPUGraphicsPipeline* pipe = SDL_CreateGPUGraphicsPipeline(g_dev, &pi);
    CHECK(pipe, "%s: pipeline: %s", name, SDL_GetError());
    if (!pipe) return;

    enum { ROW = SIDE * 16, BYTES = ROW * SIDE };
    static SDL_GPUBuffer* buf;
    static SDL_GPUTransferBuffer *up, *down;
    static SDL_GPUTexture *rt[4], *zt;
    if (!buf) {
        const SDL_GPUBufferCreateInfo bi = {SDL_GPU_BUFFERUSAGE_VERTEX, sizeof vb, 0};
        const SDL_GPUTransferBufferCreateInfo ui = {SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, sizeof vb, 0};
        const SDL_GPUTransferBufferCreateInfo di = {SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, 4 * BYTES, 0};
        buf = SDL_CreateGPUBuffer(g_dev, &bi);
        up = SDL_CreateGPUTransferBuffer(g_dev, &ui);
        down = SDL_CreateGPUTransferBuffer(g_dev, &di);
        for (int i = 0; i < 4; i++)
            rt[i] = texture(SDL_GPU_TEXTURETYPE_2D, cd[0].format, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET, SIDE, 1, 1);
        zt = texture(SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
                     SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET, SIDE, 1, 1);
    }
    memcpy(SDL_MapGPUTransferBuffer(g_dev, up, true), vb, sizeof vb);
    SDL_UnmapGPUTransferBuffer(g_dev, up);
    SDL_GPUCommandBuffer* cb = SDL_AcquireGPUCommandBuffer(g_dev);
    SDL_GPUCopyPass* cp = SDL_BeginGPUCopyPass(cb);
    SDL_UploadToGPUBuffer(cp, &(SDL_GPUTransferBufferLocation){up, 0}, &(SDL_GPUBufferRegion){buf, 0, sizeof vb}, true);
    SDL_EndGPUCopyPass(cp);
    SDL_PushGPUVertexUniformData(cb, 0, &g.vs, sizeof g.vs);
    SDL_PushGPUFragmentUniformData(cb, 0, &g.fs, sizeof g.fs);
    for (uint32_t i = 1; i < vs->nuniform; i++)
        SDL_PushGPUVertexUniformData(cb, i, g.c[(i - 1) * BRR_HLSL_CBUF], BRR_HLSL_CBUF * 16);
    for (uint32_t i = 1; i < fs->nuniform; i++)
        SDL_PushGPUFragmentUniformData(cb, i, k[(i - 1) * BRR_HLSL_CBUF], BRR_HLSL_CBUF * 16);
    SDL_GPUColorTargetInfo ct[4];
    SDL_zero(ct);
    for (int i = 0; i < 4; i++) {
        ct[i].texture = rt[i];
        ct[i].load_op = SDL_GPU_LOADOP_CLEAR;
        ct[i].clear_color = (SDL_FColor){-99, -99, -99, -99};
    }
    const SDL_GPUDepthStencilTargetInfo dt = depth_target(zt);
    SDL_GPURenderPass* rp = SDL_BeginGPURenderPass(cb, ct, g.key.ncolor, g.depth ? &dt : NULL);
    SDL_BindGPUGraphicsPipeline(rp, pipe);
    SDL_BindGPUVertexBuffers(rp, 0, &(SDL_GPUBufferBinding){buf, 0}, 1);
    bind_textures(rp, vs, 1);
    bind_textures(rp, fs, 0);
    SDL_DrawGPUPrimitives(rp, 3, 1, 0, 0);
    SDL_EndGPURenderPass(rp);
    cp = SDL_BeginGPUCopyPass(cb);
    for (Uint32 i = 0; i < g.key.ncolor; i++)
        SDL_DownloadFromGPUTexture(cp, &(SDL_GPUTextureRegion){.texture = rt[i], .w = SIDE, .h = SIDE, .d = 1},
                                   &(SDL_GPUTextureTransferInfo){down, i * BYTES, SIDE, SIDE});
    SDL_EndGPUCopyPass(cp);
    SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cb);
    CHECK(fence && SDL_WaitForGPUFences(g_dev, true, &fence, 1), "%s: %s", name, SDL_GetError());
    SDL_ReleaseGPUFence(g_dev, fence);
    const uint8_t* m = SDL_MapGPUTransferBuffer(g_dev, down, false);
    for (Uint32 i = 0; m && i < g.key.ncolor; i++)
        memcpy(g_out[i], m + i * BYTES + ROW + 16, 16);
    SDL_UnmapGPUTransferBuffer(g_dev, down);
    SDL_ReleaseGPUGraphicsPipeline(g_dev, pipe);
}

static void draw(const char* name, const brr_prog* vp, const brr_prog* fp)
{
    const brr_shader vs = build(name, vp), fs = build(name, fp);
    draw_shaders(name, fp, &vs, &fs);
    SDL_ReleaseGPUShader(g_dev, vs.gpu);
    SDL_ReleaseGPUShader(g_dev, fs.gpu);
}

static void want(const char* name, int target, float x, float y, float z, float w)
{
    const float e[4] = {x, y, z, w}, *o = g_out[target];
    int ok = 1;
    for (int i = 0; i < 4; i++)
        ok &= o[i] == e[i] || (isnan(o[i]) && isnan(e[i])) || fabs((double)o[i] - e[i]) <= g.tol;
    CHECK(ok, "%s, target %d: (%.9g, %.9g, %.9g, %.9g), wanted (%.9g, %.9g, %.9g, %.9g)", name, target, o[0], o[1],
          o[2], o[3], x, y, z, w);
}

/* Drawn with o[n] = v[n]. */
static void run_fp(const char* name, code* c)
{
    static store s;
    static brr_prog vp;
    if (!s.n) {
        for (uint32_t i = 0; i < 16; i++) {
            vec(&s, 1, O + i, V, V, V, 0);
            set(s.w[i], V_INPUT, i);
        }
        vend(&s);
        CHECK(brr_vp_decode(&vp, s.w[0], 0, &brr_policy_default) == BRR_DECODE_OK, "the plain vertex program decodes");
    }
    brr_prog fp;
    const int e = decode_fp(&fp, c);
    CHECK(e == BRR_DECODE_OK, "%s: %s", name, brr_prog_error(e));
    if (e == BRR_DECODE_OK)
        draw(name, &vp, &fp);
    brr_prog_free(&fp);
}

/* Targets 0-3 = the TEX0, TEX1, COL0 and COL1 the vertex program wrote. */
static void run_vp(const char* name, store* s)
{
    code c = {0};
    brr_prog vp, fp;
    input(mov(&c, DR(0), IN), TEX0);
    input(mov(&c, DR(2), IN), TEX0 + 1);
    input(mov(&c, DR(3), IN), COL0);
    input(mov(&c, DR(4), IN), COL1);
    g.key.ncolor = 4;
    vend(s);
    const int e = brr_vp_decode(&vp, s->w[0], g.start, &g.dec), f = decode_fp(&fp, &c);
    CHECK(e == BRR_DECODE_OK && f == BRR_DECODE_OK, "%s: %s", name, brr_prog_error(e ? e : f));
    if (e == BRR_DECODE_OK && f == BRR_DECODE_OK)
        draw(name, &vp, &fp);
    brr_prog_free(&vp);
    brr_prog_free(&fp);
}

/* ---- fragment programs ---- */

static void test_fp_ops(void)
{
    static const struct {
        const char* name;
        uint32_t op;
        float a[4], b[4], c[4], want[4];
        double tol;
    } k[] = {
        {"MOV", 0x01, {1, -2, INF, NOT}, {0}, {0}, {1, -2, INF, NOT}, 0},
        {"MUL", 0x02, {2, 0, -3, 0}, {4, INF, .5f, 7}, {0}, {8, NOT, -1.5f, 0}, 0},
        {"ADD", 0x03, {1, 2, INF, -1}, {3, -5, -INF, 1}, {0}, {4, -3, NOT, 0}, 0},
        {"MAD", 0x04, {1, 2, 3, 4}, {5, 6, 7, 8}, {9, 10, 11, -32}, {14, 22, 32, 0}, 0},
        {"DP3", 0x05, {1, 2, 3, 100}, {4, 5, 6, 100}, {0}, {32, 32, 32, 32}, 0},
        {"DP4", 0x06, {1, 2, 3, 4}, {4, 5, 6, 7}, {0}, {60, 60, 60, 60}, 0},
        {"DST", 0x07, {99, 2, 3, 99}, {99, 4, 99, 5}, {0}, {1, 8, 3, 5}, 0},
        {"MIN", 0x08, {1, -2, 3, INF}, {2, -3, 3, 4}, {0}, {1, -3, 3, 4}, 0},
        {"MAX", 0x09, {1, -2, 3, -INF}, {2, -3, 3, 4}, {0}, {2, -2, 3, 4}, 0},
        {"SLT", 0x0A, {1, 2, 3, NOT}, {2, 2, 2, 1}, {0}, {1, 0, 0, 0}, 0},
        {"SGE", 0x0B, {1, 2, 3, NOT}, {2, 2, 2, 1}, {0}, {0, 1, 1, 0}, 0},
        {"SLE", 0x0C, {1, 2, 3, NOT}, {2, 2, 2, 1}, {0}, {1, 1, 0, 0}, 0},
        {"SGT", 0x0D, {1, 2, 3, NOT}, {2, 2, 2, 1}, {0}, {0, 0, 1, 0}, 0},
        {"SNE", 0x0E, {NOT, 1, 2, 0}, {NOT, 1, 3, -0.0f}, {0}, {1, 0, 1, 0}, 0},
        {"SEQ", 0x0F, {NOT, 1, 2, 0}, {NOT, 1, 3, -0.0f}, {0}, {0, 1, 0, 1}, 0},
        {"FRC", 0x10, {-1.25f, 2.5f, 3, .125f}, {0}, {0}, {.75f, .5f, 0, .125f}, 0},
        {"FLR", 0x11, {-1.25f, 2.5f, 3, -.125f}, {0}, {0}, {-2, 2, 3, -1}, 0},
        {"RCP", 0x1A, {4, 9, 9, 9}, {0}, {0}, {.25f, .25f, .25f, .25f}, 0},
        {"RCP 0", 0x1A, {0}, {0}, {0}, {INF, INF, INF, INF}, 0},
        {"RSQ", 0x1B, {-4, 9, 9, 9}, {0}, {0}, {.5f, .5f, .5f, .5f}, 1e-6},
        {"EX2", 0x1C, {3, 9, 9, 9}, {0}, {0}, {8, 8, 8, 8}, 1e-5},
        {"LG2", 0x1D, {8, 9, 9, 9}, {0}, {0}, {3, 3, 3, 3}, 1e-5},
        {"LIT", 0x1E, {.5f, .5f, 99, 2}, {0}, {0}, {1, .5f, .25f, 1}, 1e-5},
        {"LIT 0^0", 0x1E, {1, 0, 99, 0}, {0}, {0}, {1, 1, 1, 1}, 0},
        {"LIT back", 0x1E, {-1, 1, 99, 1}, {0}, {0}, {1, 0, 0, 1}, 0},
        {"LRP", 0x1F, {.25f, 1, 0, .5f}, {8, 8, 8, 8}, {4, 4, 4, 4}, {5, 8, 4, 6}, 0},
        {"STR", 0x20, {0}, {0}, {0}, {1, 1, 1, 1}, 0},
        {"SFL", 0x21, {0}, {0}, {0}, {0, 0, 0, 0}, 0},
        {"COS", 0x22, {1, 9, 9, 9}, {0}, {0}, {.540302f, .540302f, .540302f, .540302f}, 1e-3},
        {"SIN", 0x23, {1, 9, 9, 9}, {0}, {0}, {.841471f, .841471f, .841471f, .841471f}, 1e-3},
        {"POW", 0x26, {2, 9, 9, 9}, {3, 9, 9, 9}, {0}, {8, 8, 8, 8}, 1e-4},
        {"BEM", 0x2B, {1, 2, 9, 9}, {10, 100, 9, 9}, {1, 2, 3, 4}, {211, 432, 211, 432}, 0},
        {"DP2A", 0x2E, {1, 2, 9, 9}, {3, 4, 9, 9}, {5, 9, 9, 9}, {16, 16, 16, 16}, 0},
        {"REFL", 0x36, {1, 2, 3, 4}, {0, 1, 0, 0}, {0}, {1, -2, 3, 4}, 0},
        {"DP2", 0x38, {1, 2, 9, 9}, {3, 4, 9, 9}, {0}, {11, 11, 11, 11}, 0},
        {"NRM", 0x39, {3, 0, 4, 9}, {0}, {0}, {.6f, 0, .8f, .8f}, 1e-6},
        {"NRM 0", 0x39, {0, 0, 0, 9}, {0}, {0}, {0, 0, 0, 0}, 0},
        {"DIV", 0x3A, {6, 3, 0, -2}, {2, 9, 9, 9}, {0}, {3, 1.5f, 0, -1}, 0},
        {"DIVSQ", 0x3B, {6, 0, -2, 1}, {4, 9, 9, 9}, {0}, {3, 0, -1, .5f}, 1e-6},
        {"DIVSQ 0", 0x3B, {1, 0, -2, 0}, {0}, {0}, {INF, 0, -INF, 0}, 0},
        {"LIF", 0x3C, {9, 2, 9, 3}, {0}, {0}, {1, 2, 8, 1}, 1e-5},
    };
    for (size_t i = 0; i < SDL_arraysize(k); i++) {
        code c = {0};
        movk(&c, DR(5), k[i].a[0], k[i].a[1], k[i].a[2], k[i].a[3]);
        movk(&c, DR(6), k[i].b[0], k[i].b[1], k[i].b[2], k[i].b[3]);
        movk(&c, DR(7), k[i].c[0], k[i].c[1], k[i].c[2], k[i].c[3]);
        op(&c, k[i].op, DR(0), R(5), R(6), R(7));
        reset();
        g.tol = k[i].tol;
        run_fp(k[i].name, &c);
        want(k[i].name, 0, k[i].want[0], k[i].want[1], k[i].want[2], k[i].want[3]);
    }
    code c = {0};
    movk(&c, DR(5), 3, 0, 4, 9);
    op(&c, 0x39, DR(0), R(5), 0, 0);
    reset();
    g.pol.fp_nrm_z = 0;
    g.tol = 1e-6;
    run_fp("NRM, w 1", &c);
    want("NRM, w 1", 0, .6f, 0, .8f, 1);
}

/* Packed bits are compared as the float they make; each value keeps clear of denormals and NaN. */
static void test_fp_packs(void)
{
    static const struct {
        const char* name;
        uint32_t pack, unpack;
        float a[4];
        uint32_t bits;
        float back[4];
    } k[] = {
        {"PK4/UP4", 0x13, 0x14, {1, -1, 0, .5f}, 0x4000817Fu, {1, -1, 0, 64 / 127.f}},
        {"PK2/UP2", 0x24, 0x25, {1, -2, 9, 9}, 0xC0003C00u, {1, -2, 1, -2}},
        {"PKB/UPB", 0x27, 0x28, {1, 0, .5f, .25f}, 0x408000FFu, {1, 0, 128 / 255.f, 64 / 255.f}},
        {"PK16/UP16", 0x29, 0x2A, {1, .25f, 9, 9}, 0x4000FFFFu, {1, 16384 / 65535.f, 1, 16384 / 65535.f}},
        {"PKG/UPG", 0x2C, 0x2D, {1, 0, .5f, .25f}, 0x89BC00FFu, {1, 0, .502886f, .250158f}},
    };
    for (size_t i = 0; i < SDL_arraysize(k); i++) {
        code c = {0};
        movk(&c, DR(5), k[i].a[0], k[i].a[1], k[i].a[2], k[i].a[3]);
        prec(op(&c, k[i].pack, DR(0), R(5), 0, 0), 1); /* a precision must not round the packed bits */
        op(&c, k[i].unpack, DR(2), R(0), 0, 0);
        const float f = fbits(k[i].bits);
        reset();
        g.key.ncolor = 2;
        run_fp(k[i].name, &c);
        want(k[i].name, 0, f, f, f, f);
        g.tol = 1e-4;
        want(k[i].name, 1, k[i].back[0], k[i].back[1], k[i].back[2], k[i].back[3]);
    }
}

static void test_fp_results(void)
{
    static const float scaled[8] = {.75f, 1.5f, 3, 6, .75f, .375f, .1875f, .09375f};
    for (uint32_t s = 0; s < 8; s++) {
        code c = {0};
        movk(&c, DR(5), .75f, -.75f, 0, 96);
        scale(mov(&c, DR(0), R(5)), s);
        sat(scale(mov(&c, DR(2), R(5)), s));
        reset();
        g.key.ncolor = 2;
        run_fp("scale", &c);
        want("scale", 0, scaled[s], -scaled[s], 0, scaled[s] * 128);
        want("scale then saturate", 1, SDL_min(scaled[s], 1), 0, 0, 1);
    }

    const float up = 1 + 1 / 2048.f, tiny = 1.75f / (1 << 24);
    code c = {0};
    movk(&c, DR(5), up, 65520, -70000, tiny);
    prec(mov(&c, DR(0), R(5)), 1);
    movk(&c, DR(6), NOT, INF, -tiny, 0);
    prec(mov(&c, DR(2), R(6)), 1);
    mov(&c, DH(6), R(5)); /* a half destination rounds with no precision field */
    mov(&c, DR(4), H(6));
    reset();
    g.key.ncolor = 4;
    run_fp("fp16", &c);
    want("fp16", 0, 1, 65504, -INF, 1.f / (1 << 24));
    want("fp16 of NaN and Inf", 1, NOT, INF, -1.f / (1 << 24), 0);
    want("half destination", 3, 1, 65504, -INF, 1.f / (1 << 24));
    g.pol.fp16_trunc = 0;
    run_fp("fp16 clamped", &c);
    want("fp16 clamped", 0, up, 65504, -65504, tiny);
    want("fp16 clamped NaN and Inf", 1, NOT, 65504, -tiny, 0);

    memset(&c, 0, sizeof c);
    movk(&c, DR(5), .3f, 5, -5, NOT);
    prec(mov(&c, DR(0), R(5)), 2);
    prec(mov(&c, DR(2), R(5)), 3);
    sat(mov(&c, DR(3), R(5)));
    reset();
    g.key.ncolor = 3;
    run_fp("fixed point", &c);
    want("fx12", 0, 307 / 1024.f, 2 - 1 / 1024.f, -2, 0);
    want("fx9", 1, 77 / 256.f, 1, -1, 0);
    want("saturate", 2, .3f, 1, 0, 0);
    g.pol.fp_fx_steps = 0;
    run_fp("fixed point, clamped", &c);
    want("fx12, clamped", 0, .3f, 2, -2, 0);
    want("fx9, clamped", 1, .3f, 1, -1, 0);

    memset(&c, 0, sizeof c);
    movk(&c, DR(5), -2, .5f, 3, -.25f);
    mov(&c, DR(0), R(5) | FNEG)[1] |= 1u << 29;          /* -|x| */
    uint32_t* w = mov(&c, DR(2), SWZ(R(5), 3, 2, 1, 0)); /* |sat(x)| */
    w[1] |= 1u << 29, w[2] |= 4u << 19;
    mov(&c, DR(3), R(5))[2] |= 2u << 19; /* fx12 source */
    movk(&c, DR(5), .3f, 0, 0, 0);
    mov(&c, DR(4), R(5))[2] |= 3u << 19; /* fx9 source */
    reset();
    g.key.ncolor = 4;
    run_fp("source modifiers", &c);
    want("neg abs", 0, -2, -.5f, -3, -.25f);
    want("source saturate, then abs", 1, 0, 1, .5f, 0);
    want("source fx12", 2, -2, .5f, 2 - 1 / 1024.f, -.25f);
    want("source fx9", 3, 77 / 256.f, 0, 0, 0);
    g.pol.fp_sat_first = 0;
    run_fp("source modifiers", &c);
    want("source abs, then saturate", 1, .25f, 1, .5f, 1);

    const float odd = 1 + 1 / 1024.f, ulp = 1.f / (1 << 24); /* halves whose product, or half, is not one */
    memset(&c, 0, sizeof c);
    movk(&c, DH(10), odd, 3 * ulp, 0, 0);
    op(&c, 0x02, DH(12), H(10), H(10), 0);
    scale(mov(&c, DH(14), H(10)), 5);
    mov(&c, DR(0), H(12));
    mov(&c, DR(2), H(14));
    reset();
    g.key.ncolor = 2;
    run_fp("halves", &c);
    want("half times half", 0, 1 + 2 / 1024.f, 0, 0, 0);
    want("half of a half", 1, .5f * odd, ulp, 0, 0);
}

/* H(2k) and H(2k + 1) are the halves of R(k). */
static void test_fp_alias(void)
{
    code c = {0};
    const float both = fbits(0xC0003C00u);                 /* halves 1 (low) and -2 (high) */
    movk(&c, DR(2), both, fbits(0x44003800u), both, both); /* H4 = 1, -2, 0.5, 4 and H5 = 1, -2, 1, -2 */
    movk(&c, DR(6), 3.14159274f, 5, 6, 7);
    mask(movk(&c, DH(12), 1, 9, 9, 9), 0x1);  /* the low half of R6.x */
    mask(movk(&c, DH(13), 9, 9, 1, -2), 0xC); /* R6.w */
    mov(&c, DR(0), H(4));
    mov(&c, DR(3), H(5));
    mov(&c, DR(4), R(6));
    reset();
    g.key.ncolor = 4;
    run_fp("aliases", &c);
    want("H4 of R2", 0, 1, -2, .5f, 4);
    want("H5 of R2", 2, 1, -2, 1, -2);
    want("R6 of H12 and H13", 3, fbits(0x40493C00u), 5, 6, both);
    g.pol.fp_alias = 0;
    run_fp("no aliases", &c);
    want("H4 alone", 0, 0, 0, 0, 0);
    want("R6 alone", 3, 3.14159274f, 5, 6, 7);

    /* A write whose predicate fails leaves the other view's bits, even bits that are not two halves. */
    memset(&c, 0, sizeof c);
    movk(&c, DR(1), 0, 1, 0, 0);
    setcc(mov(&c, NODST, R(1)));
    const float nan_half = fbits(0x40497C01u); /* the low half is a NaN that converting it would change */
    movk(&c, DR(6), nan_half, 3.14159274f, 0, 0);
    cond(movk(&c, DH(12), 1, 1, 1, 1), NE, FSW(0, 0, 1, 1)); /* only zw, which is R6.y */
    mov(&c, DR(0), R(6));
    reset();
    g.tol = 0;
    run_fp("predicated half write", &c);
    want("predicated half write", 0, nan_half, fbits(0x3C003C00u), 0, 0);

    memset(&c, 0, sizeof c); /* 16-bit outputs; H0 comes from a write to R0 */
    movk(&c, DR(0), both, both, 0, 0);
    movk(&c, DH(4), .1f, .2f, .3f, .4f);
    movk(&c, DH(6), 3, 3, 3, 3);
    movk(&c, DH(8), 4, 4, 4, 4);
    reset();
    g.key.control = 0;
    g.key.ncolor = 4;
    run_fp("16-bit outputs", &c);
    want("H0", 0, 1, -2, 1, -2);
    want("H4", 1, .0999755859375f, .199951171875f, .2998046875f, .39990234375f);
    want("H6", 2, 3, 3, 3, 3);
    want("H8", 3, 4, 4, 4, 4);
}

static void test_fp_conditions(void)
{
    static const float pass[8][4] = {{0, 0, 0, 0}, {1, 0, 0, 0}, {0, 1, 0, 0}, {1, 1, 0, 0},
                                     {0, 0, 1, 0}, {1, 0, 1, 1}, {0, 1, 1, 0}, {1, 1, 1, 1}};
    for (uint32_t t = 0; t < 8; t++) {
        code c = {0};
        movk(&c, DR(5), -1, 0, 1, NOT);
        setcc(mov(&c, NODST, R(5)));
        cond(op(&c, 0x20, DR(0), 0, 0, 0), t, ID); /* STR */
        cond(op(&c, 0x20, DR(2), 0, 0, 0), t, FSW(3, 2, 1, 0));
        reset();
        g.key.ncolor = 2;
        run_fp("condition", &c);
        want("condition", 0, pass[t][0], pass[t][1], pass[t][2], pass[t][3]);
        want("condition, swizzled", 1, pass[t][3], pass[t][2], pass[t][1], pass[t][0]);
    }
    code c = {0};
    movk(&c, DR(5), -1, .5f, 2, 0);
    sat(setcc(mov(&c, NODST, R(5))));
    cond(op(&c, 0x20, DR(0), 0, 0, 0), EQ, ID);
    reset();
    run_fp("CC of a saturated result", &c);
    want("CC after saturate", 0, 1, 0, 0, 1);
    g.pol.fp_cc_clamped = 0;
    run_fp("CC of a saturated result", &c);
    want("CC before saturate", 0, 0, 0, 0, 1);

    memset(&c, 0, sizeof c); /* CC1 is set one way and CC0 the other */
    movk(&c, DR(5), 1, 0, 1, 0);
    movk(&c, DR(6), 0, 0, 1, 1);
    setcc(mov(&c, NODST, R(5)))[1] |= 1u << 30;
    setcc(mov(&c, NODST, R(6)));
    cond(op(&c, 0x20, DR(0), 0, 0, 0), NE, ID);
    cond(op(&c, 0x20, DR(2), 0, 0, 0), NE, ID)[1] |= 1u << 31;
    reset();
    g.key.ncolor = 2;
    run_fp("CC0 and CC1", &c);
    want("CC0", 0, 0, 0, 1, 1);
    want("CC1", 1, 1, 0, 1, 0);

    for (int kill = 0; kill < 2; kill++) {
        memset(&c, 0, sizeof c);
        movk(&c, DR(0), kill ? -1.f : 1.f, 5, 5, 5);
        setcc(mov(&c, NODST, R(0)));
        cond(op(&c, 0x12, NODST, 0, 0, 0), LT, ID);
        reset();
        run_fp("KIL", &c);
        want("KIL", 0, kill ? -99.f : 1, kill ? -99.f : 5, kill ? -99.f : 5, kill ? -99.f : 5);
    }
    memset(&c, 0, sizeof c); /* the second does not kill, and must not undo the first */
    movk(&c, DR(0), -1, 1, 5, 5);
    setcc(mov(&c, NODST, R(0)));
    cond(op(&c, 0x12, NODST, 0, 0, 0), LT, FSW(0, 0, 0, 0));
    cond(op(&c, 0x12, NODST, 0, 0, 0), LT, FSW(1, 1, 1, 1));
    run_fp("two KILs", &c);
    want("two KILs", 0, -99, -99, -99, -99);
}

static void test_fp_flow(void)
{
    for (int taken = 0; taken < 2; taken++) {
        code c = {0};
        movk(&c, DR(5), taken ? 1.f : 0.f, 0, 0, 0);
        setcc(mov(&c, NODST, R(5)));
        uint32_t* w = flow(&c, 0x42, NE);
        movk(&c, DR(0), 1, 2, 3, 4);
        w[2] |= c.n * 4; /* ELSE */
        movk(&c, DR(0), 5, 6, 7, 8);
        w[3] = c.n * 4;         /* ENDIF */
        w = flow(&c, 0x42, NE); /* RET inside an IF */
        flow(&c, 0x45, TR);
        w[2] |= c.n * 4, w[3] = c.n * 4;
        op(&c, 0x03, DR(0), R(0), R(0), 0);
        reset();
        run_fp("IF, ELSE and RET", &c);
        want("IF, ELSE and RET", 0, taken ? 1.f : 10, taken ? 2.f : 12, taken ? 3.f : 14, taken ? 4.f : 16);
    }

    /* A LOOP sums f[TEX0 + 1 + aL] inside a REP that leaves at once: aL still belongs to the LOOP. */
    code c = {0};
    uint32_t* w = loop(&c, 0x43, 3, 1, 2);
    uint32_t* r = loop(&c, 0x44, 200, 0, 0);
    uint32_t* a = input(op(&c, 0x03, DR(0), R(0), IN, 0), TEX0);
    a[3] |= 1u << 19 | 1u << 30; /* displacement 1, indexed */
    setcc(mov(&c, NODST, R(0)));
    flow(&c, 0x40, NE); /* BRK */
    r[3] = w[3] = c.n * 4;
    mov(&c, DR(0), R(0));
    reset();
    g.tol = 1e-3;
    for (int t = 0; t < 10; t++) /* TEXt.x = 2^(t + 1); TEX0-TEX8 come from o[7-15], TEX9 from o[6] */
        g.in[t == 9 ? 6 : 7 + t][0] = (float)(2 << t);
    run_fp("LOOP", &c);
    want("LOOP, aL = 1, 3, 5", 0, 8 + 32 + 128, 0, 0, 3);
    g.pol.fp_loop_init = 0;
    run_fp("LOOP", &c);
    want("LOOP, aL = 0, 1, 2", 0, 4 + 8 + 16, 0, 0, 3);

    g.pol.fp_loop_init = 1;
    w[2] = (w[2] & ~(0x1FFFFu << 10)) | 5u << 10 | 0xFFu << 19;
    run_fp("LOOP", &c);
    want("LOOP, aL = 5, 4, 3", 0, 128 + 64 + 32, 0, 0, 3);

    memset(&c, 0, sizeof c);
    input(mov(&c, DR(0), IN), TEX0)[3] |= 9u << 19 | 1u << 30;
    input(mov(&c, DR(2), IN), TEX0)[3] |= 10u << 19 | 1u << 30;
    input(mov(&c, DR(3), IN), TEX0)[3] |= 9u << 19 | 3u << 30; /* and divided by w */
    g.key.ncolor = 3;
    g.w = 4;
    run_fp("indexed input", &c);
    want("TEX9", 0, 1024, 0, 0, 1);
    want("past TEX9", 1, 0, 0, 0, 1);
    want("TEX9 / w", 2, 256, 0, 0, .25f);

    memset(&c, 0, sizeof c); /* 255^3 passes: the innermost has run 127 * 255 + 254 times after 65536 instructions */
    movk(&c, DR(5), 1, 0, 0, 0);
    uint32_t* nest[3];
    for (int i = 0; i < 3; i++)
        nest[i] = loop(&c, 0x44, 255, 0, 0);
    op(&c, 0x03, DR(0), R(0), R(5), 0);
    for (int i = 0; i < 3; i++)
        nest[i][3] = c.n * 4;
    mov(&c, DR(0), R(0));
    reset();
    run_fp("too many steps", &c);
    want("too many steps", 0, 32639, 0, 0, 0);

    memset(&c, 0, sizeof c); /* an IF not taken costs nothing: 255 passes around 1000 instructions are not too many */
    movk(&c, DR(5), 1, 0, 0, 0);
    setcc(mov(&c, NODST, SWZ(R(5), 1, 1, 1, 1)));
    r = loop(&c, 0x44, 255, 0, 0);
    op(&c, 0x03, DR(0), R(0), R(5), 0);
    w = flow(&c, 0x42, NE);
    for (int i = 0; i < 1000; i++)
        mov(&c, DR(0), R(5));
    w[2] |= c.n * 4, w[3] = c.n * 4;
    r[3] = c.n * 4;
    mov(&c, DR(0), R(0));
    run_fp("IF in a loop", &c);
    want("IF in a loop", 0, 255, 0, 0, 0);
}

static void test_fp_inputs(void)
{
    code c = {0};
    input(mov(&c, DR(0), IN), WPOS);
    input(mov(&c, DR(2), IN), COL0);
    input(mov(&c, DR(3), IN), TEX0 + 2);
    input(mov(&c, DR(4), IN), TEX0 + 2)[3] |= 1u << 31;
    reset();
    g.key.ncolor = 4;
    g.w = 4;
    g.tol = 1e-5;
    g.fs.wpos[0] = 2, g.fs.wpos[1] = -1, g.fs.wpos[2] = 10, g.fs.wpos[3] = 4;
    memcpy(g.in[1], (float[4]){-1, .5f, 2, 1}, 16);
    memcpy(g.in[9], (float[4]){1, 2, 3, 8}, 16);
    run_fp("inputs", &c);
    want("WPOS", 0, 13, 2.5f, .5f, .25f); /* pixel centre (1.5, 1.5) */
    want("COL0", 1, 0, .5f, 1, 1);
    want("TEX2", 2, 1, 2, 3, 8);
    want("TEX2 / w", 3, .25f, .5f, .75f, 2);
    g.key.texcoord_2d = 1 << 2;
    run_fp("inputs", &c);
    want("TEX2, 2D", 2, 1, 2, 0, 4);
    g.vs.pos_scale[2] = .5f;
    g.vs.pos_offset[2] = .5f;
    run_fp("inputs", &c);
    want("WPOS after the clip transform", 0, 13, 2.5f, .75f, .25f);

    memset(&c, 0, sizeof c);
    input(mov(&c, DR(0), IN), COL0);
    input(mov(&c, DR(2), IN), COL1);
    input(mov(&c, DR(3), IN), FACING);
    for (int side = 0; side < 4; side++) {
        reset();
        g.tol = 1e-6;
        g.key.ncolor = 3;
        g.flip = side & 1;
        g.key.two_side = (uint8_t)(side >> 1);
        for (int i = 1; i < 5; i++)
            g.in[i][0] = (float)i / 8;
        run_fp("two-sided", &c);
        const float face = side & 1 ? -1.f : 1.f;
        want("COL0 by side", 0, side == 3 ? .375f : .125f, 0, 0, 1);
        want("COL1 by side", 1, side == 3 ? .5f : .25f, 0, 0, 1);
        want("FACING", 2, face, face, face, face);
    }

    memset(&c, 0, sizeof c); /* a precision on the source: fx12, fx12 and saturate */
    input(mov(&c, DR(0), IN), COL0)[2] |= 2u << 19;
    input(mov(&c, DR(2), IN), TEX0)[2] |= 2u << 19;
    input(mov(&c, DR(3), IN), FACING)[2] |= 4u << 19;
    reset();
    g.tol = 1e-6;
    g.key.ncolor = 3;
    g.flip = 1;
    g.in[1][0] = g.in[7][0] = .3f;
    run_fp("precision of inputs", &c);
    want("COL0 ignores it", 0, .3f, 0, 0, 1);
    want("TEX0 does not", 1, 307 / 1024.f, 0, 0, 1);
    want("FACING ignores it", 2, -1, -1, -1, -1);

    memset(&c, 0, sizeof c);
    input(op(&c, 0x15, DR(0), IN, 0, 0), WPOS);
    input(op(&c, 0x16, DR(2), IN, 0, 0), WPOS);
    reset();
    g.key.ncolor = 2;
    run_fp("derivatives", &c);
    want("DDX of WPOS", 0, 1, 0, 0, 0);
    want("DDY of WPOS", 1, 0, 1, 0, 0);
}

static void test_fp_fog(void)
{
    static const struct { uint16_t mode; float c, p0, p1, want; } k[] = {
        {BRR_FOG_LINEAR, .5f, 1.75f, -1, .25f},      {BRR_FOG_LINEAR, -.5f, 1.75f, -1, 1},
        {BRR_FOG_LINEAR_ABS, -.5f, 1.75f, -1, .25f}, {BRR_FOG_LINEAR, 2, 1.75f, -1, 0},
        {BRR_FOG_EXP, .5f, 1.5f, -.1f, .574532f},    {BRR_FOG_EXP_ABS, -.5f, 1.5f, -.1f, .574532f},
        {BRR_FOG_EXP2, .5f, 1.5f, -.1f, .946072f},   {BRR_FOG_EXP2_ABS, -.5f, 1.5f, -.1f, .946072f},
        {0, .5f, 1.75f, -1, .25f},
    };
    for (size_t i = 0; i < SDL_arraysize(k); i++) {
        code c = {0};
        input(mov(&c, DR(0), IN), FOGC);
        reset();
        g.tol = 1e-5;
        g.key.fog_mode = k[i].mode;
        g.in[5][0] = k[i].c;
        g.fs.fog[0] = k[i].p0;
        g.fs.fog[1] = k[i].p1;
        run_fp("FOGC", &c);
        want("FOGC", 0, k[i].c, k[i].want, 0, 0);
    }
}

/* Texel (x, y) of the 2D texture is (x + 0.5, y + 0.625, 0.75, 0.875) and 10 more in level 1; slice z of the 3D one is
 * (x, y, z, 1); face f of the cube is (f, 0, 0, 1); the depth textures hold 0.5 and compare reference LESS stored. */
static void test_textures(void)
{
    static const struct {
        const char* name;
        uint32_t op, dim;
        int shadow;
        float at[4], s1[4], s2[4], want[4];
    } k[] = {
        {"TEX", 0x17, BRR_DIM_2D, 0, {.6f, .3f, 9, 9}, {0}, {0}, {2.5f, 1.625f, .75f, .875f}},
        {"TXP", 0x18, BRR_DIM_2D, 0, {2.4f, 1.2f, 9, 4}, {0}, {0}, {2.5f, 1.625f, .75f, .875f}},
        {"TXL", 0x2F, BRR_DIM_2D, 0, {.6f, .3f, 9, 9}, {1, 0, 0, 0}, {0}, {11.5f, 10.625f, 10.75f, 10.875f}},
        {"TXB", 0x31, BRR_DIM_2D, 0, {.6f, .3f, 9, 9}, {0}, {0}, {2.5f, 1.625f, .75f, .875f}},
        {"TXD", 0x19, BRR_DIM_2D, 0, {.6f, .3f, 9, 9}, {.5f, 0, 9, 9}, {0, .5f, 9, 9},
         {11.5f, 10.625f, 10.75f, 10.875f}},
        {"TEXBEM", 0x33, BRR_DIM_2D, 0, {.1f, .3f, 9, 9}, {.5f, 0, 9, 9}, {1, 0, 0, 1}, {2.5f, 1.625f, .75f, .875f}},
        {"TXPBEM", 0x34, BRR_DIM_2D, 0, {0}, {1, 0, 9, 9}, {.3f, 0, .5f, 0}, {2.5f, 3.625f, .75f, .875f}},
        {"TEX 1D", 0x17, BRR_DIM_1D, 0, {.6f, 9, 9, 9}, {0}, {0}, {2.5f, 2.625f, .75f, .875f}},
        {"TXD 1D", 0x19, BRR_DIM_1D, 0, {.6f, 9, 9, 9}, {.5f, 9, 9, 9}, {0, 9, 9, 9},
         {11.5f, 11.625f, 10.75f, 10.875f}},
        {"TXD 1D, level 0", 0x19, BRR_DIM_1D, 0, {.6f, 9, 9, 9}, {0, 9, 9, 9}, {0, 9, 9, 9},
         {2.5f, 2.625f, .75f, .875f}},
        {"TEX 3D", 0x17, BRR_DIM_3D, 0, {.75f, .25f, .75f, 9}, {0}, {0}, {1, 0, 1, 1}},
        {"TEX cube", 0x17, BRR_DIM_CUBE, 0, {.1f, -2, .3f, 9}, {0}, {0}, {3, 0, 0, 1}},
        {"TEX shadow, nearer", 0x17, BRR_DIM_2D, 1, {.6f, .3f, .25f, 9}, {0}, {0}, {1, 1, 1, 1}},
        {"TEX shadow, farther", 0x17, BRR_DIM_2D, 1, {.6f, .3f, .75f, 9}, {0}, {0}, {0, 0, 0, 0}},
        {"TXP shadow", 0x18, BRR_DIM_2D, 1, {1.2f, .6f, .8f, 2}, {0}, {0}, {1, 1, 1, 1}},
        {"TXL shadow", 0x2F, BRR_DIM_2D, 1, {.6f, .3f, .25f, 9}, {0}, {0}, {1, 1, 1, 1}},
        {"TEX cube shadow, nearer", 0x17, BRR_DIM_CUBE, 1, {.1f, -2, .9f, .25f}, {0}, {0}, {1, 1, 1, 1}},
        {"TEX cube shadow, farther", 0x17, BRR_DIM_CUBE, 1, {.1f, -2, .3f, .75f}, {0}, {0}, {0, 0, 0, 0}},
        {"TEX 3D, shadow ignored", 0x17, BRR_DIM_3D, 1, {.75f, .25f, .75f, 9}, {0}, {0}, {1, 0, 1, 1}},
    };
    for (size_t i = 0; i < SDL_arraysize(k); i++) {
        code c = {0};
        movk(&c, DR(5), k[i].at[0], k[i].at[1], k[i].at[2], k[i].at[3]);
        movk(&c, DR(6), k[i].s1[0], k[i].s1[1], k[i].s1[2], k[i].s1[3]);
        movk(&c, DR(7), k[i].s2[0], k[i].s2[1], k[i].s2[2], k[i].s2[3]);
        op(&c, k[i].op, DR(0), R(5), R(6), R(7))[0] |= 9u << 17; /* unit 9 */
        reset();
        g.key.tex_dim[9] = (uint8_t)k[i].dim;
        g.key.shadow = (uint16_t)(k[i].shadow << 9);
        run_fp(k[i].name, &c);
        want(k[i].name, 0, k[i].want[0], k[i].want[1], k[i].want[2], k[i].want[3]);
    }
    code c = {0}; /* two units, the higher one first; the second result is 2x - 1 */
    movk(&c, DR(5), .75f, .25f, .75f, 0);
    op(&c, 0x17, DR(0), R(5), 0, 0)[0] |= 7u << 17;
    op(&c, 0x17, DR(2), R(5), 0, 0)[0] |= 3u << 17 | 1u << 21;
    reset();
    g.key.ncolor = 2;
    g.key.tex_dim[7] = BRR_DIM_3D;
    run_fp("two units", &c);
    want("unit 7", 0, 1, 0, 1, 1);
    want("unit 3, expanded", 1, 6, 2.25f, .5f, .75f);

    memset(&c, 0, sizeof c); /* one texel a pixel is level 0; a bias of 1 makes it level 1 */
    movk(&c, DR(5), .25f, .25f, 1, 0);
    input(op(&c, 0x02, DR(6), IN, R(5), 0), WPOS);
    op(&c, 0x31, DR(0), R(6), SWZ(R(5), 3, 3, 3, 3), 0);
    op(&c, 0x31, DR(2), R(6), SWZ(R(5), 2, 2, 2, 2), 0);
    reset();
    g.key.ncolor = 2;
    run_fp("TXB", &c);
    want("bias 0", 0, 1.5f, 1.625f, .75f, .875f);
    want("bias 1", 1, 10.5f, 10.625f, 10.75f, 10.875f);
}

static void test_fp_outputs(void)
{
    for (int passes = 0; passes < 2; passes++) {
        code c = {0};
        movk(&c, DR(0), 1, 2, 3, 4);
        movk(&c, DR(1), 9, 9, passes ? .25f : .75f, 9);
        reset();
        g.key.control = 0x4E;
        g.depth = 1;
        run_fp("depth output", &c);
        want("depth output", 0, passes ? 1.f : -99, passes ? 2.f : -99, passes ? 3.f : -99, passes ? 4.f : -99);
    }
    code c = {0};
    movk(&c, DR(0), 1, 2, 3, 4);
    reset();
    g.key.control = 0x4E;
    run_fp("depth from an R1 the program never names", &c);
    want("depth from an R1 the program never names", 0, 1, 2, 3, 4);

    memset(&c, 0, sizeof c);
    movk(&c, DR(0), 1, 1, 1, 1);
    movk(&c, DR(2), 2, 2, 2, 2);
    movk(&c, DR(3), 3, 3, 3, 3);
    mask(movk(&c, DR(4), 4, 4, 4, 4), 0x5);
    reset();
    g.key.ncolor = 4;
    run_fp("four targets", &c);
    want("R0", 0, 1, 1, 1, 1);
    want("R2", 1, 2, 2, 2, 2);
    want("R3", 2, 3, 3, 3, 3);
    want("R4.xz", 3, 4, 0, 4, 0);

    memset(&c, 0, sizeof c); /* the most inline constants: 0 + 1 + .. + 767, and the last alone */
    for (uint32_t i = 0; i < BRR_HLSL_FS_CONSTS; i++) {
        const float v[4] = {(float)i, i == BRR_HLSL_FS_CONSTS - 1 ? 7.f : 0, 0, 0};
        op(&c, 0x03, DR(0), R(0), K, 0);
        memcpy(c.w[c.n++], v, 16);
    }
    reset();
    run_fp("768 constants", &c);
    want("768 constants", 0, 294528, 7, 0, 0);
}

/* ---- vertex programs ---- */

static void position(store* s)
{
    vec(s, 1, O, V, V, V, 0);
}
static void constant(int i, float x, float y, float z, float w)
{
    g.c[i][0] = x, g.c[i][1] = y, g.c[i][2] = z, g.c[i][3] = w;
}

/* The seven instruction words of RPCS3 issue #19778, "Real RSX" log, with its starting values and the bytes the console
 * drew: o[1] and the temp begin at 0.25, r3 = 0.375, r4 = (2, 1, 0.5, 0.25), the texel is (0.5, 0.625, 0.75, 0.875). */
static void test_vp_hardware(void)
{
    static const struct {
        const char* name;
        uint32_t w[4], temp;
        uint8_t out[4], r[4];
    } k[7] = {
        {"CONTROL SCA", {0x00009c6c, 0x0000000d, 0x8186c0c3, 0x607fe084}, 1,
         {0x40, 0x40, 0x40, 0x40}, {0x40, 0x40, 0x40, 0x40}},
        {"CONTROL VEC", {0x40009c6c, 0x0000000d, 0x8186c0c3, 0x607fe084}, 1,
         {0x40, 0x40, 0x40, 0x40}, {0x40, 0x40, 0x40, 0x40}},
        {"SCA MOV #0", {0x001f9c6c, 0x0800000d, 0x8486c340, 0x02200004}, 0,
         {0x40, 0x40, 0x40, 0x40}, {0x40, 0x40, 0x40, 0x40}},
        {"SCA RCP #4470", {0x001f9c6c, 0x1000000d, 0x8486c343, 0x623e0004}, 0,
         {0x80, 0x80, 0x80, 0x80}, {0x80, 0x80, 0x80, 0x80}},
        {"VEC TXL #4127", {0x40001c6c, 0x0640000d, 0x8486c043, 0x6221ff84}, 0,
         {0x40, 0x40, 0x40, 0x40}, {0x80, 0x9f, 0xbf, 0xdf}},
        {"SCA EXP #4466", {0x001f9c6c, 0x2800000d, 0x8486c340, 0x01be0004}, 0,
         {0xff, 0x60, 0xff, 0xff}, {0xff, 0x60, 0xff, 0xff}},
        {"SCA LOG #4467", {0x001f9c6c, 0x3000000d, 0x8486c340, 0x01be0004}, 0,
         {0x00, 0xff, 0x00, 0xff}, {0x00, 0xff, 0x00, 0xff}},
    };
    for (int i = 0; i < 7; i++) {
        store s = {0};
        reset();
        constant(0, .25f, .25f, .25f, .25f);
        constant(3, .375f, .375f, .375f, .375f);
        constant(4, 2, 1, .5f, .25f);
        position(&s);
        vec(&s, 1, k[i].temp, C, V, V, 0);
        vec(&s, 1, O + 1, C, V, V, 0);
        vec(&s, 1, 3, C, V, V, 3);
        vec(&s, 1, 4, C, V, V, 4);
        memcpy(s.w[s.n++], k[i].w, 16);
        vec(&s, 1, O + 2, T(k[i].temp), V, V, 0);
        run_vp(k[i].name, &s);
        int ok = 1;
        for (int l = 0; l < 4; l++) /* COL0 and COL1 are read saturated, as the console's target clamps */
            ok &= (int)(g_out[2][l] * 255 + .5f) == k[i].out[l] && (int)(g_out[3][l] * 255 + .5f) == k[i].r[l];
        CHECK(ok, "%s: out (%g, %g, %g, %g), temp (%g, %g, %g, %g)", k[i].name, g_out[2][0], g_out[2][1], g_out[2][2],
              g_out[2][3], g_out[3][0], g_out[3][1], g_out[3][2], g_out[3][3]);
    }
}

static void test_vp_ops(void)
{
    static const struct {
        const char* name;
        int sca;
        uint32_t op;
        float a[4], b[4], c[4], want[4];
        double tol;
    } k[] = {
        {"MUL", 0, 2, {1, 2, 3, 0}, {5, 6, -7, 8}, {0}, {5, 12, -21, 0}, 0},
        {"ADD", 0, 3, {1, 2, 3, 4}, {99, 99, 99, 99}, {5, 6, 7, -4}, {6, 8, 10, 0}, 0},
        {"MAD", 0, 4, {1, 2, 3, 4}, {5, 6, 7, 8}, {9, 10, 11, -32}, {14, 22, 32, 0}, 0},
        {"DP3", 0, 5, {1, 2, 3, 99}, {4, 5, 6, 99}, {0}, {32, 32, 32, 32}, 0},
        {"DPH", 0, 6, {1, 2, 3, 99}, {4, 5, 6, 7}, {0}, {39, 39, 39, 39}, 0},
        {"DP4", 0, 7, {1, 2, 3, 4}, {4, 5, 6, 7}, {0}, {60, 60, 60, 60}, 0},
        {"DST", 0, 8, {99, 2, 3, 99}, {99, 4, 99, 5}, {0}, {1, 8, 3, 5}, 0},
        {"MIN", 0, 9, {1, -2, 3, 4}, {2, -3, 3, 5}, {0}, {1, -3, 3, 4}, 0},
        {"MAX", 0, 10, {1, -2, 3, 4}, {2, -3, 3, 5}, {0}, {2, -2, 3, 5}, 0},
        {"SLT", 0, 11, {1, 2, 3, NOT}, {2, 2, 2, 1}, {0}, {1, 0, 0, 0}, 0},
        {"SGE", 0, 12, {1, 2, 3, NOT}, {2, 2, 2, 1}, {0}, {0, 1, 1, 0}, 0},
        {"FRC", 0, 14, {-1.25f, 2.5f, 3, .125f}, {0}, {0}, {.75f, .5f, 0, .125f}, 0},
        {"FLR", 0, 15, {-1.25f, 2.5f, 3, -.125f}, {0}, {0}, {-2, 2, 3, -1}, 0},
        {"SEQ", 0, 16, {NOT, 1, 2, 0}, {NOT, 1, 3, -0.0f}, {0}, {0, 1, 0, 1}, 0},
        {"SFL", 0, 17, {0}, {0}, {0}, {0, 0, 0, 0}, 0},
        {"SGT", 0, 18, {1, 2, 3, NOT}, {2, 2, 2, 1}, {0}, {0, 0, 1, 0}, 0},
        {"SLE", 0, 19, {1, 2, 3, NOT}, {2, 2, 2, 1}, {0}, {1, 1, 0, 0}, 0},
        {"SNE", 0, 20, {NOT, 1, 2, 0}, {NOT, 1, 3, -0.0f}, {0}, {1, 0, 1, 0}, 0},
        {"STR", 0, 21, {0}, {0}, {0}, {1, 1, 1, 1}, 0},
        {"SSG", 0, 22, {-2, 0, 3, INF}, {0}, {0}, {-1, 0, 1, 1}, 0},
        {"scalar MOV", 1, 1, {0}, {0}, {5, 5, 5, 5}, {5, 5, 5, 5}, 0},
        {"RCP", 1, 2, {0}, {0}, {4, 9, 9, 9}, {.25f, .25f, .25f, .25f}, 0},
        {"RCC of a small number", 1, 3, {0}, {0}, {-1e-30f, 9, 9, 9}, {-0x1p64f, -0x1p64f, -0x1p64f, -0x1p64f}, 0},
        {"RCC of a large number", 1, 3, {0}, {0}, {1e30f, 9, 9, 9}, {0x1p-64f, 0x1p-64f, 0x1p-64f, 0x1p-64f}, 0},
        {"RCC", 1, 3, {0}, {0}, {-4, 9, 9, 9}, {-.25f, -.25f, -.25f, -.25f}, 0},
        {"RSQ", 1, 4, {0}, {0}, {-4, 9, 9, 9}, {.5f, .5f, .5f, .5f}, 1e-6},
        {"EXP", 1, 5, {0}, {0}, {-1.5f, 9, 9, 9}, {.25f, .5f, .353553f, 1}, 1e-5},
        {"LOG", 1, 6, {0}, {0}, {-12, 9, 9, 9}, {3, 1.5f, 3.584963f, 1}, 1e-5},
        {"LIT", 1, 7, {0}, {0}, {1, .5f, 99, 2}, {1, 1, .25f, 1}, 1e-5},
        {"LIT 0^0", 1, 7, {0}, {0}, {1, 0, 99, 0}, {1, 1, 1, 1}, 0},
        {"LIT, clamped power", 1, 7, {0}, {0}, {1, .99f, 99, 1000}, {1, 1, .27626f, 1}, 1e-4},
        {"LG2", 1, 13, {0}, {0}, {8, 9, 9, 9}, {3, 3, 3, 3}, 1e-5},
        {"EX2", 1, 14, {0}, {0}, {3, 9, 9, 9}, {8, 8, 8, 8}, 1e-5},
        {"SIN", 1, 15, {0}, {0}, {1, 9, 9, 9}, {.841471f, .841471f, .841471f, .841471f}, 1e-3},
        {"COS", 1, 16, {0}, {0}, {1, 9, 9, 9}, {.540302f, .540302f, .540302f, .540302f}, 1e-3},
    };
    for (size_t i = 0; i < SDL_arraysize(k); i++) {
        store s = {0};
        reset();
        memcpy(g.c[1], k[i].a, 16);
        memcpy(g.c[2], k[i].b, 16);
        memcpy(g.c[3], k[i].c, 16);
        position(&s);
        for (uint32_t j = 1; j < 4; j++)
            vec(&s, 1, j, C, V, V, j);
        if (k[i].sca)
            slot(&s, V_SOP, k[i].op, V_SMASK, 0xF, V_STMP, 5, V_S2, T(3), 0);
        else
            vec(&s, k[i].op, 5, T(1), T(2), T(3), 0);
        vec(&s, 1, O_TEX0, T(5), V, V, 0);
        run_vp(k[i].name, &s);
        double most = 0; /* the results are interpolated on the way out */
        for (int l = 0; l < 4; l++)
            most = SDL_max(most, fabs(k[i].want[l]));
        g.tol = SDL_max(k[i].tol, 1e-6 * most);
        want(k[i].name, 0, k[i].want[0], k[i].want[1], k[i].want[2], k[i].want[3]);
    }

    store s = {0}; /* 0 * Inf, seen through r2 >= 0: a driver may fold r2 == r2 */
    reset();
    constant(1, 0, 1, 0, 2);
    constant(2, INF, 3, NOT, 4);
    position(&s);
    vec(&s, 1, 1, C, V, V, 1);
    vec(&s, 2, 2, T(1), C, V, 2);
    vec(&s, 12, O_TEX0, T(2), C, V, 0);
    run_vp("0 * Inf", &s);
    g.tol = 1e-6;
    want("0 * Inf is a number", 0, 1, 1, 1, 1);
    g.pol.vp_mul_zero = 0;
    run_vp("0 * Inf", &s);
    want("0 * Inf is NaN", 0, 0, 1, 0, 1);

    memset(&s, 0, sizeof s); /* saturate, a partial mask, and an output nothing writes */
    reset();
    g.tol = 1e-6;
    constant(1, -1, .5f, 2, 9);
    position(&s);
    slot(&s, V_VOP, 1, V_VMASK, 0xE, V_DST, 7, V_VRES, 1, V_SAT, 1, V_S0, C, V_CIDX, 1, 0);
    run_vp("saturate", &s);
    want("saturate .xyz", 0, 0, .5f, 1, 1);
    want("an output not written", 1, 0, 0, 0, 1);
}

static void test_vp_address(void)
{
    for (int trunc_ = 0; trunc_ < 2; trunc_++) {
        store s = {0};
        reset();
        g.pol.vp_arl_trunc = (uint8_t)trunc_;
        for (int i = 0; i < 512; i++)
            constant(i, (float)i, 0, 0, 1);
        constant(1, 0, -1.5f, 600, 300);
        position(&s);
        slot(&s, V_VOP, 13, V_VMASK, 0xF, V_VTMP, 1, V_S0, C, V_CIDX, 1, 0);
        slot(&s, V_VOP, 1, V_VMASK, 0xF, V_VRES, 1, V_DST, 7, V_S0, C, V_CIDX, 20, V_CIN, 1, V_ASEL, 1, V_ASWZ, 1, 0);
        slot(&s, V_VOP, 1, V_VMASK, 0xF, V_VRES, 1, V_DST, 8, V_S0, C, V_CIDX, 20, V_CIN, 1, V_ASEL, 1, V_ASWZ, 2, 0);
        run_vp("ARL", &s);
        g.tol = 1e-3;
        want("c[20 + A1.y]", 0, trunc_ ? 19.f : 18.f, 0, 0, 1);
        want("c[20 + 511] wraps", 1, 19, 0, 0, 1);
        s.n = 2;
        slot(&s, V_VOP, 1, V_VMASK, 0xF, V_VRES, 1, V_DST, 7, V_S0, C, V_CIDX, 20, V_CIN, 1, V_ASEL, 1, V_ASWZ, 3, 0);
        vec(&s, 1, O_TEX0 + 1, C, V, V, 467);
        run_vp("high constants", &s);
        g.tol = 1e-3;
        want("c[20 + 300]", 0, 320, 0, 0, 1);
        want("c[467]", 1, 467, 0, 0, 1);
        constant(1, -600, 0, 0, 0);
        s.n = 2;
        slot(&s, V_VOP, 1, V_VMASK, 0xF, V_VRES, 1, V_DST, 7, V_S0, C, V_CIDX, 40, V_CIN, 1, V_ASEL, 1, V_ASWZ, 0, 0);
        run_vp("A clamped to -512", &s);
        want("c[40 - 512] wraps", 0, 40, 0, 0, 1);
    }
    store s = {0};
    reset();
    constant(1, 2, 0, 0, 0);
    g.in[9][0] = 9;
    position(&s);
    slot(&s, V_VOP, 13, V_VMASK, 0xF, V_VTMP, 0, V_S0, C, V_CIDX, 1, 0);
    slot(&s, V_VOP, 1, V_VMASK, 0xF, V_VRES, 1, V_DST, 7, V_INPUT, 7, V_IIN, 1, 0);
    run_vp("v[7 + A0.x]", &s);
    g.tol = 1e-5;
    want("v[7 + A0.x]", 0, 9, 0, 0, 1);
}

static void test_vp_flow(void)
{
    store s = {0}; /* add 1 to r1 until it is no longer below 5 */
    reset();
    g.tol = 1e-5;
    constant(1, 1, 1, 1, 1);
    constant(2, -5, -5, -5, -5);
    position(&s);
    vec(&s, 3, 1, T(1), V, C, 1);
    slot(&s, V_VOP, 3, V_VMASK, 0xF, SETCC, V_S0, T(1), V_S2, C, V_CIDX, 2, 0);
    slot(&s, V_SOP, 9, V_TEST, 1, V_COND, LT, V_CCSWZ, 0, V_S2, 0, V_TARGET, 1, 0);
    vec(&s, 1, O_TEX0, T(1), V, V, 0);
    run_vp("BRI loop", &s);
    want("BRI loop", 0, 5, 5, 5, 5);
    s.n--; /* 255 passes, then 480 more instructions, which a pass must not pay for */
    constant(2, -255, -255, -255, -255);
    for (int i = 0; i < 480; i++)
        vec(&s, 3, 2, T(2), V, C, 1);
    vec(&s, 1, O_TEX0, T(1), V, V, 0);
    vec(&s, 1, O_TEX0 + 1, T(2), V, V, 0);
    run_vp("a long tail", &s);
    g.tol = 1e-3;
    want("the loop", 0, 255, 255, 255, 255);
    want("the tail", 1, 480, 480, 480, 480);
    g.tol = 1e-5;
    constant(2, -5, -5, -5, -5);

    memset(&s, 0, sizeof s); /* two calls of a subroutine after END */
    position(&s);
    slot(&s, V_SOP, 11, V_S2, 0, V_TARGET, 4, 0);
    slot(&s, V_SOP, 11, V_S2, 0, V_TARGET, 4, 0);
    vec(&s, 1, O_TEX0, T(1), V, V, 0);
    vend(&s);
    vec(&s, 3, 1, T(1), V, C, 1);
    slot(&s, V_SOP, 12, V_S2, 0, 0);
    slot(&s, 0);
    run_vp("CAL and RET", &s);
    want("CAL and RET", 0, 2, 2, 2, 2);

    memset(&s, 0, sizeof s); /* a subroutine that calls another: each returns to its own caller */
    position(&s);
    slot(&s, V_SOP, 11, V_S2, 0, V_TARGET, 3, 0);
    vec(&s, 1, O_TEX0, T(1), V, V, 0);
    vend(&s);
    slot(&s, V_SOP, 11, V_S2, 0, V_TARGET, 6, 0);
    vec(&s, 3, 1, T(1), V, C, 2);
    slot(&s, V_SOP, 12, V_S2, 0, 0);
    vec(&s, 3, 1, T(1), V, C, 1);
    slot(&s, V_SOP, 12, V_S2, 0, 0);
    slot(&s, 0);
    run_vp("a call in a call", &s);
    want("a call in a call", 0, -4, -4, -4, -4);

    memset(&s, 0, sizeof s); /* a subroutine that calls itself: eight calls fit, the ninth ends the program */
    position(&s);
    vec(&s, 3, 1, T(1), V, C, 1);
    vec(&s, 1, O_TEX0, T(1), V, V, 0);
    slot(&s, V_SOP, 11, V_S2, 0, V_TARGET, 1, 0);
    vec(&s, 1, O_TEX0, C, V, V, 2);
    run_vp("call depth", &s);
    want("call depth", 0, 9, 9, 9, 9);

    for (uint32_t n = 0; n < 8; n++) { /* BRB on TRANSFORM_BRANCH_BITS bit 5, then 21, if it is set, then clear */
        const uint32_t set_ = n & 1, bit = n & 2 ? 21 : 5, when = !(n & 4);
        memset(&s, 0, sizeof s);
        position(&s);
        vec(&s, 1, O_TEX0, C, V, V, 1);
        slot(&s, V_SOP, 17, V_S2, 0, V_TARGET, 4, V_BBIT, bit, V_BIF, when, 0);
        vec(&s, 1, O_TEX0, C, V, V, 2);
        slot(&s, 0);
        g.vs.branch_bits = set_ ? 1u << bit : ~(1u << bit);
        run_vp("BRB", &s);
        const float v = set_ == when ? 1.f : -5.f;
        want("BRB", 0, v, v, v, v);
    }

    memset(&s, 0, sizeof s); /* a loop with no exit ends after 65536 instructions, three to a pass */
    position(&s);
    vec(&s, 3, 1, T(1), V, C, 1);
    vec(&s, 1, O_TEX0, T(1), V, V, 0);
    slot(&s, V_SOP, 9, V_S2, 0, V_TARGET, 1, 0);
    slot(&s, 0);
    run_vp("endless loop", &s);
    g.tol = .01;
    want("endless loop", 0, 21845, 21845, 21845, 21845);
    g.tol = 1e-5;

    memset(&s, 0, sizeof s); /* started at slot 1, and jumping back to slot 0 */
    vec(&s, 1, O_TEX0, T(1), V, V, 0);
    vend(&s);
    position(&s);
    vec(&s, 1, 1, C, V, V, 1);
    slot(&s, V_SOP, 9, V_S2, 0, V_TARGET, 0, 0);
    slot(&s, 0);
    g.start = 1;
    run_vp("start past its lowest slot", &s);
    want("start past its lowest slot", 0, 1, 1, 1, 1);
    g.start = 0;

    for (uint16_t snap = 0; snap < 2; snap++) { /* the scalar op reads r1, which the vector op beside it writes */
        memset(&s, 0, sizeof s);
        position(&s);
        vec(&s, 1, 1, C, V, V, 1);
        slot(&s, V_VOP, 1, V_VMASK, 0xF, V_VTMP, 1, V_S0, C, V_CIDX, 2, V_SOP, 1, V_SMASK, 0xF, V_STMP, 2, V_S2, T(1),
             0);
        vec(&s, 1, O_TEX0, T(2), V, V, 0);
        vec(&s, 1, O_TEX0 + 1, T(1), V, V, 0);
        g.dec.vp_snapshot = snap;
        run_vp("a pair", &s);
        const float v = snap ? 1.f : -5.f;
        want("a pair, scalar", 0, v, v, v, v);
        want("a pair, vector", 1, -5, -5, -5, -5);
    }
    g.dec.vp_snapshot = brr_policy_default.vp_snapshot;

    memset(&s, 0, sizeof s); /* a predicated write, lane by lane */
    constant(3, -1, 0, 1, 0);
    position(&s);
    vec(&s, 1, O_TEX0, C, V, V, 1);
    slot(&s, V_VOP, 1, V_VMASK, 0xF, SETCC, V_S0, C, V_CIDX, 3, 0);
    slot(&s, V_VOP, 1, V_VMASK, 0xF, V_VRES, 1, V_DST, 7, V_TEST, 1, V_COND, GE, V_CCSWZ, VSW(0, 1, 2, 0), V_S0, C,
         V_CIDX, 2, 0);
    run_vp("predicated write", &s);
    want("predicated write", 0, 1, -5, -5, 1);

    memset(&s, 0, sizeof s); /* no back colour written: back faces show the front one */
    constant(4, .25f, .5f, .75f, 1);
    position(&s);
    vec(&s, 1, O + 1, C, V, V, 4);
    g.key.two_side = 1;
    g.flip = 1;
    run_vp("no back colour", &s);
    want("no back colour", 2, .25f, .5f, .75f, 1);
}

/* ---- without the GPU: refusals, and text that DXC accepts ---- */

static int emit_code(code* c)
{
    brr_prog p;
    brr_hlsl h;
    reset();
    if (decode_fp(&p, c) != BRR_DECODE_OK)
        return 1;
    const int e = brr_hlsl_emit(&h, &p, &g.key, &g.pol);
    CHECK((e == BRR_HLSL_OK) == (h.text != NULL), "a refusal leaves no text");
    brr_hlsl_free(&h);
    brr_prog_free(&p);
    return e;
}

static void test_refusals(void)
{
    code c = {0};
    input(mov(&c, DR(0), IN), 15);
    CHECK(emit_code(&c) == BRR_HLSL_REFUSED, "f[15] is refused");
    memset(&c, 0, sizeof c);
    op(&c, 0x35, DR(0), R(1), R(1), R(1));
    CHECK(emit_code(&c) == BRR_HLSL_REFUSED, "an unknown opcode is refused");
    memset(&c, 0, sizeof c);
    flow(&c, 0x40, TR);
    mov(&c, DR(0), R(1));
    CHECK(emit_code(&c) == BRR_HLSL_REFUSED, "BRK outside a loop is refused");
    for (uint32_t n = BRR_HLSL_MAX_INS; n < BRR_HLSL_MAX_INS + 2; n++) {
        memset(&c, 0, sizeof c);
        while (c.n < n)
            mov(&c, DR(0), R(1));
        CHECK(emit_code(&c) == (n > BRR_HLSL_MAX_INS ? BRR_HLSL_TOO_LONG : BRR_HLSL_OK), "%u instructions",
              (unsigned)n);
    }

    brr_prog p;
    brr_hlsl h;
    memset(&c, 0, sizeof c); /* one inline constant more than the uniform buffers hold */
    movk(&c, DR(0), 1, 1, 1, 1);
    CHECK(decode_fp(&p, &c) == BRR_DECODE_OK, "one constant decodes");
    p.nconst = BRR_HLSL_FS_CONSTS + 1;
    CHECK(brr_hlsl_emit(&h, &p, &g.key, &g.pol) == BRR_HLSL_TOO_LONG && !h.text, "769 constants are refused");
    brr_prog_free(&p);
    store s = {0};
    slot(&s, V_SOP, 8, 0); /* a jump through A */
    slot(&s, 0);
    vend(&s);
    CHECK(brr_vp_decode(&p, s.w[0], 0, &brr_policy_default) == BRR_DECODE_OK, "a jump through A decodes");
    CHECK(brr_hlsl_emit(&h, &p, &g.key, &g.pol) == BRR_HLSL_REFUSED, "a jump through A is refused");
    brr_prog_free(&p);
}

static void check_reload(const char* dir, const brr_prog* fp, uint32_t hits, const char* name)
{
    brr_pipelines* c = brr_pipelines_open(g_dev);
    CHECK(c, "%s: open pipeline cache", name);
    if (!c) return;
    brr_pipelines_set_cache_dir(c, dir);
    const brr_shader* fs = brr_shader_get(c, fp, &g.key);
    CHECK(fs && fs->gpu && fs->nuniform == 2 && !fs->nsampler, "%s: valid fragment shader", name);
    brr_pipelines_stats stats;
    brr_pipelines_stats_get(c, &stats);
    CHECK(stats.disk_hits == hits && stats.dxc_opens == 1u - hits, "%s: %u hits, %u DXC opens", name,
          stats.disk_hits, stats.dxc_opens);
    brr_pipelines_close(c);
}

static uint64_t cache_hash(const uint8_t* data, size_t size)
{
    uint64_t hash = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < size; i++)
        hash = (hash ^ data[i]) * 0x100000001b3ull;
    return hash;
}

static void check_damaged_entries(const char* dir, const brr_prog* fp)
{
    /* This program only depends on control and the number of targets. */
    const brr_hlsl_key narrowed = {.control = g.key.control, .ncolor = g.key.ncolor};
    brr_cache_key key;
    brr_cache_key_init(&key, dir, g_spirv, fp, &narrowed);
    const size_t meta = 16 + key.size + 1;
    size_t size = 0;
    uint8_t* data = key.path ? SDL_LoadFile(key.path, &size) : NULL;
    CHECK(data && size > meta + 28, "read the cached fragment shader");
    if (!data || size <= meta + 28) goto done;
    uint64_t checksum;
    memcpy(&checksum, data + 8, sizeof checksum);
    CHECK(SDL_Swap64LE(checksum) == cache_hash(data + 16, size - 16), "independent checksum matches");

    const struct {
        const char* name;
        size_t offset;
        uint8_t flip;
    } cases[] = {
        {"bad checksum", size - 1, 1},
        {"17 samplers", meta, 17},
        {"old version", 4, 1},
        {"wrong uniform count", meta + 4, 1},
        {"unused texture unit", meta + 8 + 15, 1},
        {"wrong canonical word under the same filename", meta - 2, 1},
        {"wrong bytecode length", meta + 24, 1},
        {"SDL rejects bytecode magic", meta + 28, 1}
    };
    for (size_t i = 0; i < SDL_arraysize(cases); i++) {
        data[cases[i].offset] ^= cases[i].flip;
        if (i) {
            uint64_t hash = cache_hash(data + 16, size - 16);
            hash = SDL_Swap64LE(hash);
            memcpy(data + 8, &hash, sizeof hash);
        }
        CHECK(SDL_SaveFile(key.path, data, size), "write %s", cases[i].name);
        data[cases[i].offset] ^= cases[i].flip;
        check_reload(dir, fp, 0, cases[i].name);
        check_reload(dir, fp, 1, "recompiled shader replaces damaged entry");
    }
done:
    SDL_free(data);
    brr_cache_key_free(&key);
}

static void test_shader_disk_cache(void)
{
    char dir[96];
    SDL_snprintf(dir, sizeof dir, "brr-cache-%llx-%llx", (unsigned long long)SDL_GetPerformanceCounter(),
                 (unsigned long long)SDL_GetCurrentThreadID());
    /* Cleanup must never enter a pre-existing directory, even if two test processes race. */
#ifdef _WIN32
    const int created = _mkdir(dir);
#else
    const int created = mkdir(dir, 0700);
#endif
    if (created != 0) {
        CHECK(0, "create a private shader cache");
        return;
    }

    reset();
    store s = {0};
    code f = {0};
    brr_prog vp, first, second, refused, too_long;
    position(&s);
    vec(&s, 1, O + 1, C, V, V, 4);
    vend(&s);
    const int v = brr_vp_decode(&vp, s.w[0], 0, &brr_policy_default);
    movk(&f, DR(0), 1, 0, 0, 1);
    const int a = decode_fp(&first, &f);
    SDL_zero(f);
    movk(&f, DR(0), 0, 0.5f, 0.75f, 1);
    const int b = decode_fp(&second, &f);
    SDL_zero(f);
    input(mov(&f, DR(0), IN), 15);
    const int r = decode_fp(&refused, &f);
    SDL_zero(f);
    while (f.n <= BRR_HLSL_MAX_INS)
        mov(&f, DR(0), R(1));
    const int t = decode_fp(&too_long, &f);
    CHECK(!v && !a && !b && !r && !t, "disk cache programs decode");
    if (v || a || b || r || t) goto done;

    for (int warm = 0; warm < 2; warm++) {
        brr_pipelines* c = brr_pipelines_open(g_dev);
        CHECK(c, "open disk cache");
        if (!c) goto done;
        brr_pipelines_set_cache_dir(c, dir);
        const brr_shader* bad = brr_shader_get(c, &refused, &g.key);
        brr_pipelines_stats stats;
        brr_pipelines_stats_get(c, &stats);
        CHECK(bad && !bad->gpu && !stats.dxc_opens, "refusal needs no compiler");
        const brr_shader* vs = brr_shader_get(c, &vp, &g.key);
        const brr_shader* fs = brr_shader_get(c, warm ? &second : &first, &g.key);
        CHECK(vs && vs->gpu && vs->nuniform == 3 && vs->inputs == vp.inputs, "vertex shader reads constants");
        CHECK(fs && fs->gpu && fs->nuniform == 2, "fragment shader reads one inline constant");
        CHECK(brr_shader_get(c, &first, &g.key) == fs && brr_shader_get(c, &refused, &g.key) == bad,
              "memory hits include refusals and ignore patched constants");
        brr_pipelines_stats_get(c, &stats);
        CHECK(stats.disk_hits == (warm ? 3u : 0u) && stats.dxc_opens == (warm ? 0u : 1u),
              "warm=%d: %u disk hits, %u DXC opens", warm, stats.disk_hits, stats.dxc_opens);
        CHECK(stats.nshaders == 3 && stats.shader_misses == 3, "three memory entries");
        if (warm && vs && vs->gpu && fs && fs->gpu) {
            draw_shaders("disk cache", &second, vs, fs);
            want("new inline constant", 0, 0, 0.5f, 0.75f, 1);
        }
        const brr_shader* large = brr_shader_get(c, &too_long, &g.key);
        brr_pipelines_stats_get(c, &stats);
        CHECK(large && !large->gpu && stats.disk_hits == (warm ? 4u : 0u), "too-long program is cached");
        brr_pipelines_close(c);
    }
    check_damaged_entries(dir, &second);

done:
    brr_prog_free(&vp);
    brr_prog_free(&first);
    brr_prog_free(&second);
    brr_prog_free(&refused);
    brr_prog_free(&too_long);
    int count = 0;
    char** files = SDL_GlobDirectory(dir, "*.brrsc", 0, &count);
    CHECK(files && count == 4, "four disk entries and no temporary files, got %d", count);
    for (int i = 0; files && i < count; i++) {
        char* path;
        if (SDL_asprintf(&path, "%s/%s", dir, files[i]) < 0) continue;
        CHECK(SDL_RemovePath(path), "remove cache file: %s", SDL_GetError());
        SDL_free(path);
    }
    SDL_free(files);
    CHECK(SDL_RemovePath(dir), "remove cache directory: %s", SDL_GetError());
}

static void check_pipeline(brr_pipelines* c, const brr_shader* vs, const brr_shader* fs, SDL_GPUCullMode cull)
{
    brr_pipeline_key key;
    SDL_zero(key);
    key.vs = vs;
    key.fs = fs;
    key.corners = 3;
    key.ncolor = 1;
    key.color[0] = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    key.state.raster.cull_mode = cull;
    CHECK(vs && vs->gpu && fs && fs->gpu && brr_pipeline_get(c, &key), "pipeline with cull mode %d", (int)cull);
}

static void test_pipeline_lru(void)
{
    brr_pipelines* c = brr_pipelines_open(g_dev);
    CHECK(c, "open pipeline cache");
    if (!c) return;

    reset();
    store s = {0};
    code f = {0};
    brr_prog vp, fp1, fp2;
    position(&s);
    vend(&s);
    const int v = brr_vp_decode(&vp, s.w[0], 0, &brr_policy_default);
    movk(&f, DR(0), 0.25f, 0, 0, 1);
    const int a = decode_fp(&fp1, &f);
    /* Changing only the inline constant would leave the canonical stream unchanged. */
    SDL_zero(f);
    movk(&f, DR(0), 0.25f, 0, 0, 1);
    op(&f, 0x03, DR(0), R(0), R(0), 0);
    const int b = decode_fp(&fp2, &f);
    CHECK(!v && !a && !b, "cache test programs decode");
    if (v || a || b) goto done;

    brr_pipelines_stats before, after;
    brr_pipelines_set_limits(c, 2, 0);
    const brr_shader* vs = brr_shader_get(c, &vp, &g.key);
    const brr_shader* fs1 = brr_shader_get(c, &fp1, &g.key);
    check_pipeline(c, vs, fs1, SDL_GPU_CULLMODE_NONE);
    check_pipeline(c, vs, fs1, SDL_GPU_CULLMODE_FRONT);
    check_pipeline(c, vs, fs1, SDL_GPU_CULLMODE_BACK);
    check_pipeline(c, vs, fs1, SDL_GPU_CULLMODE_NONE);
    brr_pipelines_stats_get(c, &before);
    CHECK(before.npipelines == 3 && before.pipeline_misses == 3, "three distinct pipelines before trimming");
    brr_pipelines_trim(c);
    brr_pipelines_stats_get(c, &after);
    CHECK(after.npipelines == 2, "trim stops at the pipeline limit");
    check_pipeline(c, vs, fs1, SDL_GPU_CULLMODE_NONE);
    check_pipeline(c, vs, fs1, SDL_GPU_CULLMODE_BACK);
    brr_pipelines_stats_get(c, &after);
    CHECK(after.pipeline_misses == before.pipeline_misses, "both recent pipelines hit");
    check_pipeline(c, vs, fs1, SDL_GPU_CULLMODE_FRONT);
    brr_pipelines_stats_get(c, &after);
    CHECK(after.pipeline_misses == before.pipeline_misses + 1, "only the front-culling pipeline missed");

    /* Leave a single pipeline for FS1 and measure the exact budget for its two shaders. */
    brr_pipelines_set_limits(c, 1, 0);
    brr_pipelines_trim(c);
    brr_pipelines_stats_get(c, &before);
    CHECK(before.npipelines == 1 && before.nshaders == 2, "pipeline trimming keeps both shaders");
    const uint32_t budget = before.shader_bytes;
    const brr_shader* fs2 = brr_shader_get(c, &fp2, &g.key);
    check_pipeline(c, vs, fs2, SDL_GPU_CULLMODE_NONE);
    check_pipeline(c, vs, fs2, SDL_GPU_CULLMODE_BACK);
    check_pipeline(c, vs, fs1, SDL_GPU_CULLMODE_FRONT);
    CHECK(brr_shader_get(c, &vp, &g.key), "touch VS before FS2");
    CHECK(brr_shader_get(c, &fp2, &g.key), "touch FS2");
    CHECK(brr_shader_get(c, &vp, &g.key), "touch VS before FS1");
    CHECK(brr_shader_get(c, &fp1, &g.key), "touch FS1");
    brr_pipelines_stats_get(c, &before);
    CHECK(before.nshaders == 3 && before.npipelines == 3 && before.shader_bytes > budget, "FS2 exceeds the budget");
    brr_pipelines_set_limits(c, 0, budget);
    brr_pipelines_trim(c);
    brr_pipelines_stats_get(c, &after);
    CHECK(after.nshaders == 2 && after.shader_bytes == budget, "trim stops at the shader byte limit");
    CHECK(after.npipelines == 1, "both pipelines that use FS2 were removed");
    vs = brr_shader_get(c, &vp, &g.key);
    fs1 = brr_shader_get(c, &fp1, &g.key);
    check_pipeline(c, vs, fs1, SDL_GPU_CULLMODE_FRONT);
    brr_pipelines_stats_get(c, &after);
    CHECK(after.shader_misses == before.shader_misses && after.pipeline_misses == before.pipeline_misses,
          "VS, FS1 and their pipeline hit");
    fs2 = brr_shader_get(c, &fp2, &g.key);
    check_pipeline(c, vs, fs2, SDL_GPU_CULLMODE_NONE);
    check_pipeline(c, vs, fs2, SDL_GPU_CULLMODE_BACK);
    brr_pipelines_stats_get(c, &after);
    CHECK(after.shader_misses == before.shader_misses + 1 && after.pipeline_misses == before.pipeline_misses + 2,
          "FS2 and both dependent pipelines were rebuilt");
    CHECK(after.shader_bytes == before.shader_bytes, "rebuilding FS2 restores the original byte count");

    brr_pipelines_set_limits(c, 0, 0);
    brr_pipelines_trim(c);
    brr_pipelines_stats_get(c, &after);
    CHECK(after.nshaders == 3 && after.npipelines == 3, "restoring both defaults keeps all entries");

    /* VS was looked up before both fragment shaders and is shared by all three pipelines. */
    brr_pipelines_set_limits(c, 0, after.shader_bytes - 1);
    brr_pipelines_trim(c);
    brr_pipelines_stats_get(c, &after);
    CHECK(after.nshaders == 2 && !after.npipelines, "evicting VS removes every dependent pipeline");

done:
    brr_pipelines_close(c);
    brr_prog_free(&vp);
    brr_prog_free(&fp1);
    brr_prog_free(&fp2);
}

static uint32_t rnd(void)
{
    static uint32_t s = 1;
    s = s * 1664525u + 1013904223u;
    return s >> 8 ^ s << 16;
}

/* The adds and multiplies of a SPIR-V module that a driver may fuse: those without a NoContraction decoration. */
static int contractible(const uint32_t* w, size_t n)
{
    static uint8_t exact[1 << 16];
    int left = 0;
    memset(exact, 0, sizeof exact);
    for (size_t i = 5; i < n && w[i] >> 16; i += w[i] >> 16) { /* decorations come before the code */
        const uint32_t o = w[i] & 0xFFFF;
        if (o == 71 && w[i + 2] == 42) /* OpDecorate id NoContraction */
            exact[w[i + 1] & 0xFFFF] = 1;
        else if (o == 129 || o == 133) /* OpFAdd, OpFMul: type, id, operands */
            left += !exact[w[i + 2] & 0xFFFF];
    }
    return left;
}

/* Whether a SPIR-V module has a variable for the size of points, which Vulkan needs from a vertex shader. */
static int has_point_size(const uint32_t* w, size_t n)
{
    for (size_t i = 5; i < n && w[i] >> 16; i += w[i] >> 16)
        if (w[i] == (4u << 16 | 71) && w[i + 2] == 11 && w[i + 3] == 1) /* OpDecorate id BuiltIn PointSize */
            return 1;
    return 0;
}

/* Compiles a decoded program to both targets; returns 0 when the emitter refuses it. */
static int compile_both(const char* name, const brr_prog* p)
{
    brr_hlsl h;
    if (brr_hlsl_emit(&h, p, &g.key, &g.pol) != BRR_HLSL_OK)
        return 0;
    for (int spirv = 0; spirv < 2; spirv++) {
        size_t n = 0;
        void* bin = brr_dxc_compile(g_dxc, p->stage, spirv, h.text, h.len, &n);
        CHECK(bin && n, "%s, %s: %s\n%s", name, spirv ? "SPIR-V" : "DXIL", SDL_GetError(), h.text);
        const int left = bin && spirv ? contractible(bin, n / 4) : 0;
        CHECK(!left, "%s: %d operations may be fused\n%s", name, left, h.text);
        CHECK(!bin || !spirv || has_point_size(bin, n / 4) == (p->stage == BRR_VERTEX), "%s: the size of points", name);
        SDL_free(bin);
    }
    brr_hlsl_free(&h);
    return 1;
}

static void random_state(void)
{
    static const uint16_t fog[] = {BRR_FOG_LINEAR, BRR_FOG_EXP, BRR_FOG_EXP2, BRR_FOG_EXP2_ABS};
    reset();
    g.key.control = (uint8_t)(rnd() & BRR_FS_CONTROL_MASK);
    g.key.ncolor = (uint8_t)(rnd() % 5);
    g.key.two_side = rnd() & 1;
    g.key.fog_mode = fog[rnd() % 4];
    g.key.shadow = (uint16_t)rnd();
    g.key.texcoord_2d = (uint16_t)rnd();
    for (int i = 0; i < 16; i++)
        g.key.tex_dim[i] = (uint8_t)(rnd() % 4);
    for (size_t i = 0; i < sizeof g.pol; i++)
        ((uint8_t*)&g.pol)[i] = rnd() & 1;
}

/* n random slots without what the emitter refuses: unknown ops, jumps through A, type-0 sources, o[16-30], A2-A63. */
static void random_vp(store* s, uint32_t n)
{
    memset(s, 0, sizeof *s);
    for (; s->n < n; s->n++) {
        uint32_t* w = s->w[s->n];
        for (int k = 0; k < 4; k++)
            w[k] = rnd();
        const uint32_t sop = rnd() % 19;
        set(w, V_END, s->n == n - 1);
        const uint32_t vop = rnd() % 23;
        set(w, V_VOP, vop);
        if (vop == 13)
            set(w, V_VTMP, rnd() & 1);
        set(w, V_SOP, sop == 8 ? 1 : sop);
        set(w, V_DST, rnd() % 16);
        set(w, F(55, 1), 1), set(w, F(38, 1), 1), set(w, F(21, 1), 1);
        if ((sop >= 9 && sop <= 11) || sop >= 17)
            set(w, V_TARGET, rnd() % n), set(w, V_TARGET9, 0);
    }
}

/* n random instructions, some inside a two-instruction IF, LOOP or REP, with register and input operands only. */
static void random_fp(code* c, uint32_t n)
{
    uint32_t end = 0;
    memset(c, 0, sizeof *c);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t o = 1 + rnd() % 0x3C;
        if (o == 0x30 || o == 0x32 || o == 0x35 || o == 0x37)
            o = 0x04;
        uint32_t* w = op(c, o, rnd() & 0xFE, rnd() & 0x3FFFD, rnd() & 0x3FFFD, rnd() & 0x3FFFD);
        w[0] |= (rnd() & 0x80FE0100u) | (rnd() % 15) << 13;
        w[2] |= rnd() & 0x7FF80000u;
        w[3] |= rnd() & 0xFFF80000u;
        cond(w, rnd() % 8, rnd() & 0xFF);
        if (c->n >= end && rnd() % 4 == 0) {
            const uint32_t kind = 0x42 + rnd() % 3;
            w = kind == 0x42 ? flow(c, kind, NE) : loop(c, kind, rnd() % 256, rnd() % 256, rnd() % 256);
            end = c->n + 2;
            if (kind == 0x42)
                w[2] |= (c->n + 1) * 4;
            w[3] = end * 4;
        }
    }
    for (int i = 0; i < 3; i++)
        mov(c, DR(0), R(1));
}

static void test_compiles(void)
{
    static store s;
    brr_prog p;
    for (size_t i = 0; i < SDL_arraysize(k_cg_vp); i++) {
        memset(&s, 0, sizeof s);
        memcpy(s.w, k_cg_vp[i].words, k_cg_vp[i].nslots * 16);
        reset();
        CHECK(brr_vp_decode(&p, s.w[0], 0, &brr_policy_default) == BRR_DECODE_OK && compile_both(k_cg_vp[i].name, &p),
              "%s is refused", k_cg_vp[i].name);
        brr_prog_free(&p);
    }
    for (size_t i = 0; i < SDL_arraysize(k_cg_fp); i++) {
        reset();
        CHECK(brr_fp_decode(&p, k_cg_fp[i].bytes, k_cg_fp[i].size, &brr_policy_default) == BRR_DECODE_OK &&
                  compile_both(k_cg_fp[i].name, &p),
              "%s is refused", k_cg_fp[i].name);
        brr_prog_free(&p);
    }
    if (!g_spirv) { /* the longest chain of instructions: on a default stack of 1 MiB, DXC's recursion overflows */
        code c = {0};
        input(mov(&c, DH(0), IN), TEX0);
        while (c.n < BRR_HLSL_MAX_INS)
            cond(setcc(mov(&c, DH(0), SWZ(H(0), 3, 2, 1, 0))), 1 + c.n % 6, ID ^ (c.n & 3));
        reset();
        const int e = decode_fp(&p, &c);
        CHECK(e == BRR_DECODE_OK && compile_both("the longest chain", &p), "the longest chain is refused");
        brr_prog_free(&p);
    }
    int vps = 0, fps = 0;
    for (int it = 0; it < 60; it++) {
        random_vp(&s, 4 + rnd() % 12);
        random_state();
        int e = brr_vp_decode(&p, s.w[0], 0, &brr_policy_default);
        CHECK(e == BRR_DECODE_OK, "random vertex program: %s", brr_prog_error(e));
        if (e == BRR_DECODE_OK)
            vps += compile_both("random vertex program", &p);
        brr_prog_free(&p);
        code c;
        random_fp(&c, 4 + rnd() % 12);
        e = decode_fp(&p, &c);
        CHECK(e == BRR_DECODE_OK, "random fragment program: %s", brr_prog_error(e));
        if (e == BRR_DECODE_OK)
            fps += compile_both("random fragment program", &p);
        brr_prog_free(&p);
    }
    CHECK(vps == 60 && fps == 60, "some random programs never reached DXC: %d vertex and %d fragment did", vps, fps);
}

/* ---- the helper program that runs DXC ---- */

static const char k_small[] = "float4 main() : SV_Target { return 1; }";
/* DXC unrolls this loop for DXIL, which takes it far longer than any limit here. */
static const char k_slow[] = "float4 main(float4 p : SV_Position) : SV_Target"
                             "{ float4 a = p; [unroll] for (int i = 0; i < 100000; i++) a = a * a + p; return a; }";

static void compile_small(brr_dxc* d, const char* when)
{
    size_t n = 0;
    void* bin = brr_dxc_compile(d, BRR_FRAGMENT, 0, k_small, sizeof k_small - 1, &n);
    CHECK(bin && n, "a small shader %s: %s", when, SDL_GetError());
    SDL_free(bin);
}

/* Helpers and plain processes that start at the same moment. Such a process gets a copy of every inheritable handle, so
 * it can hold a helper's end of a pipe open after that helper has ended. */
#define STARTERS 4
static SDL_AtomicInt g_waiting;
typedef struct starter {
    const char* path; /* a plain process of this program, or NULL for a helper */
    brr_dxc* helper;
    SDL_Process* plain;
} starter;
static int SDLCALL start_together(void* user)
{
    starter* s = user;
    SDL_AddAtomicInt(&g_waiting, -1);
    while (SDL_GetAtomicInt(&g_waiting) > 0)
        SDL_CPUPauseInstruction();
    if (s->path)
        s->plain = SDL_CreateProcess((const char*[]){s->path, NULL}, true);
    else
        s->helper = brr_dxc_open(5000);
    return 0;
}

static void test_helper(void)
{
    /* A helper must not keep a file open that the game had open when the helper started. */
    static const char k_file[] = "brr_hlsl_test.tmp";
    FILE* f = fopen(k_file, "wb");
    brr_dxc* d = brr_dxc_open(1000);
    CHECK(f && !fclose(f) && !remove(k_file), "a file that was open when the helper started can't be deleted");
    CHECK(d, "the helper with a limit of 1 s: %s", SDL_GetError());
    if (!d)
        return;
    size_t n = 1;
    const Uint64 t = SDL_GetTicks();
    void* bin = brr_dxc_compile(d, BRR_FRAGMENT, 0, k_slow, sizeof k_slow - 1, &n);
    const Uint64 ms = SDL_GetTicks() - t;
    CHECK(!bin && !n && strstr(SDL_GetError(), "within 1000 ms"), "the slow shader: %s", SDL_GetError());
    CHECK(ms >= 1000 && ms < 5000, "the slow shader was stopped after %d ms", (int)ms);
    compile_small(d, "after the time limit");

    /* DXC's parser recurses at each '!' until the stack ends. */
    static char deep[1 << 20];
    memset(deep, '!', sizeof deep);
    memcpy(deep, "float4 main() : SV_Target { return ", 35);
    memcpy(deep + sizeof deep - 4, "1; }", 4);
    bin = brr_dxc_compile(d, BRR_FRAGMENT, 0, deep, sizeof deep, &n);
    CHECK(!bin && !n && strstr(SDL_GetError(), "ended before"), "a crash in DXC: %s", SDL_GetError());
    compile_small(d, "after a crash");

    bin = brr_dxc_compile(d, BRR_FRAGMENT, 0, "nonsense", 8, &n);
    CHECK(!bin && !n && strstr(SDL_GetError(), "error:"), "DXC's messages: %s", SDL_GetError());
    compile_small(d, "after an error");
    brr_dxc_close(d);

    char* path = NULL;
    CHECK(SDL_asprintf(&path, "%s" BRR_DXC_HELPER, SDL_GetBasePath()) >= 0, "out of memory");
    starter starters[STARTERS] = {{path, NULL, NULL}, {NULL, NULL, NULL}, {path, NULL, NULL}, {NULL, NULL, NULL}};
    SDL_Thread* threads[STARTERS];
    SDL_SetAtomicInt(&g_waiting, STARTERS);
    for (int i = 0; i < STARTERS; i++) {
        threads[i] = SDL_CreateThread(start_together, "starter", &starters[i]);
        if (!threads[i])
            SDL_AddAtomicInt(&g_waiting, -1);
    }
    for (int i = 0; i < STARTERS; i++)
        SDL_WaitThread(threads[i], NULL);
    for (int i = 0; i < STARTERS; i++) {
        if (starters[i].path)
            continue;
        CHECK(starters[i].helper, "a helper that starts beside other processes");
        if (starters[i].helper)
            brr_dxc_compile(starters[i].helper, BRR_FRAGMENT, 0, deep, sizeof deep, &n);
        CHECK(strstr(SDL_GetError(), "ended before"), "a crash beside other processes: %s", SDL_GetError());
    }
    for (int i = 0; i < STARTERS; i++) {
        brr_dxc_close(starters[i].helper);
        SDL_KillProcess(starters[i].plain, true);
        SDL_DestroyProcess(starters[i].plain);
    }

    /* The game ends in the middle of a compile, which closes the helper's stdin. */
    const brr_dxc_request rq = {BRR_FRAGMENT, 0, sizeof k_slow - 1};
    SDL_Process* p = SDL_CreateProcess((const char*[]){path, NULL}, true);
    SDL_free(path);
    CHECK(p, "the helper by itself: %s", SDL_GetError());
    if (!p)
        return;
    SDL_IOStream* to = SDL_GetProcessInput(p);
    CHECK(SDL_WriteIO(to, &rq, sizeof rq) == sizeof rq && SDL_WriteIO(to, k_slow, rq.size) == rq.size,
          "the request: %s", SDL_GetError());
    SDL_Delay(500); /* long enough for the compile to start */
    CHECK(!SDL_WaitProcess(p, false, NULL), "the helper ended during a compile");
    SDL_CloseIO(to);
    int ended = 0;
    for (int i = 0; i < 500 && !ended; i++) {
        SDL_Delay(10);
        ended = SDL_WaitProcess(p, false, NULL);
    }
    CHECK(ended, "the helper goes on compiling after the game has ended");
    SDL_KillProcess(p, true);
    SDL_DestroyProcess(p);
}

/* ---- set-up ---- */

static int make_textures(void)
{
    const SDL_GPUTextureFormat f = SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT;
    const SDL_GPUTextureUsageFlags use = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    g_tex[BRR_DIM_2D] = g_tex[BRR_DIM_1D] = texture(SDL_GPU_TEXTURETYPE_2D, f, use, 4, 1, 2);
    g_tex[BRR_DIM_3D] = texture(SDL_GPU_TEXTURETYPE_3D, f, use, 2, 2, 1);
    g_tex[BRR_DIM_CUBE] = texture(SDL_GPU_TEXTURETYPE_CUBE, f, use, 1, 6, 1);
    g_tex[4] = texture(SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
                       use | SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET, 4, 1, 1);
    g_tex[5] = texture(SDL_GPU_TEXTURETYPE_CUBE, SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
                       use | SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET, 1, 6, 1);
    SDL_GPUSamplerCreateInfo si;
    SDL_zero(si);
    si.max_lod = 1000;
    si.address_mode_u = si.address_mode_v = si.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    g_samp[0] = SDL_CreateGPUSampler(g_dev, &si);
    si.enable_compare = true;
    si.compare_op = SDL_GPU_COMPAREOP_LESS;
    g_samp[1] = SDL_CreateGPUSampler(g_dev, &si);
    const SDL_GPUTransferBufferCreateInfo ui = {SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, 4096, 0};
    SDL_GPUTransferBuffer* up = SDL_CreateGPUTransferBuffer(g_dev, &ui);
    float(*px)[4] = up ? SDL_MapGPUTransferBuffer(g_dev, up, false) : NULL;
    if (!g_samp[0] || !g_samp[1] || !px)
        return 0;

    /* Texels from 0: 2D level 0; 16: level 1; 32: 3D; 64, 80 ..: one cube face each. */
    memset(px, 0, 4096);
    for (int i = 0; i < 16; i++)
        px[i][0] = (float)(i % 4) + .5f, px[i][1] = (float)(i / 4) + .625f, px[i][2] = .75f, px[i][3] = .875f;
    for (int i = 0; i < 4; i++)
        px[16 + i][0] = (float)(i % 2) + 10.5f, px[16 + i][1] = (float)(i / 2) + 10.625f, px[16 + i][2] = 10.75f,
                   px[16 + i][3] = 10.875f;
    for (int i = 0; i < 8; i++)
        px[32 + i][0] = (float)(i & 1), px[32 + i][1] = (float)(i >> 1 & 1), px[32 + i][2] = (float)(i >> 2),
                   px[32 + i][3] = 1;
    for (int i = 0; i < 6; i++)
        px[64 + 16 * i][0] = (float)i, px[64 + 16 * i][3] = 1;
    SDL_UnmapGPUTransferBuffer(g_dev, up);
    SDL_GPUCommandBuffer* cb = SDL_AcquireGPUCommandBuffer(g_dev);
    SDL_GPUCopyPass* cp = SDL_BeginGPUCopyPass(cb);
    SDL_UploadToGPUTexture(cp, &(SDL_GPUTextureTransferInfo){up, 0, 4, 4},
                           &(SDL_GPUTextureRegion){.texture = g_tex[BRR_DIM_2D], .w = 4, .h = 4, .d = 1}, false);
    SDL_UploadToGPUTexture(cp, &(SDL_GPUTextureTransferInfo){up, 256, 2, 2},
                           &(SDL_GPUTextureRegion){
                               .texture = g_tex[BRR_DIM_2D], .mip_level = 1, .w = 2, .h = 2, .d = 1},
                           false);
    SDL_UploadToGPUTexture(cp, &(SDL_GPUTextureTransferInfo){up, 512, 2, 2},
                           &(SDL_GPUTextureRegion){.texture = g_tex[BRR_DIM_3D], .w = 2, .h = 2, .d = 2}, false);
    for (Uint32 i = 0; i < 6; i++)
        SDL_UploadToGPUTexture(cp, &(SDL_GPUTextureTransferInfo){up, 1024 + 256 * i, 1, 1},
                               &(SDL_GPUTextureRegion){
                                   .texture = g_tex[BRR_DIM_CUBE], .layer = i, .w = 1, .h = 1, .d = 1},
                               false);
    SDL_EndGPUCopyPass(cp);
    for (Uint8 i = 0; i < 7; i++) {
        SDL_GPUDepthStencilTargetInfo dt = depth_target(g_tex[i ? 5 : 4]);
        dt.layer = i ? i - 1 : 0;
        SDL_EndGPURenderPass(SDL_BeginGPURenderPass(cb, NULL, 0, &dt));
    }
    SDL_ReleaseGPUTransferBuffer(g_dev, up);
    return SDL_SubmitGPUCommandBuffer(cb);
}

int main(void)
{
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return 1;
    }
    g_dev = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_DXIL | SDL_GPU_SHADERFORMAT_SPIRV, true, NULL);
    g_dxc = brr_dxc_open(BRR_DXC_LIMIT_MS);
    if (!g_dev || !g_dxc) {
        fprintf(stderr, "%s: %s\n", g_dev ? "DXC" : "GPU device", SDL_GetError());
        return 1;
    }
    g_spirv = (SDL_GetGPUShaderFormats(g_dev) & SDL_GPU_SHADERFORMAT_SPIRV) != 0;
    if (!make_textures()) {
        fprintf(stderr, "textures: %s\n", SDL_GetError());
        return 1;
    }
    test_refusals();
    test_pipeline_lru();
    test_shader_disk_cache();
    test_fp_ops();
    test_fp_packs();
    test_fp_results();
    test_fp_alias();
    test_fp_conditions();
    test_fp_flow();
    test_fp_inputs();
    test_fp_fog();
    test_textures();
    test_fp_outputs();
    test_vp_hardware();
    test_vp_ops();
    test_vp_address();
    test_vp_flow();
    test_compiles();
    test_helper();
    brr_dxc_close(g_dxc);
    printf("%s, %s: %d failures\n", SDL_GetGPUDeviceDriver(g_dev), g_spirv ? "SPIR-V" : "DXIL", g_failures);
    SDL_DestroyGPUDevice(g_dev);
    SDL_Quit();
    return g_failures != 0;
}
