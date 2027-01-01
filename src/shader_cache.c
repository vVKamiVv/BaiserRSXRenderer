/* SPDX-License-Identifier: MPL-2.0 */
#include "shader_cache.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#define MAX_FILE (32u << 20)
enum { HEADER = 16, OK_METADATA = 28 };
#define FNV_OFFSET 0xcbf29ce484222325ull

static uint64_t fnv(uint64_t hash, const uint8_t* bytes, size_t size)
{
    for (size_t i = 0; i < size; i++)
        hash = (hash ^ bytes[i]) * 0x100000001b3ull;
    return hash;
}

/* The policy bytes and status can leave subsequent words unaligned. */
static void put16(uint8_t* dst, uint16_t value)
{
    value = SDL_Swap16LE(value);
    memcpy(dst, &value, sizeof value);
}

static void put32(uint8_t* dst, uint32_t value)
{
    value = SDL_Swap32LE(value);
    memcpy(dst, &value, sizeof value);
}

static uint32_t get32(const uint8_t* src)
{
    uint32_t value;
    memcpy(&value, src, sizeof value);
    return SDL_Swap32LE(value);
}

void brr_cache_key_init(brr_cache_key* key, const char* dir, int spirv, const brr_prog* p, const brr_hlsl_key* k)
{
    SDL_zerop(key);
    if (!dir || !*dir) return;
    const brr_policy* d = &brr_policy_default;
    const uint16_t decoder[] = {
        d->fp_data_slot, d->fp_branch_base, d->fp_cc_select, d->fp_src_prec, d->fp_mask0_all, d->fp_lod_src1,
        d->fp_any_lane, d->fp_loop_signed, d->fp_max_slots, d->vp_cc_rule, d->vp_test_scalar, d->vp_fl_drops,
        d->vp_branch_test, d->vp_any_lane, d->vp_target_bit9, d->vp_target_rel, d->vp_snapshot, d->vp_end_branch,
        d->vp_sca_mov_rep, d->vp_vec_dual, d->vp_vec_mask0_all, d->vp_txl_lod_w, d->vp_txl_out, d->vp_arl_d024
    };
    const brr_hlsl_policy* h = &brr_hlsl_policy_default;
    const uint8_t emitter[] = {
        h->fp_alias, h->fp16_trunc, h->fp_fx_steps, h->fp_sat_first, h->fp_cc_clamped, h->fp_loop_init,
        h->fp_nrm_z, h->vp_mul_zero, h->vp_arl_trunc
    };
    _Static_assert(sizeof decoder == sizeof *d && sizeof emitter == sizeof *h, "check cache policies and version");
    const size_t fixed = 2 + sizeof decoder + sizeof emitter + 3 + sizeof k->tex_dim + 6 + 4;
    if (p->ncanon > (MAX_FILE - HEADER - fixed - 1) / 4) return;
    key->size = fixed + 4u * p->ncanon;
    key->bytes = SDL_malloc(key->size);
    if (!key->bytes) return;
    uint8_t* dst = key->bytes;
    *dst++ = (uint8_t)spirv;
    *dst++ = p->stage;
    for (size_t i = 0; i < SDL_arraysize(decoder); i++, dst += 2)
        put16(dst, decoder[i]);
    memcpy(dst, emitter, sizeof emitter);
    dst += sizeof emitter;
    *dst++ = k->control;
    *dst++ = k->ncolor;
    *dst++ = k->two_side;
    memcpy(dst, k->tex_dim, sizeof k->tex_dim);
    dst += sizeof k->tex_dim;
    put16(dst, k->shadow);
    put16(dst + 2, k->texcoord_2d);
    put16(dst + 4, k->fog_mode);
    put32(dst + 6, p->ncanon);
    dst += 10;
    for (uint32_t i = 0; i < p->ncanon; i++)
        put32(dst + 4u * i, p->canon[i]);

    key->dir = dir;
    const uint64_t hash = fnv(FNV_OFFSET, key->bytes, key->size);
    if (SDL_asprintf(&key->path, "%s/%016llx.brrsc", dir, (unsigned long long)hash) < 0) key->path = NULL;
}

void brr_cache_key_free(brr_cache_key* key)
{
    SDL_free(key->path);
    SDL_free(key->bytes);
}

static uint8_t* read_file(const char* path, size_t* size)
{
    SDL_IOStream* file = SDL_IOFromFile(path, "rb");
    if (!file) return NULL;
    const Sint64 length = SDL_GetIOSize(file);
    uint8_t* data = NULL;
    if (length >= HEADER && length <= MAX_FILE) {
        *size = (size_t)length;
        data = SDL_malloc(*size);
        uint8_t extra;
        if (data && (SDL_ReadIO(file, data, *size) != *size || SDL_ReadIO(file, &extra, 1) != 0 ||
                     SDL_GetIOStatus(file) != SDL_IO_STATUS_EOF)) {
            SDL_free(data);
            data = NULL;
        }
    }
    if (!SDL_CloseIO(file)) {
        SDL_free(data);
        return NULL;
    }
    return data;
}

