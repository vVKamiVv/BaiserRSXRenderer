/* SPDX-License-Identifier: MPL-2.0 */
/*
 * RSX colour-surface formats: how each one sits in guest memory, the SDL3 texture format that holds it, and the
 * conversions between the two. Internal to the renderer.
 *
 * In guest memory a pixel is one big-endian word (16 or 32 bits), or several for the float formats, one per
 * component: R5G6B5 is a big-endian u16, A8R8G8B8 the big-endian u32 0xAARRGGBB, W16Z16Y16X16 four big-endian
 * halves in the order X, Y, Z, W. The host texture holds the same bits with each word's bytes reversed, so a
 * conversion is a byte swap per word. The X formats write their unused bits as 0 (Z) or 1 (O). Evidence: the
 * byte swaps and channel order that RPCS3 applies to each surface format when it moves one to or from guest memory
 * (rpcs3/Emu/RSX/GL/GLRenderTargets.cpp and GLTexture.cpp), used for the facts only.
 */
#ifndef BRR_SURFACE_H
#define BRR_SURFACE_H

#include <SDL3/SDL.h>
#include <stddef.h>
#include <stdint.h>

typedef struct brr_surface_format {
    uint32_t rsx;               /* SURFACE_FORMAT bits 0-4 (CELL_GCM_SURFACE_*) */
    SDL_GPUTextureFormat sdl;
    uint8_t bpp;                /* bytes per pixel, the same in guest memory and on the host */
    uint8_t swap;               /* the word size whose bytes are reversed: 1, 2 or 4 */
    uint8_t x_and, x_or;        /* applied to each pixel's first byte in guest memory on write-back */
    uint8_t clears;             /* CLEAR_SURFACE is done for it */
} brr_surface_format;

/* The format for a SURFACE_FORMAT colour value, or NULL for one not done yet (G8B8) or not a format. */
const brr_surface_format* brr_color_format(uint32_t rsx);

/* `pixels` pixels between the guest-memory and host layouts. */
void brr_mem_to_host(const brr_surface_format* f, const uint8_t* mem, uint8_t* host, uint32_t pixels);
void brr_host_to_mem(const brr_surface_format* f, const uint8_t* host, uint8_t* mem, uint32_t pixels);

/* COLOR_CLEAR_VALUE as a colour for the host texture. CLEAR_SURFACE writes the value's bits as one pixel of the
 * surface's format, the low 16 bits for a 16-bit format: Mesa's nv30 driver packs the clear colour in the surface's
 * own format (src/gallium/drivers/nouveau/nv30/nv30_clear.c, pack_rgba). Only for formats with `clears` set. */
SDL_FColor brr_clear_value(const brr_surface_format* f, uint32_t raw);

/* A 64-bit hash of guest bytes, to see whether memory changed since the renderer last looked. */
uint64_t brr_hash(const uint8_t* p, size_t n);

#endif /* BRR_SURFACE_H */
