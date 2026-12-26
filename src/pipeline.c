/* SPDX-License-Identifier: MPL-2.0 */
#include "pipeline.h"
#include "dxc.h"

#include <stdio.h>
#include <string.h>

typedef struct shader_entry {
    struct shader_entry* next;
    uint64_t id;
    brr_hlsl_key key;
    int stage;
    uint32_t ncanon;
    uint32_t* canon;
    brr_shader sh;
} shader_entry;

typedef struct pipeline_entry {
    struct pipeline_entry* next;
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
    int dxc_failed; /* said once; every new shader fails */
    brr_dxc* dxc;
    shader_entry* shaders[BUCKETS];
    pipeline_entry* pipelines[BUCKETS];
    uint32_t npipelines, shader_bytes;
};

brr_pipelines* brr_pipelines_open(SDL_GPUDevice* dev)
{
    brr_pipelines* c = SDL_calloc(1, sizeof *c);
    if (!c) return NULL;
    c->dev = dev;
    c->spirv = (SDL_GetGPUShaderFormats(dev) & SDL_GPU_SHADERFORMAT_SPIRV) != 0;
    return c;
}

/* SDL keeps those that command buffers still use until they complete. */
static void drop_pipelines(brr_pipelines* c)
{
    for (uint32_t i = 0; i < BUCKETS; i++)
        for (pipeline_entry* e; (e = c->pipelines[i]) != NULL;) {
            c->pipelines[i] = e->next;
            if (e->gpu) SDL_ReleaseGPUGraphicsPipeline(c->dev, e->gpu);
            SDL_free(e);
        }
    c->npipelines = 0;
}

/* The pipelines go first: their keys point at the shaders. */
static void drop_all(brr_pipelines* c)
{
    drop_pipelines(c);
    for (uint32_t i = 0; i < BUCKETS; i++)
        for (shader_entry* e; (e = c->shaders[i]) != NULL;) {
            c->shaders[i] = e->next;
            if (e->sh.gpu) SDL_ReleaseGPUShader(c->dev, e->sh.gpu);
            SDL_free(e->canon);
            SDL_free(e);
        }
    c->shader_bytes = 0;
}

void brr_pipelines_trim(brr_pipelines* c)
{
    if (c->shader_bytes >= MAX_SHADER_BYTES) drop_all(c);
    if (c->npipelines >= MAX_PIPELINES) drop_pipelines(c);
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

/* The compiled shader, or NULL with the reason in *why. */
static SDL_GPUShader* compile(brr_pipelines* c, const brr_prog* p, const brr_hlsl_key* key, brr_shader* sh,
                              const char** why)
{
    static const char* const emit_errors[] = {"it uses something no shader can be written for yet", "it is too long",
                                              "out of memory"};
    brr_hlsl h;
    const int e = brr_hlsl_emit(&h, p, key, &brr_hlsl_policy_default);
    if (e) {
        *why = emit_errors[-e - 1];
        return NULL;
    }
    sh->nsampler = h.nsampler;
    sh->nuniform = h.nuniform;
    memcpy(sh->unit, h.unit, sizeof sh->unit);
    SDL_GPUShaderCreateInfo ci;
    SDL_zero(ci);
    ci.entrypoint = "main";
    ci.format = c->spirv ? SDL_GPU_SHADERFORMAT_SPIRV : SDL_GPU_SHADERFORMAT_DXIL;
    ci.stage = p->stage == BRR_VERTEX ? SDL_GPU_SHADERSTAGE_VERTEX : SDL_GPU_SHADERSTAGE_FRAGMENT;
    ci.num_samplers = h.nsampler;
    ci.num_uniform_buffers = h.nuniform;
    void* code = brr_dxc_compile(c->dxc, p->stage, c->spirv, h.text, h.len, &ci.code_size);
    ci.code = code;
    SDL_GPUShader* gpu = code ? SDL_CreateGPUShader(c->dev, &ci) : NULL;
    *why = SDL_GetError();
    SDL_free(code);
    brr_hlsl_free(&h);
    return gpu;
}

const brr_shader* brr_shader_get(brr_pipelines* c, const brr_prog* p, const brr_hlsl_key* key)
{
    brr_hlsl_key k;
    narrow(&k, p, key);
    shader_entry** head = &c->shaders[p->id % BUCKETS];
    for (shader_entry* e = *head; e; e = e->next)
        if (e->id == p->id && e->stage == p->stage && e->ncanon == p->ncanon && !memcmp(&e->key, &k, sizeof k) &&
            !memcmp(e->canon, p->canon, p->ncanon * sizeof *p->canon))
            return &e->sh;

    if (!c->dxc && !c->dxc_failed) {
        c->dxc = brr_dxc_open(BRR_DXC_LIMIT_MS);
        c->dxc_failed = !c->dxc;
        if (!c->dxc) fprintf(stderr, "[brr] nothing can be drawn without the shader compiler: %s\n", SDL_GetError());
    }
    shader_entry* e = SDL_calloc(1, sizeof *e);
    uint32_t* canon = e ? SDL_malloc(p->ncanon * sizeof *canon) : NULL;
    if (!canon) {
        SDL_free(e);
        return NULL;
    }
    memcpy(canon, p->canon, p->ncanon * sizeof *canon);
    c->shader_bytes += p->ncanon * (uint32_t)sizeof *canon + SHADER_BYTES;
    e->id = p->id;
    e->stage = p->stage;
    e->ncanon = p->ncanon;
    e->canon = canon;
    memcpy(&e->key, &k, sizeof k);
    e->sh.inputs = p->inputs;
    if (c->dxc) {
        const char* why;
        e->sh.gpu = compile(c, p, &k, &e->sh, &why);
        if (!e->sh.gpu)
            fprintf(stderr, "[brr] draws with %s program %016llx are skipped: %s\n",
                    p->stage == BRR_VERTEX ? "vertex" : "fragment", (unsigned long long)p->id, why);
    }
    e->next = *head;
    *head = e;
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
    uint64_t h = 0xcbf29ce484222325ull; /* FNV-1a 64 */
    for (size_t i = 0; i < sizeof *key; i++)
        h = (h ^ ((const uint8_t*)key)[i]) * 0x100000001b3ull;
    pipeline_entry** head = &c->pipelines[h % BUCKETS];
    for (pipeline_entry* e = *head; e; e = e->next)
        if (!memcmp(&e->key, key, sizeof *key)) return e->gpu;

    pipeline_entry* e = SDL_calloc(1, sizeof *e);
    if (!e) return NULL;
    c->npipelines++;
    memcpy(&e->key, key, sizeof *key);
    e->gpu = create(c->dev, key);
    if (!e->gpu) fprintf(stderr, "[brr] draws with one pipeline are skipped: %s\n", SDL_GetError());
    e->next = *head;
    *head = e;
    return e->gpu;
}
