/* SPDX-License-Identifier: MPL-2.0 */
#include "surface.h"

#include <math.h>
#include <string.h>

/* RPCS3 keeps the X bits of the X formats at 0 for the Z variants and 1 for the O variants ("Prefix o = 1, z = 0",
 * rpcs3/Emu/RSX/GL/GLRenderTargets.cpp); the names come from NVIDIA's NV30 surface formats. */
static const brr_surface_format k_formats[] = {
    {1, SDL_GPU_TEXTUREFORMAT_B5G5R5A1_UNORM, 2, 2, 0x7F, 0x00, 1, 0, 0},     /* X1R5G5B5_Z1R5G5B5 */
    {2, SDL_GPU_TEXTUREFORMAT_B5G5R5A1_UNORM, 2, 2, 0x7F, 0x80, 1, 0, 0},     /* X1R5G5B5_O1R5G5B5 */
    {3, SDL_GPU_TEXTUREFORMAT_B5G6R5_UNORM, 2, 2, 0xFF, 0x00, 1, 0, 0},       /* R5G6B5 */
    {4, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, 4, 4, 0x00, 0x00, 1, 0, 0},     /* X8R8G8B8_Z8R8G8B8 */
    {5, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, 4, 4, 0x00, 0xFF, 1, 0, 0},     /* X8R8G8B8_O8R8G8B8 */
    {8, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, 4, 4, 0xFF, 0x00, 1, 0, 0},     /* A8R8G8B8 */
    {9, SDL_GPU_TEXTUREFORMAT_R8_UNORM, 1, 1, 0xFF, 0x00, 1, 0, 0},           /* B8 */
    {11, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 8, 2, 0xFF, 0x00, 0, 0, 0}, /* F_W16Z16Y16X16 */
    {12, SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT, 16, 4, 0xFF, 0x00, 0, 0, 0}, /* F_W32Z32Y32X32 */
    {13, SDL_GPU_TEXTUREFORMAT_R32_FLOAT, 4, 4, 0xFF, 0x00, 1, 0, 0},         /* F_X32 */
    {14, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, 4, 4, 0x00, 0x00, 1, 0, 0},    /* X8B8G8R8_Z8B8G8R8 */
    {15, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, 4, 4, 0x00, 0xFF, 1, 0, 0},    /* X8B8G8R8_O8B8G8R8 */
    {16, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, 4, 4, 0xFF, 0x00, 1, 0, 0},    /* A8B8G8R8 */
};

static const brr_surface_format k_zeta[] = {
    {0, SDL_GPU_TEXTUREFORMAT_D16_UNORM, 2, 2, 0xFF, 0x00, 1, 1, 0},         /* Z16 */
    {0, SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT, 4, 4, 0xFF, 0x00, 1, 2, 1}, /* Z24S8 */
    {0, SDL_GPU_TEXTUREFORMAT_D32_FLOAT, 2, 2, 0xFF, 0x00, 1, 3, 0},         /* Z16, float */
    {0, SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT, 4, 4, 0xFF, 0x00, 1, 4, 1}, /* Z24S8, float */
    {0, SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT, 4, 4, 0xFF, 0x00, 1, 2, 1}, /* Z24S8 without D24S8 */
};

const brr_surface_format* brr_zeta_format(uint32_t depth, int is_float, int no_d24s8)
{
    if (depth != 1 && depth != 2) return NULL;
    if (is_float) return &k_zeta[depth == 1 ? 2 : 3];
    return depth == 1 ? &k_zeta[0] : &k_zeta[no_d24s8 ? 4 : 1];
}

float brr_depth_to_host(const brr_surface_format* f, uint32_t depth)
{
    switch (f->zeta) {
    case 1:
        return (float)(depth / 65535.0);
    case 2:
        return (float)(depth / 16777215.0);
    case 3: { /* 2^(E-16) * (1 + M/4096), and M * 2^-27 for E = 0 */
        const uint32_t e = (depth >> 12) & 15u, m = depth & 0xFFFu;
        return ldexpf((float)(m + (e ? 4096u : 0u)), (e ? (int)e : 1) - 28);
    }
    default: { /* 24-bit float depth */
        const uint32_t bits = (depth << 5) + 0x00800000u;
        float z;
        memcpy(&z, &bits, 4);
        return z;
    }
    }
}

const brr_surface_format* brr_color_format(uint32_t rsx)
{
    for (size_t i = 0; i < SDL_arraysize(k_formats); i++)
        if (k_formats[i].rsx == rsx) return &k_formats[i];
    return NULL;
}

