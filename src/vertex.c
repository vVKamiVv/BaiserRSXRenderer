/* SPDX-License-Identifier: MPL-2.0 */
#include "vertex.h"

#include <string.h>

/* VERTEX_DATA_ARRAY_FORMAT bits 0-2 (NV30_3D_VTXFMT_TYPE in Mesa's nv30-40_3d.xml.h, which lacks 6). What 0 is, is not
 * settled: bytes in the order B, G, R, A there, bytes from 0 to 255 in RPCS3 (gcm_enums.h), no array in ps3recomp. */
enum { VT_SNORM16 = 1, VT_FLOAT, VT_HALF, VT_UNORM8, VT_SINT16, VT_CMP32, VT_UINT8 };

/* VERTEX_BEGIN_END values (NV30_3D_VERTEX_BEGIN_END in the same file). */
enum { POINTS = 1, LINES, LINE_LOOP, LINE_STRIP, TRIANGLES, TRIANGLE_STRIP, TRIANGLE_FAN, QUADS, QUAD_STRIP, POLYGON };

uint32_t brr_vertex_bytes(uint32_t type, uint32_t size)
{
    if (size < 1 || size > 4) return 0;
    const uint32_t padded = size == 3 ? 4 : size;
    switch (type) {
    case VT_FLOAT: return 4 * size;
    case VT_SNORM16:
    case VT_HALF:
    case VT_SINT16: return 2 * padded;
    case VT_UNORM8:
    case VT_UINT8: return padded;
    case VT_CMP32: return 4;
    default: return 0;
    }
}

static float from_bits(uint32_t bits)
{
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

float brr_from_half(uint32_t h)
{
    const uint32_t sign = (h & 0x8000u) << 16, e = (h >> 10) & 31u, m = h & 0x3FFu;
    if (e == 31) return from_bits(sign | 0x7F800000u | m << 13);
    if (e) return from_bits(sign | (e + 112u) << 23 | m << 13);
    const float f = (float)m / 16777216.0f; /* denormal: m * 2^-24 */
    return sign ? -f : f;
}

/* `bits` low bits of v as a signed number */
static float sext(uint32_t v, uint32_t bits)
{
    const uint32_t top = 1u << (bits - 1);
    return (float)((int32_t)((v & (2 * top - 1)) ^ top) - (int32_t)top);
}

void brr_vertex_decode(uint32_t type, uint32_t size, const uint8_t* src, float out[4])
{
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    if (!brr_vertex_bytes(type, size)) return;
    if (type == VT_CMP32) {
        /* x, y and z in 11, 11 and 10 bits from the low end. */
        const uint32_t w = (uint32_t)src[0] << 24 | (uint32_t)src[1] << 16 | (uint32_t)src[2] << 8 | src[3];
        out[0] = sext(w, 11) * 32.0f / 32767.0f;
        out[1] = sext(w >> 11, 11) * 32.0f / 32767.0f;
        out[2] = sext(w >> 22, 10) * 64.0f / 32767.0f;
        return;
    }
    for (uint32_t i = 0; i < size; i++) {
        const uint8_t* p = src + i * (brr_vertex_bytes(type, 4) / 4);
        const uint32_t u16 = (uint32_t)p[0] << 8 | (type == VT_UNORM8 || type == VT_UINT8 ? 0u : p[1]);
        switch (type) {
        case VT_FLOAT: out[i] = from_bits(u16 << 16 | (uint32_t)p[2] << 8 | p[3]); break;
        case VT_HALF: out[i] = brr_from_half(u16); break;
        case VT_SINT16: out[i] = sext(u16, 16); break;
        /* (2x + 1) / 65535, OpenGL 2.1's rule: envytools' tests on hardware found it in the NV10 and NV20
         * (nvhw/pgraph_idx.c, pgraph_idx_nshort_to_float), and RPCS3 uses it for the RSX. */
        case VT_SNORM16: out[i] = (2.0f * sext(u16, 16) + 1.0f) / 65535.0f; break;
        case VT_UNORM8: out[i] = (float)p[0] / 255.0f; break;
        default: out[i] = (float)p[0]; break;
        }
    }
}

uint32_t brr_prim_corners(uint32_t prim)
{
    if (prim == POINTS) return 1;
    if (prim >= LINES && prim <= LINE_STRIP) return 2;
    return prim >= TRIANGLES && prim <= POLYGON ? 3 : 0;
}

size_t brr_prim_max(uint32_t prim, size_t n)
{
    /* A strip or fan adds at most one primitive a vertex; the others at most that. */
    return n * brr_prim_corners(prim);
}

size_t brr_prim_list(uint32_t prim, uint32_t first, size_t n, uint32_t* out)
{
    size_t k = 0;
#define V(i) out[k++] = first + (uint32_t)(i)
    switch (prim) {
    case POINTS:
        for (size_t i = 0; i < n; i++) V(i);
        break;
    case LINES:
        for (size_t i = 0; i < n / 2 * 2; i++) V(i);
        break;
    case LINE_LOOP:
    case LINE_STRIP:
        for (size_t i = 1; i < n; i++) {
            V(i - 1);
            V(i);
        }
        if (prim == LINE_LOOP && n > 2) {
            V(n - 1);
            V(0);
        }
        break;
    case TRIANGLES:
        for (size_t i = 0; i < n / 3 * 3; i++) V(i);
        break;
    case TRIANGLE_STRIP: /* every second triangle swaps two corners, so all wind the same way */
        for (size_t i = 2; i < n; i++) {
            V(i - 2 + (i & 1));
            V(i - 1 - (i & 1));
            V(i);
        }
        break;
    case TRIANGLE_FAN:
    case POLYGON:
        for (size_t i = 2; i < n; i++) {
            V(0);
            V(i - 1);
            V(i);
        }
        break;
    case QUADS:
        for (size_t i = 3; i < n; i += 4) {
            V(i - 3);
            V(i - 2);
            V(i - 1);
            V(i - 3);
            V(i - 1);
            V(i);
        }
        break;
    case QUAD_STRIP: /* the corners in order around the quad: 0, 1, 3, 2 */
        for (size_t i = 3; i < n; i += 2) {
            V(i - 3);
            V(i - 2);
            V(i);
            V(i - 3);
            V(i);
            V(i - 1);
        }
        break;
    default:
        break;
    }
#undef V
    return k;
}
