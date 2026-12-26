/* SPDX-License-Identifier: MPL-2.0 */
/* Vertex data on the CPU: the RSX's vertex formats to float4, and its primitives to lists of points, lines and
 * triangles, which SDL3's GPU API can draw. Pure C11: no SDL, no guest memory, no static state. */
#ifndef BRR_VERTEX_H
#define BRR_VERTEX_H

#include <stddef.h>
#include <stdint.h>

/* The bytes one element takes, 0 for a type or size that is none. In an INLINE_ARRAY stream, the enabled attributes
 * follow each other in index order, each this long. */
uint32_t brr_vertex_bytes(uint32_t type, uint32_t size);

/* One element of brr_vertex_bytes(type, size) big-endian bytes as float4; components it lacks are (0, 0, 0, 1). */
void brr_vertex_decode(uint32_t type, uint32_t size, const uint8_t* src, float out[4]);

/* A 16-bit float's value. */
float brr_from_half(uint32_t h);

/* Vertices in one primitive of the list that VERTEX_BEGIN_END's `prim` becomes: 1, 2 or 3; 0 when it is none. */
uint32_t brr_prim_corners(uint32_t prim);

/* The list for `n` vertices numbered from `first`: writes at most brr_prim_max(prim, n) numbers to `out` and returns
 * how many. Vertices left over after the last whole primitive are dropped. */
size_t brr_prim_max(uint32_t prim, size_t n);
size_t brr_prim_list(uint32_t prim, uint32_t first, size_t n, uint32_t* out);

#endif /* BRR_VERTEX_H */
