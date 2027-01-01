/* SPDX-License-Identifier: MPL-2.0 */
#include "pipeline.h"
#include "dxc.h"
#include "shader_cache.h"

#include <stdio.h>
#include <string.h>

typedef struct shader_entry {
    struct shader_entry* next;
    struct shader_entry *lru_prev, *lru_next;
    uint64_t id;
    brr_hlsl_key key;
    int stage;
    uint32_t ncanon;
    uint32_t* canon;
    brr_shader sh;
} shader_entry;

typedef struct pipeline_entry {
    struct pipeline_entry* next;
    struct pipeline_entry *lru_prev, *lru_next;
    brr_pipeline_key key;
    SDL_GPUGraphicsPipeline* gpu;
} pipeline_entry;

#define BUCKETS 256u
/* A depth offset is a float in the pipeline, so a game that moves one steadily makes new pipelines without end. */
#define MAX_PIPELINES 4096u
/* Programs, and what the driver may keep for a shader. A program that is refused costs no run of DXC, so many can come
 * quickly. */
#define MAX_SHADER_BYTES (128u << 20)
#define SHADER_BYTES     (16u << 10)

struct brr_pipelines {
    SDL_GPUDevice* dev;
    int spirv;
    int dxc_failed;
    const char* cache_dir;
    brr_dxc* dxc;
    shader_entry* shaders[BUCKETS];
    pipeline_entry* pipelines[BUCKETS];
    shader_entry *shader_head, *shader_tail;
    pipeline_entry *pipeline_head, *pipeline_tail;
    uint32_t max_pipelines, max_shader_bytes;
    uint32_t nshaders, npipelines, shader_bytes;
    uint32_t shader_misses, pipeline_misses;
    uint32_t disk_hits, dxc_opens;
};

void brr_pipelines_set_cache_dir(brr_pipelines* c, const char* dir)
{
    c->cache_dir = dir;
}

void brr_pipelines_set_limits(brr_pipelines* c, uint32_t max_pipelines, uint32_t max_shader_bytes)
{
    c->max_pipelines = max_pipelines ? max_pipelines : MAX_PIPELINES;
    c->max_shader_bytes = max_shader_bytes ? max_shader_bytes : MAX_SHADER_BYTES;
}

void brr_pipelines_stats_get(const brr_pipelines* c, brr_pipelines_stats* out)
{
    out->nshaders = c->nshaders;
    out->npipelines = c->npipelines;
    out->shader_bytes = c->shader_bytes;
    out->shader_misses = c->shader_misses;
    out->pipeline_misses = c->pipeline_misses;
    out->disk_hits = c->disk_hits;
    out->dxc_opens = c->dxc_opens;
}

brr_pipelines* brr_pipelines_open(SDL_GPUDevice* dev)
{
    brr_pipelines* c = SDL_calloc(1, sizeof *c);
    if (!c) return NULL;
    c->dev = dev;
    c->spirv = (SDL_GetGPUShaderFormats(dev) & SDL_GPU_SHADERFORMAT_SPIRV) != 0;
    brr_pipelines_set_limits(c, 0, 0);
    return c;
}

static uint32_t shader_entry_bytes(uint32_t ncanon)
{
    return ncanon * (uint32_t)sizeof(uint32_t) + SHADER_BYTES;
}

static uint32_t pipeline_bucket(const brr_pipeline_key* key)
{
    uint64_t h = 0xcbf29ce484222325ull; /* FNV-1a 64 */
    for (size_t i = 0; i < sizeof *key; i++)
        h = (h ^ ((const uint8_t*)key)[i]) * 0x100000001b3ull;
    return (uint32_t)(h % BUCKETS);
}

static void unlink_shader(brr_pipelines* c, shader_entry* e)
{
    if (e->lru_prev) e->lru_prev->lru_next = e->lru_next;
    else c->shader_head = e->lru_next;
    if (e->lru_next) e->lru_next->lru_prev = e->lru_prev;
    else c->shader_tail = e->lru_prev;
}

static void promote_shader(brr_pipelines* c, shader_entry* e)
{
    if (e == c->shader_head) return;
    if (e->lru_prev) unlink_shader(c, e);
    e->lru_prev = NULL;
    e->lru_next = c->shader_head;
    if (c->shader_head) c->shader_head->lru_prev = e;
    else c->shader_tail = e;
    c->shader_head = e;
}