static void swap_words(uint32_t swap, const uint8_t* src, uint8_t* dst, size_t bytes)
{
    if (swap == 1) {
        memcpy(dst, src, bytes);
    } else if (swap == 2) {
        for (size_t i = 0; i < bytes; i += 2) {
            const uint8_t a = src[i];
            dst[i] = src[i + 1];
            dst[i + 1] = a;
        }
    } else {
        for (size_t i = 0; i < bytes; i += 4) {
            const uint8_t a = src[i], b = src[i + 1];
            dst[i] = src[i + 3];
            dst[i + 1] = src[i + 2];
            dst[i + 2] = b;
            dst[i + 3] = a;
        }
    }
}

void brr_mem_to_host(const brr_surface_format* f, const uint8_t* mem, uint8_t* host, uint32_t pixels)
{
    swap_words(f->swap, mem, host, (size_t)pixels * f->bpp);
}

void brr_host_to_mem(const brr_surface_format* f, const uint8_t* host, uint8_t* mem, uint32_t pixels)
{
    swap_words(f->swap, host, mem, (size_t)pixels * f->bpp);
    if (f->x_and == 0xFF && !f->x_or) return;
    for (uint32_t i = 0; i < pixels; i++) {
        uint8_t* p = mem + (size_t)i * f->bpp;
        *p = (uint8_t)((*p & f->x_and) | f->x_or);
    }
}

static float unorm(uint32_t v, uint32_t max) { return (float)v / (float)max; }

SDL_FColor brr_clear_value(const brr_surface_format* f, uint32_t raw)
{
    SDL_FColor c = {0.0f, 0.0f, 0.0f, 1.0f};
    switch (f->rsx) {
    case 1:
    case 2:
        c.r = unorm((raw >> 10) & 31u, 31u);
        c.g = unorm((raw >> 5) & 31u, 31u);
        c.b = unorm(raw & 31u, 31u);
        c.a = unorm((raw >> 15) & 1u, 1u);
        break;
    case 3:
        c.r = unorm((raw >> 11) & 31u, 31u);
        c.g = unorm((raw >> 5) & 63u, 63u);
        c.b = unorm(raw & 31u, 31u);
        break;
    case 4:
    case 5:
    case 8: /* host B8G8R8A8: the word 0xAARRGGBB */
        c.a = unorm(raw >> 24, 255u);
        c.r = unorm((raw >> 16) & 0xFFu, 255u);
        c.g = unorm((raw >> 8) & 0xFFu, 255u);
        c.b = unorm(raw & 0xFFu, 255u);
        break;
    case 9:
        c.r = unorm(raw & 0xFFu, 255u);
        break;
    case 13:
        memcpy(&c.r, &raw, 4);
        break;
    default: /* 14-16, host R8G8B8A8: the word 0xAABBGGRR */
        c.a = unorm(raw >> 24, 255u);
        c.b = unorm((raw >> 16) & 0xFFu, 255u);
        c.g = unorm((raw >> 8) & 0xFFu, 255u);
        c.r = unorm(raw & 0xFFu, 255u);
        break;
    }
    return c;
}

void brr_swizzle_masks(uint32_t lw, uint32_t lh, uint32_t* mx, uint32_t* my)
{
    uint32_t x = 0, y = 0, bit = 0;
    for (uint32_t b = 0; b < 13; b++) {
        if (b < lw) x |= 1u << bit++;
        if (b < lh) y |= 1u << bit++;
    }
    *mx = x;
    *my = y;
}

uint32_t brr_deposit(uint32_t v, uint32_t mask)
{
    uint32_t out = 0;
    for (uint32_t b = 1; mask; b <<= 1, mask &= mask - 1)
        if (v & b) out |= mask & (0u - mask);
    return out;
}

uint32_t brr_extract(uint32_t i, uint32_t mask)
{
    uint32_t out = 0;
    for (uint32_t b = 1; mask; b <<= 1, mask &= mask - 1)
        if (i & mask & (0u - mask)) out |= b;
    return out;
}

uint64_t brr_hash(const uint8_t* p, size_t n)
{
    uint64_t h = 0x9E3779B97F4A7C15ull ^ (uint64_t)n;
    for (; n >= 8; p += 8, n -= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        h = (h ^ w) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 32;
    }
    for (; n; p++, n--) h = (h ^ *p) * 0x100000001B3ull;
    h ^= h >> 29;
    h *= 0xC4CEB9FE1A85EC53ull;
    return h ^ (h >> 32);
}
