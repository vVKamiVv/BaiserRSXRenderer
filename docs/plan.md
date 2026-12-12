# Plan

This plan lists what BaiserRSXRenderer is meant to fix in ps3recomp's graphics, how it is to be built, and in what
order. File references are to ps3recomp at `e85647a` (2026-11-22), under `libs/video/` unless a path says otherwise.

## What ps3recomp's renderers lack

ps3recomp walks the game's command buffer on a thread of its own (`cellGcmSys.c:2447`). The walk feeds one of three
separate draw paths:

- **D3D12 (`rsx_d3d12_backend.c`):** the default on Windows. It uploads only a texture's first mip level and has no
  polygon offset, depth bounds, user clip planes or point size. It waits for the GPU to finish at every flip.
- **Live draw (`rsx_live_draw.c`):** a second D3D12 engine, off unless the `RSX_LIVE_DRAW` environment variable turns it on.
- **The register-file draw engine (`rsx_draw_engine.c`):** used by the Vulkan and Metal backends.

The table lists gaps in the register-file draw engine and in code that more than one path uses (the FIFO walk in
`cellGcmSys.c`, the fragment-program translator, the texture decoder):

| Gap | Where | What it breaks |
|---|---|---|
| Shaders are translated to SPIR-V on the command-buffer thread, 20-150 ms each | `rsx_shader_spirv.cpp:17-18` | Stutter the first time each shader is used, such as on entering a new area |
| Render targets are written back to the PS3's memory only when an RSX 2D transfer reads them or a draw samples one as a texture in another format | `rsx_draw_engine.c:1096`, `:1760`, `:1811` | Effects the SPUs (the Cell's co-processors) compute from a rendered image, such as post-processing and lighting, read stale bytes |
| Occlusion queries always answer "visible" | `cellGcmSys.c:2383` | Lens flares, fades, and the culling a game does from query results |
| Most render-target formats become RGBA8 | `rsx_draw_engine.c:700-708` | Precision and blending of 16-bit (R5G6B5, X1R5G5B5) and single-channel (B8) targets |
| Textures: some formats are not decoded; no LOD bias and no anisotropic filtering; changes are found by hashing a sample of each texture's bytes, so a small write can go unseen for up to 8 frames | `rsx_texture_layout.c:61-96`, `rsx_draw_engine.c:1880`, `:1462-1497` | Missing or stale textures |
| The fragment-program instructions LIT, DST, DP2A, RFL, TEXBEM and CAL/RET are not translated | `rsx_fp_decompiler.c:907-909`, `:1111-1119` | Missing effects in the programs that use them |
| Every vertex is decoded on the CPU, for every draw | `rsx_draw_engine.c:2760-2850` | CPU time per draw |
| ps3recomp's host test scenes check only the centre pixel of the frame | `runtime/host/host_posix.c:1692-1700` | Regressions elsewhere in the frame go unseen |

Project Pyrrhus (Killzone 2) fixes several of these on the live-draw path, in its own patches under `port/patches/`:
occlusion queries, write-back of the targets the SPUs read, a pipeline cache loaded at start-up, and 2x internal
resolution. Its notes also record a correction. Patch 6008 wrote back a target in RSX local memory, on the belief
that Killzone 2's SPU post-processing read it. A later check found that the SPUs read only targets in main memory, so
that write-back fed no reader and cost about 60 ms a frame. It is now off by default (`port/kz2/main.cpp:1163-1170`),
and patch 6115 writes back the main-memory targets at each sync point instead. Write-back therefore has to follow
what is actually read, target by target.

## How it is built

- **SDL3's GPU API:** one backend covers Direct3D 12, Vulkan and Metal. Features the SDL3 API lacks are emulated:
  - logic ops, by reading a copy of the target in the fragment shader;
  - depth bounds, by a test in the fragment shader;
  - separate stencil masks per face, by drawing front and back faces as two draws;
  - point sizes on Direct3D 12, by drawing points as quads;
  - occlusion counts, by a counter that the fragment shader increments.
- **The window, present, post-processing, pipeline warm-up list and texture packs** work the same way as in
  BaiserPortableRenderer.
- **A small interface to ps3recomp.** It has to fit both ps3recomp versions in use: the one PSRecomp-AutoToolkits
  pins (`e85647a`, v0.20.0) and the one Project Pyrrhus pins (`4e8f3ca`, v0.18.0, plus its patches). A port adds the
  renderer with one patch to ps3recomp and a switch in its `main.cpp`.

## Order of the work

1. **Skeleton.** The library, the SDL3 device, the window and present. The hook into ps3recomp's command-buffer walk.
   Clears and flips. Golden-image tests of ps3recomp's synthetic host scenes, replacing the single centre-pixel check.
2. **Render targets.** Tracked by memory range, kept in their own formats (one colour format for all targets of an MRT
   set, as the RSX's single surface-format register has it), with the depth formats. Written back to the PS3's memory when the CPU, an SPU or a DMA
   transfer reads them, and only then.
3. **Programs.** The vertex and fragment programs are translated off the command-buffer thread, with a fallback until
   they are ready. A disk cache of translated programs, and a per-game list of the pipelines to build at start-up.
4. **Textures.** Every format, swizzled and tiled layouts, LOD bias and anisotropic filtering. Changes are found by
   tracking writes to texture memory, not by hashing.
5. **Vertex data** is read in the vertex shader instead of on the CPU.
6. **Occlusion queries** and conditional rendering.
7. **Enhancements.** Internal resolution, MSAA, texture packs.

After each step, Killzone 2's scenes in Project Pyrrhus are compared with ps3recomp's live-draw renderer and with
RPCS3.

## Open questions

- Use ps3recomp's vertex- and fragment-program translators (MIT), or write new ones?
- Compile shaders for Direct3D 12 at run time with DXC, or convert them from SPIR-V with SDL_shadercross?
- Where this renderer reuses ideas from Project Pyrrhus's own fixes (its patches under `port/patches/`), how are they
  best credited?
