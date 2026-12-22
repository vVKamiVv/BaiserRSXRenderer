/* SPDX-License-Identifier: MPL-2.0 */
/* The DirectX Shader Compiler, loaded at run time: HLSL to DXIL or SPIR-V in the forms SDL's GPU API takes. */
#ifndef BRR_DXC_H
#define BRR_DXC_H

#include <stddef.h>

typedef struct brr_dxc brr_dxc;

/* One compiler; each thread needs its own. The library is dxcompiler.dll beside the program and nowhere else, so a DLL
 * planted in the working directory or on PATH is never run. NULL with SDL_GetError when it cannot be loaded. */
brr_dxc* brr_dxc_open(void);
void brr_dxc_close(brr_dxc* d);
/* Entry point "main", shader model 6.0. `stage` is BRR_VERTEX or BRR_FRAGMENT; `spirv` picks SPIR-V over DXIL. Returns
 * *size bytes to SDL_free, or NULL with the compiler's messages in SDL_GetError. shortcut: it cannot be cancelled, and
 * the worst programs of BRR_HLSL_MAX_INS take a quarter of an hour and up to 800 MiB, as DXIL or SPIR-V; bound its
 * time, for example with a child process, before a game's programs reach it. */
void* brr_dxc_compile(brr_dxc* d, int stage, int spirv, const char* hlsl, size_t len, size_t* size);

#endif /* BRR_DXC_H */