static void unlink_pipeline(brr_pipelines* c, pipeline_entry* e)
{
    if (e->lru_prev) e->lru_prev->lru_next = e->lru_next;
    else c->pipeline_head = e->lru_next;
    if (e->lru_next) e->lru_next->lru_prev = e->lru_prev;
    else c->pipeline_tail = e->lru_prev;
}

static void promote_pipeline(brr_pipelines* c, pipeline_entry* e)
{
    if (e == c->pipeline_head) return;
    if (e->lru_prev) unlink_pipeline(c, e);
    e->lru_prev = NULL;
    e->lru_next = c->pipeline_head;
    if (c->pipeline_head) c->pipeline_head->lru_prev = e;
    else c->pipeline_tail = e;
    c->pipeline_head = e;
}

/* SDL keeps resources used by pending command buffers until they complete. */
static void free_pipeline(brr_pipelines* c, pipeline_entry* e)
{
    if (e->gpu) SDL_ReleaseGPUGraphicsPipeline(c->dev, e->gpu);
    SDL_free(e);
}

static void free_shader(brr_pipelines* c, shader_entry* e)
{
    if (e->sh.gpu) SDL_ReleaseGPUShader(c->dev, e->sh.gpu);
    SDL_free(e->canon);
    SDL_free(e);
}

static void evict_pipeline(brr_pipelines* c, pipeline_entry* e)
{
    pipeline_entry** link = &c->pipelines[pipeline_bucket(&e->key)];
    while (*link != e) link = &(*link)->next;
    *link = e->next;
    unlink_pipeline(c, e);
    c->npipelines--;
    free_pipeline(c, e);
}

static void evict_shader(brr_pipelines* c, shader_entry* e)
{
    /* A new shader could reuse this address and match a stale pipeline key. */
    for (uint32_t i = 0; i < BUCKETS; i++)
        for (pipeline_entry* p = c->pipelines[i], *next; p; p = next) {
            next = p->next;
            if (p->key.vs == &e->sh || p->key.fs == &e->sh) evict_pipeline(c, p);
        }
    shader_entry** link = &c->shaders[e->id % BUCKETS];
    while (*link != e) link = &(*link)->next;
    *link = e->next;
    unlink_shader(c, e);
    c->nshaders--;
    c->shader_bytes -= shader_entry_bytes(e->ncanon);
    free_shader(c, e);
}

/* The pipelines go first: their keys point at the shaders. */
static void drop_all(brr_pipelines* c)
{
    for (uint32_t i = 0; i < BUCKETS; i++)
        for (pipeline_entry* e; (e = c->pipelines[i]) != NULL;) {
            c->pipelines[i] = e->next;
            free_pipeline(c, e);
        }
    c->pipeline_head = c->pipeline_tail = NULL;
    c->npipelines = 0;
    for (uint32_t i = 0; i < BUCKETS; i++)
        for (shader_entry* e; (e = c->shaders[i]) != NULL;) {
            c->shaders[i] = e->next;
            free_shader(c, e);
        }
    c->shader_head = c->shader_tail = NULL;
    c->nshaders = 0;
    c->shader_bytes = 0;
}

void brr_pipelines_trim(brr_pipelines* c)
{
    while (c->shader_bytes > c->max_shader_bytes && c->shader_tail)
        evict_shader(c, c->shader_tail);
    while (c->npipelines > c->max_pipelines && c->pipeline_tail)
        evict_pipeline(c, c->pipeline_tail);
}

void brr_pipelines_close(brr_pipelines* c)
{
    if (!c) return;
    drop_all(c);
    if (c->dxc) brr_dxc_close(c->dxc);
    SDL_free(c);
}

/* f[] numbers of the fragment inputs a key field changes (RPCS3, RSXFragmentProgram.h). */
enum { FP_COL0 = 1, FP_COL1, FP_FOGC, FP_TEX0 };

