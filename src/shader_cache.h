/* SPDX-License-Identifier: MPL-2.0 */
#ifndef BRR_SHADER_CACHE_H
#define BRR_SHADER_CACHE_H

#include "hlsl.h"

#define BRR_SHADER_CACHE_MAGIC 0x43535242u /* BRSC */
/* Bump for emitter or resource binding changes, DXC flags, profiles or upgrades, changes to the
 * brr_policy or brr_hlsl_policy layout, or a new file format. */
#define BRR_SHADER_CACHE_VERSION 1u

typedef enum brr_cache_status {
    BRR_CACHE_MISS = 0,
    BRR_CACHE_HIT_OK = 1,
    BRR_CACHE_HIT_REFUSED = 2,
    BRR_CACHE_HIT_TOO_LONG = 3
} brr_cache_status;

typedef struct brr_cache_key {
    const char* dir;
    char* path;
    uint8_t* bytes;
    size_t size;
} brr_cache_key;

/* Use the same narrowed draw state as the in-memory lookup. A disabled cache always misses. */
void brr_cache_key_init(brr_cache_key* key, const char* dir, int spirv, const brr_prog* p, const brr_hlsl_key* k);
void brr_cache_key_free(brr_cache_key* key);

/* Only an OK hit returns bytecode. Release it with SDL_free. */
brr_cache_status brr_cache_load(const brr_cache_key* key, const brr_prog* p, brr_hlsl* layout,
                                void** code, size_t* size);
void brr_cache_store(const brr_cache_key* key, brr_cache_status status, const brr_hlsl* layout,
                     const void* code, size_t size);

#endif /* BRR_SHADER_CACHE_H */
