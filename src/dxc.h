/* SPDX-License-Identifier: MPL-2.0 */
/* DXC, the DirectX Shader Compiler: HLSL to DXIL or SPIR-V in the forms SDL's GPU API takes. It runs in a helper
 * program, brr_shader_compiler, so that a compile can be stopped and a crash in DXC does not end the game. */
#ifndef BRR_DXC_H
#define BRR_DXC_H

#include <stddef.h>
#include <stdint.h>

typedef struct brr_dxc brr_dxc;

/* The renderer's limit for one compile. A program of 512 instructions that each test a condition, one in five sampling
 * a texture, took 8 s; programs built to be slow took a quarter of an hour. */
#define BRR_DXC_LIMIT_MS 30000

/* One helper program; each thread needs its own. The helper and dxcompiler.dll must be beside the running program and
 * are looked for nowhere else, so a file planted in the working directory or on PATH is never run. limit_ms is the most
 * time for one compile. NULL with SDL_GetError when the helper can't be started or can't load DXC. */
brr_dxc* brr_dxc_open(uint32_t limit_ms);
void brr_dxc_close(brr_dxc* d);
/* Entry point "main", shader model 6.0. `stage` is BRR_VERTEX or BRR_FRAGMENT; `spirv` picks SPIR-V over DXIL. Returns
 * *size bytes to SDL_free, or NULL with the reason in SDL_GetError: DXC's messages, the time limit or a crash. The next
 * compile works again after any of them. After the time limit or a crash it first starts the helper again, which takes
 * milliseconds as a rule but may take 30 s more. */
void* brr_dxc_compile(brr_dxc* d, int stage, int spirv, const char* hlsl, size_t len, size_t* size);

#endif /* BRR_DXC_H */