/* `key` with every field the program does not depend on at its default. */
static void narrow(brr_hlsl_key* k, const brr_prog* p, const brr_hlsl_key* key)
{
    SDL_zerop(k); /* padding too: it is compared byte by byte */
    for (int i = 0; i < 16; i++)
        if (p->tex_units >> i & 1) k->tex_dim[i] = key->tex_dim[i];
    if (p->stage == BRR_VERTEX) return;
    k->control = key->control;
    k->ncolor = key->ncolor;
    k->shadow = key->shadow & p->tex_units;
    k->texcoord_2d = key->texcoord_2d & (uint16_t)(p->inputs >> FP_TEX0 & 0x3FF);
    k->two_side = key->two_side && p->inputs & (1u << FP_COL0 | 1u << FP_COL1);
    if (p->inputs >> FP_FOGC & 1) k->fog_mode = key->fog_mode;
}

static void skipped(const brr_prog* p, const char* why)
{
    fprintf(stderr, "[brr] draws with %s program %016llx are skipped: %s\n",
            p->stage == BRR_VERTEX ? "vertex" : "fragment", (unsigned long long)p->id, why);
}

static void create_shader(brr_pipelines* c, const brr_prog* p, brr_shader* sh, const brr_hlsl* h,
                          const void* code, size_t size)
{
    SDL_GPUShaderCreateInfo ci;
    SDL_zero(ci);
    ci.entrypoint = "main";
    ci.format = c->spirv ? SDL_GPU_SHADERFORMAT_SPIRV : SDL_GPU_SHADERFORMAT_DXIL;
    ci.stage = p->stage == BRR_VERTEX ? SDL_GPU_SHADERSTAGE_VERTEX : SDL_GPU_SHADERSTAGE_FRAGMENT;
    ci.num_samplers = h->nsampler;
    ci.num_uniform_buffers = h->nuniform;
    ci.code = code;
    ci.code_size = size;
    sh->gpu = SDL_CreateGPUShader(c->dev, &ci);
    if (!sh->gpu) return;
    sh->nsampler = h->nsampler;
    sh->nuniform = h->nuniform;
    memcpy(sh->unit, h->unit, sizeof sh->unit);
}

static void load_shader(brr_pipelines* c, const brr_prog* p, shader_entry* e, const brr_cache_key* key)
{
    static const char refused[] = "it uses something no shader can be written for yet";
    static const char too_long[] = "it is too long";
    brr_hlsl h;
    void* code;
    size_t size;
    const brr_cache_status hit = brr_cache_load(key, p, &h, &code, &size);
    if (hit == BRR_CACHE_HIT_OK) {
        create_shader(c, p, &e->sh, &h, code, size);
        SDL_free(code);
        if (e->sh.gpu) {
            c->disk_hits++;
            return;
        }
        /* The driver may reject cached code. Only a successful replacement can overwrite it. */
    } else if (hit != BRR_CACHE_MISS) {
        c->disk_hits++;
        skipped(p, hit == BRR_CACHE_HIT_REFUSED ? refused : too_long);
        return;
    }

    const int result = brr_hlsl_emit(&h, p, &e->key, &brr_hlsl_policy_default);
    if (result == BRR_HLSL_REFUSED || result == BRR_HLSL_TOO_LONG) {
        skipped(p, result == BRR_HLSL_REFUSED ? refused : too_long);
        const brr_cache_status status = result == BRR_HLSL_REFUSED ? BRR_CACHE_HIT_REFUSED : BRR_CACHE_HIT_TOO_LONG;
        brr_cache_store(key, status, NULL, NULL, 0);
        return;
    }
    if (result != BRR_HLSL_OK) {
        skipped(p, "out of memory");
        return;
    }
    if (!c->dxc && !c->dxc_failed) {
        c->dxc_opens++;
        c->dxc = brr_dxc_open(BRR_DXC_LIMIT_MS);
        c->dxc_failed = !c->dxc;
        if (!c->dxc) fprintf(stderr, "[brr] cannot compile uncached shaders: %s\n", SDL_GetError());
    }
    if (c->dxc) {
        code = brr_dxc_compile(c->dxc, p->stage, c->spirv, h.text, h.len, &size);
        if (code) create_shader(c, p, &e->sh, &h, code, size);
        if (e->sh.gpu) brr_cache_store(key, BRR_CACHE_HIT_OK, &h, code, size);
        else skipped(p, SDL_GetError());
        SDL_free(code);
    }
    brr_hlsl_free(&h);
}

