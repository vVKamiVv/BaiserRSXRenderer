# BaiserRSXRenderer

A GPU renderer for PS3 static recompilations built on
[ps3recomp](https://github.com/sp00nznet/ps3recomp). It is built to draw what a game asks the PS3's graphics chip (the
RSX) to draw, on Direct3D 12, Vulkan or Metal through SDL3's GPU API. It is the PS3 sibling of
[BaiserPortableRenderer](https://github.com/vVKamiVv/BaiserPortableRenderer), which does the same for PSP recomps.

> **Early stage: it cannot draw a game yet.** Step 1 of [docs/plan.md](docs/plan.md) and the first five parts of
> step 2 are done. The renderer fills render targets with one colour, depth or stencil value (a clear), keeps them in
> step with the PS3's memory (tiled memory too), makes the RSX's plain memory-to-memory copies, and shows finished
> frames on screen. Drawing shapes, textures and the game's shaders are later steps of the plan. The plan also lists
> the gaps in ps3recomp's renderers that this renderer is meant to close.

**No game data is in this repository.** The renderer only draws the commands a recompiled game sends it at run time.
Its tests use no game files.

## Where it sits

ps3recomp keeps the work that happens before the graphics chip:
- the game's cellGcm library calls;
- the walk of the game's RSX command buffer (the FIFO);
- the labels and semaphores the game waits on.

The renderer receives every RSX method (one FIFO command: a method number and its argument) that this walk decodes.
It is meant to handle the rest:
- render targets, and keeping them in step with the PS3's memory;
- textures;
- the game's own vertex and fragment programs, translated into shaders for the host GPU;
- occlusion queries;
- presenting the frame.

So far it handles clears, presenting the frame, and keeping render targets (the images the RSX draws into) in step
with the PS3's memory:
- colour targets, and depth and stencil targets: the images in which the RSX keeps how far away each pixel is
  (depth) and a per-pixel mask that limits where it draws (stencil);
- swizzled targets, colour and depth. A swizzled target does not store its pixels row by row. It packs them into one
  block in Morton order: the bits of each pixel's x and y are interleaved, so pixels that are near each other on the
  surface are near each other in memory. The game sets its size in `SURFACE_FORMAT` (the RSX's surface format
  setting), and the depth target is swizzled whenever the colour target is;
- each target is held in a GPU format chosen for its PS3 format, and a depth or stencil clear writes the game's
  clear value into the PS3's memory bit for bit, as a PS3 does;
- the renderer loads a new target from the PS3's memory, and loads again any rows that something else wrote there;
- it writes what the GPU drew back into that memory before ps3recomp copies from it, and at the points where the
  game waits for the GPU (for targets in main memory and small ones in video memory).

SDL3's own copies don't work for depth and stencil, so the renderer moves them between the GPU and the PS3's memory
with its own shaders (small programs that run on the GPU). These shaders come compiled for Direct3D 12 and Vulkan
only. On Metal, the renderer prints a message and skips depth and stencil clears.

Swizzled targets don't work yet for antialiased surfaces or for the two float colour formats (`F_W16Z16Y16X16`
and `F_W32Z32Y32X32`). The renderer skips them and prints a warning the first time.

