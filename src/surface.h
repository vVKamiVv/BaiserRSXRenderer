/* SPDX-License-Identifier: MPL-2.0 */
/*
 * RSX colour and depth surface formats: how each one sits in guest memory, the SDL3 texture format that holds it,
 * and the conversions between the two. Internal to the renderer.
 *
 * In guest memory a pixel is one big-endian word (8, 16 or 32 bits), or several for the float formats, one per
 * component: R5G6B5 is a big-endian u16, A8R8G8B8 the big-endian u32 0xAARRGGBB, W16Z16Y16X16 four big-endian
 * halves in the order X, Y, Z, W. The host texture holds the same bits with each word's bytes reversed, so a
 * conversion is a byte swap per word. The X formats write their unused bits as 0 (Z) or 1 (O). Evidence: the
 * byte swaps and channel order that RPCS3 applies to each surface format when it moves one to or from guest memory
 * (rpcs3/Emu/RSX/GL/GLRenderTargets.cpp and GLTexture.cpp), used for the facts only.
 *
 * A depth pixel is one big-endian word too: Z16 a u16 of depth, Z24S8 a u32 of depth in bits 31-8 and stencil in
 * bits 7-0. CONTROL0 bit 12 makes the depth a float: E4M12 with bias 16 for Z16, E8M16 (the fp32 bits shifted right
 * by 7) for Z24S8. These layouts and encodings were recorded on a PS3 (RPCS3 issue #19726); CONTROL0's bit comes
 * from RPCS3 (rpcs3/Emu/RSX/rsx_decode.h).
 */
#ifndef BRR_SURFACE_H
#define BRR_SURFACE_H

#include <SDL3/SDL.h>
#include <stddef.h>
#include <stdint.h>

typedef struct brr_surface_format {
    uint32_t rsx;               /* SURFACE_FORMAT bits 0-4 (CELL_GCM_SURFACE_*) */
    SDL_GPUTextureFormat sdl;
    uint8_t bpp;                /* bytes per pixel in guest memory; for a colour format also on the host */
    uint8_t swap;               /* the word size whose bytes are reversed: 1, 2 or 4 */
    uint8_t x_and, x_or;        /* applied to each pixel's first byte in guest memory on write-back */
    uint8_t clears;             /* CLEAR_SURFACE is done for it */
    /* 0 for a colour format; for a depth format, its write-back mode + 1 (src/shaders/pack.frag.hlsl): 1 Z16,
     * 2 Z24S8, 3 16-bit float, 4 24-bit float */
    uint8_t zeta;
    uint8_t stencil; /* stencil in each word's low byte */
} brr_surface_format;

/* The format for a SURFACE_FORMAT colour value, or NULL for one not done yet (G8B8) or not a format. */
const brr_surface_format* brr_color_format(uint32_t rsx);

/* The format for SURFACE_FORMAT's depth field (1 Z16, 2 Z24S8) and CONTROL0's float bit, held in D24S8 or, with
 * `no_d24s8`, in D32S8; NULL for any other depth field. */
const brr_surface_format* brr_zeta_format(uint32_t depth, int is_float, int no_d24s8);

/* A depth pixel's depth bits (16 or 24 of them) as the value the host texture holds. The host holds unorm depth as
 * d / (2^n - 1) and 16-bit float depth exactly. 24-bit float depth reaches 2^128 and infinity, past the host's limit
 * of 1, so the host holds the float with bits (d << 5) + 0x00800000: in order, never a denormal a GPU could flush,
 * and below 2^-62, so all 2^24 values come back exact. */
float brr_depth_to_host(const brr_surface_format* f, uint32_t depth);

/* `pixels` pixels between the guest-memory and host layouts. */
void brr_mem_to_host(const brr_surface_format* f, const uint8_t* mem, uint8_t* host, uint32_t pixels);
void brr_host_to_mem(const brr_surface_format* f, const uint8_t* host, uint8_t* mem, uint32_t pixels);

/* COLOR_CLEAR_VALUE as a colour for the host texture. CLEAR_SURFACE writes the value's bits as one pixel of the
 * surface's format, the low 16 bits for a 16-bit format: Mesa's nv30 driver packs the clear colour in the surface's
 * own format (src/gallium/drivers/nouveau/nv30/nv30_clear.c, pack_rgba). Only for formats with `clears` set. */
SDL_FColor brr_clear_value(const brr_surface_format* f, uint32_t raw);

/* A swizzled 2^lw x 2^lh surface (SURFACE_FORMAT type 2) holds its pixels in one run, pixel (x, y) at an index that
 * takes one bit of x, then one of y, while each has bits left, so the larger dimension's last bits follow in order:
 * the Morton order of Mesa's nv30 driver (src/gallium/drivers/nouveau/nv30/nv30_transfer.c, swizzle2d_ptr), also in
 * RPCS3 (rpcs3/Emu/RSX/Common/TextureUtils.cpp). The masks are the index bits that hold x and those that hold y, so
 * the index is brr_deposit(x, mx) | brr_deposit(y, my). lw and lh are at most 13. */
void brr_swizzle_masks(uint32_t lw, uint32_t lh, uint32_t* mx, uint32_t* my);

/* The low bits of `v` spread over the set bits of `mask`, lowest first; brr_extract takes them back. */
uint32_t brr_deposit(uint32_t v, uint32_t mask);
uint32_t brr_extract(uint32_t i, uint32_t mask);

/* A 64-bit hash of guest bytes, to see whether memory changed since the renderer last looked. */
uint64_t brr_hash(const uint8_t* p, size_t n);

#endif /* BRR_SURFACE_H */