const brr_shader* brr_shader_get(brr_pipelines* c, const brr_prog* p, const brr_hlsl_key* key)
{
    brr_hlsl_key k;
    narrow(&k, p, key);
    shader_entry** head = &c->shaders[p->id % BUCKETS];
    for (shader_entry* e = *head; e; e = e->next)
        if (e->id == p->id && e->stage == p->stage && e->ncanon == p->ncanon && !memcmp(&e->key, &k, sizeof k) &&
            !memcmp(e->canon, p->canon, p->ncanon * sizeof *p->canon)) {
            promote_shader(c, e);
            return &e->sh;
        }

    c->shader_misses++;
    shader_entry* e = SDL_calloc(1, sizeof *e);
    uint32_t* canon = e ? SDL_malloc(p->ncanon * sizeof *canon) : NULL;
    if (!canon) {
        SDL_free(e);
        return NULL;
    }
    memcpy(canon, p->canon, p->ncanon * sizeof *canon);
    e->id = p->id;
    e->stage = p->stage;
    e->ncanon = p->ncanon;
    e->canon = canon;
    memcpy(&e->key, &k, sizeof k);
    e->sh.inputs = p->inputs;
    brr_cache_key disk;
    brr_cache_key_init(&disk, c->cache_dir, c->spirv, p, &k);
    load_shader(c, p, e, &disk);
    brr_cache_key_free(&disk);
    e->next = *head;
    *head = e;
    promote_shader(c, e);
    c->nshaders++;
    c->shader_bytes += shader_entry_bytes(e->ncanon);
    return &e->sh;
}

static SDL_GPUGraphicsPipeline* create(SDL_GPUDevice* dev, const brr_pipeline_key* key)
{
    static const SDL_GPUPrimitiveType prims[] = {SDL_GPU_PRIMITIVETYPE_POINTLIST, SDL_GPU_PRIMITIVETYPE_LINELIST,
                                                 SDL_GPU_PRIMITIVETYPE_TRIANGLELIST};
    SDL_GPUVertexAttribute at[16];
    SDL_GPUVertexBufferDescription vb;
    SDL_GPUColorTargetDescription ct[4];
    SDL_GPUGraphicsPipelineCreateInfo pi;
    SDL_zero(vb);
    SDL_zeroa(ct);
    SDL_zero(pi);
    Uint32 n = 0;
    for (Uint32 i = 0; i < 16; i++)
        if (key->vs->inputs >> i & 1) {
            at[n] = (SDL_GPUVertexAttribute){i, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, n * 16};
            n++;
        }
    vb.pitch = n * 16;
    pi.vertex_shader = key->vs->gpu;
    pi.fragment_shader = key->fs->gpu;
    pi.vertex_input_state.vertex_buffer_descriptions = &vb;
    pi.vertex_input_state.num_vertex_buffers = n != 0;
    pi.vertex_input_state.vertex_attributes = at;
    pi.vertex_input_state.num_vertex_attributes = n;
    pi.primitive_type = prims[key->corners - 1];
    pi.rasterizer_state = key->state.raster;
    pi.depth_stencil_state = key->state.zs;
    for (uint32_t i = 0; i < key->ncolor; i++) {
        ct[i].format = key->color[i];
        ct[i].blend_state = key->state.blend[i];
    }
    pi.target_info.color_target_descriptions = ct;
    pi.target_info.num_color_targets = key->ncolor;
    pi.target_info.depth_stencil_format = key->zeta;
    pi.target_info.has_depth_stencil_target = key->zeta != SDL_GPU_TEXTUREFORMAT_INVALID;
    return SDL_CreateGPUGraphicsPipeline(dev, &pi);
}

SDL_GPUGraphicsPipeline* brr_pipeline_get(brr_pipelines* c, const brr_pipeline_key* key)
{
    pipeline_entry** head = &c->pipelines[pipeline_bucket(key)];
    for (pipeline_entry* e = *head; e; e = e->next)
        if (!memcmp(&e->key, key, sizeof *key)) {
            promote_pipeline(c, e);
            return e->gpu;
        }

    c->pipeline_misses++;
    pipeline_entry* e = SDL_calloc(1, sizeof *e);
    if (!e) return NULL;
    memcpy(&e->key, key, sizeof *key);
    e->gpu = create(c->dev, key);
    if (!e->gpu) fprintf(stderr, "[brr] draws with one pipeline are skipped: %s\n", SDL_GetError());
    e->next = *head;
    *head = e;
    promote_pipeline(c, e);
    c->npipelines++;
    return e->gpu;
}