static brr_cache_status validate(const brr_cache_key* key, const brr_prog* p, brr_hlsl* layout,
                                 uint8_t* data, size_t length, size_t* size)
{
    if (get32(data) != BRR_SHADER_CACHE_MAGIC || get32(data + 4) != BRR_SHADER_CACHE_VERSION) return BRR_CACHE_MISS;
    uint64_t checksum;
    memcpy(&checksum, data + 8, sizeof checksum);
    const uint8_t* body = data + HEADER;
    length -= HEADER;
    if (fnv(FNV_OFFSET, body, length) != SDL_Swap64LE(checksum) || length <= key->size ||
        memcmp(body, key->bytes, key->size)) return BRR_CACHE_MISS;

    const uint8_t status = body[key->size];
    const uint8_t* meta = body + key->size + 1;
    length -= key->size + 1;
    const int result = brr_hlsl_layout(layout, p);
    if (!length && status == BRR_CACHE_HIT_REFUSED && result == BRR_HLSL_REFUSED) return BRR_CACHE_HIT_REFUSED;
    if (!length && status == BRR_CACHE_HIT_TOO_LONG && result == BRR_HLSL_TOO_LONG) return BRR_CACHE_HIT_TOO_LONG;
    if (status != BRR_CACHE_HIT_OK || result != BRR_HLSL_OK || length <= OK_METADATA) return BRR_CACHE_MISS;

    /* The emitter assigns one slot per set bit in ascending order and zeroes the rest. Never index by file data. */
    if (get32(meta) != layout->nsampler || get32(meta + 4) != layout->nuniform ||
        memcmp(meta + 8, layout->unit, sizeof layout->unit)) return BRR_CACHE_MISS;
    length -= OK_METADATA;
    if (get32(meta + 24) != length || (key->bytes[0] && (length & 3u))) return BRR_CACHE_MISS;
    /* SPIR-V needs word alignment. Reuse the aligned file allocation without a second large allocation. */
    memmove(data, meta + OK_METADATA, length);
    *size = length;
    return BRR_CACHE_HIT_OK;
}

brr_cache_status brr_cache_load(const brr_cache_key* key, const brr_prog* p, brr_hlsl* layout,
                                void** code, size_t* size)
{
    *code = NULL;
    *size = 0;
    if (!key->path) return BRR_CACHE_MISS;
    size_t length;
    uint8_t* data = read_file(key->path, &length);
    if (!data) return BRR_CACHE_MISS;
    const brr_cache_status status = validate(key, p, layout, data, length, size);
    if (status == BRR_CACHE_HIT_OK) *code = data;
    else SDL_free(data);
    return status;
}

static FILE* open_temp(const char* path, char** tmp)
{
    static SDL_AtomicInt counter;
#ifdef _WIN32
    const unsigned pid = (unsigned)_getpid();
#else
    const unsigned pid = (unsigned)getpid();
#endif
    for (int attempt = 0; attempt < 8; attempt++) {
        const unsigned id = (unsigned)SDL_AddAtomicInt(&counter, 1);
        if (SDL_asprintf(tmp, "%s.tmp.%u.%u", path, pid, id) < 0) return NULL;
        /* Exclusive creation also protects against another process choosing the same name. */
#ifdef _WIN32
        wchar_t* wide = (wchar_t*)SDL_iconv_string("UTF-16LE", "UTF-8", *tmp, strlen(*tmp) + 1);
        FILE* file = wide ? _wfopen(wide, L"wbx") : NULL;
        SDL_free(wide);
#else
        FILE* file = fopen(*tmp, "wbx");
#endif
        if (file) return file;
        SDL_free(*tmp);
    }
    return NULL;
}

void brr_cache_store(const brr_cache_key* key, brr_cache_status status, const brr_hlsl* layout,
                     const void* code, size_t size)
{
    if (!key->path) return;
    uint8_t meta[1 + OK_METADATA];
    meta[0] = (uint8_t)status;
    size_t count = 1;
    if (status == BRR_CACHE_HIT_OK) {
        if (!code || !size) return;
        count = sizeof meta;
        put32(meta + 1, layout->nsampler);
        put32(meta + 5, layout->nuniform);
        memcpy(meta + 9, layout->unit, sizeof layout->unit);
    } else if (size || (status != BRR_CACHE_HIT_REFUSED && status != BRR_CACHE_HIT_TOO_LONG)) {
        return;
    }
    if (key->size > MAX_FILE - HEADER - count || size > MAX_FILE - HEADER - count - key->size) return;
    if (size) put32(meta + 25, (uint32_t)size);

    uint8_t header[HEADER];
    put32(header, BRR_SHADER_CACHE_MAGIC);
    put32(header + 4, BRR_SHADER_CACHE_VERSION);
    uint64_t hash = fnv(FNV_OFFSET, key->bytes, key->size);
    hash = fnv(hash, meta, count);
    hash = SDL_Swap64LE(fnv(hash, code, size));
    memcpy(header + 8, &hash, sizeof hash);

    if (!SDL_CreateDirectory(key->dir)) return;
    char* tmp;
    FILE* file = open_temp(key->path, &tmp);
    if (!file) return;
    const int written = fwrite(header, 1, HEADER, file) == HEADER &&
                        fwrite(key->bytes, 1, key->size, file) == key->size &&
                        fwrite(meta, 1, count, file) == count && (!size || fwrite(code, 1, size, file) == size);
    if (fclose(file) != 0 || !written || !SDL_RenamePath(tmp, key->path)) SDL_RemovePath(tmp);
    SDL_free(tmp);
}