The RSX's command stream has eight numbered slots, called subchannels. With the `SET_OBJECT` command, the game says
which of the RSX's engines sits in each slot. The renderer follows these choices. Until the game makes one, it uses
the layout that libgcm (the PS3's graphics library) sets up. If the game puts an engine the renderer does not know
into a slot, the renderer ignores that slot's commands and prints a warning the first time.

The renderer also makes NV0039 copies, the RSX's plain memory-to-memory copy. ps3recomp's walk of the command buffer
never made them. Before a copy, the renderer writes what the GPU drew back into the memory on both sides. After the
copy, the render targets over the copied memory take the new bytes. For now the renderer makes these copies on the
CPU. [docs/building.md](docs/building.md#subchannel-bindings-and-nv0039-copies) explains both.

A game can also bind a tile over a stretch of the PS3's main memory, with `cellGcmSetTile`. Inside a tile, the RSX
does not keep bytes in the order the CPU sees them. It splits the stretch into blocks and spreads them over four
memory banks. The renderer keeps track of the game's tiles. It loads render targets through a tile, writes them back
through it, and makes NV0039 copies through it. It uses ps3recomp's formula for where each byte of a tile lies.
Swizzled targets over a tile are not drawn yet: the renderer skips them and prints a warning the first time. Tile
compression is not done. [docs/building.md](docs/building.md#tiled-main-memory) explains the details.

Still missing from step 2:
- the `G8B8` colour format and clears of the two float colour formats. Both need facts that only a test on a real
  PS3 can give;
- doing the work of the RSX's 2D engines (which copy and scale images) and of NV0039 on the GPU. This waits until
  draws work and a test on a real PS3 shows how NV3089, the engine that scales images, behaves. Until then,
  ps3recomp still makes the 2D engines' copies on the CPU.

Draws come in step 3, and the rest in later steps.
[docs/building.md](docs/building.md#render-targets-and-guest-memory) explains the details.

This repository holds two patches for ps3recomp, in [patches/](patches/README.md):
- the first adds a hook table (`rsx_raw_hooks`) that passes the renderer those methods and each tile the game binds
  or unbinds;
- the second adds the CMake option `PS3RECOMP_RSX_BAISER`, which selects this renderer.

A port (a game's recomp project) applies both patches and turns the option on when it builds ps3recomp. Ports that
leave the option off keep ps3recomp's own renderer. For now the option works on Windows only. Linux and macOS
come with ps3recomp's move from SDL2 to SDL3.

The renderer is to be offered to [PSRecomp-AutoToolkits](https://github.com/Vorlain/PSRecomp-AutoToolkits), whose
PS3 toolkit builds on ps3recomp.

## Building

You need CMake 3.20 or newer, a C compiler, Git and an internet connection. On the first build, CMake downloads SDL3,
and stb for the tests. You don't need a shader compiler: the renderer's shaders are in the repository, already
compiled. From the repository folder, run:

```sh
cmake -S . -B build
cmake --build build --config Release
ctest --test-dir build -C Release
```

The last command runs the tests. The build is tested on Windows only: with Visual Studio on Direct3D 12 and on
Vulkan, and with `clang-cl` and Ninja. Metal, Linux and macOS are not tested yet.

[docs/building.md](docs/building.md) covers the rest: how to pick Direct3D 12 or Vulkan, how to build with a patched
ps3recomp, what each test checks, how to record and replay captures, and how to rebuild the renderer's shaders after
changing them.

## Testing

The renderer is tested without any game:
- **Synthetic scenes.** [tests/scenes.c](tests/scenes.c) writes short, hand-made RSX command streams: clears limited
  to a rectangle, two display buffers, several render targets at once, antialiased surfaces, a frame shown before a
  later write into it, an NV0039 copy into a display buffer, a target over a tile, a tile bound over a target after
  a clear, and bad sizes the renderer must refuse. The reference image for each scene is worked out from the scene's
  own numbers, not drawn by the renderer.
- **Memory test.** [tests/memory.c](tests/memory.c) keeps a stand-in for the PS3's memory inside the test program.
  It checks that colour and depth targets load from that memory, take what something else writes there, and are
  written back to it in each format's own byte layout. Every 16-bit depth value, 65536 different 24-bit depth values
  and every stencil value go through the GPU and come back unchanged. Swizzled colour targets are tested at several
  sizes, down to 1x1 pixel, in video memory and in main memory, and swizzled 16-bit and 24-bit depth targets too. The
  test also reuses one stretch of memory for swizzled targets of different sizes and for a row-by-row one, and shows
  a display buffer that lies over a swizzled target. It checks NV0039 copies within and between video memory and
  main memory against a separate model of both memories, and copies the renderer must refuse. It checks the game
  moving engines between subchannels, and copies out of and into render targets. It checks tiled main memory
  against ps3recomp's tile formula: targets loaded and written back through tiles at four row sizes and in all four
  banks, tiles bound and unbound under a target, tiles the renderer must refuse, and NV0039 copies through a tile.
- **Captures and `brr_replay`.** A capture file records everything the renderer receives. `brr_replay` draws a
  capture again and compares the frame with a reference image. For an NV0039 copy, the capture holds the memory on
  both sides as it was before the copy, and `brr_replay` makes the copy again. The capture also records each tile
  change at the point where the renderer took it, and `brr_replay` takes it at the same point. `brr_replay` refuses a
  capture that points past the RSX's memory.
- **ps3recomp's test harness.** With the patches applied, ps3recomp's own default clear scene runs through
  ps3recomp, the hook table and this renderer, and must come out right.

Later steps add two more kinds of test:
- new synthetic scenes written with PSL1GHT's command writers;
- [Project Pyrrhus](https://github.com/undecuple/project-pyrrhus), a recomp of Killzone 2, as the first game. Its
  frames are to be compared with ps3recomp's live-draw renderer and with RPCS3. Neither reference is pixel-exact, so
  that comparison looks for large differences. The game files come from the tester's own copy of the game. None are
  in this repository, and the tests in it never need them.

A capture recorded from a game holds game data. Do not add one to this repository.

## Licence and credits

BaiserRSXRenderer is under the [Mozilla Public License 2.0](LICENSE).

- [ps3recomp](https://github.com/sp00nznet/ps3recomp) (MIT), by sp00nznet and its contributors: the runtime the
  renderer plugs into. The renderer's RSX register file (`rsx_dispatch.c` and `rsx_dispatch.h`) and its formula for
  where each byte of a tile lies (`rsx_tiling.h`) are copied from it, in
  [third_party/ps3recomp](third_party/ps3recomp/README.md). That formula comes from
  [envytools](https://github.com/envytools/envytools)' model of the tiling (MIT), and `rsx_tiling.h` keeps its notice.
- [SDL3](https://github.com/libsdl-org/SDL) (zlib): the GPU API, window and input.
- [stb](https://github.com/nothings/stb) (public domain or MIT): reads and writes the tests' PNG images. CMake
  downloads it for the tests only.
- [Project Pyrrhus](https://github.com/undecuple/project-pyrrhus) (MIT), a recomp of Killzone 2: its patches to
  ps3recomp showed how to do occlusion queries, write-back of only the render targets the SPUs read, and pipelines
  loaded at start-up. Code comments name the patch behind each idea that is reused.
- [PSL1GHT](https://github.com/ps3dev/PSL1GHT) (MIT): the RSX command writers and the `cgcomp` assembler used to write
  test scenes.
- [Mesa](https://gitlab.freedesktop.org/mesa/mesa)'s nv30 driver (MIT): a reference for the NV40 shader encoding and
  formats. Any table copied from it keeps its MIT notice.
- [RPCS3](https://github.com/RPCS3/rpcs3) (GPL-2.0) is read only to see how its renderer solves the same problems.
  None of its code is used here.
