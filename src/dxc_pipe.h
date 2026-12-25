/* SPDX-License-Identifier: MPL-2.0 */
/* What brr_dxc (dxc.c) and its helper program (shader_compiler.c) send each other over the helper's stdin and stdout.
 * Both come from the same build, so the structs go over as they are in memory. */
#ifndef BRR_DXC_PIPE_H
#define BRR_DXC_PIPE_H

#include <stdint.h>

#ifdef _WIN32
#define BRR_DXC_HELPER "brr_shader_compiler.exe"
#else
#define BRR_DXC_HELPER "brr_shader_compiler"
#endif

#define BRR_DXC_MAX_BYTES (64u << 20) /* the most that may follow a request or a reply; more is an error */

typedef struct brr_dxc_request {
    uint32_t stage; /* BRR_VERTEX or BRR_FRAGMENT */
    uint32_t spirv;
    uint64_t size; /* bytes of HLSL that follow */
} brr_dxc_request;

/* One comes for each request, and one before the first request to say whether DXC was loaded. */
typedef struct brr_dxc_reply {
    uint32_t ok;
    uint32_t size; /* bytes that follow: the shader if ok, or else an error text */
} brr_dxc_reply;

#endif /* BRR_DXC_PIPE_H */
