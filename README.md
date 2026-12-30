# BaiserRSXRenderer

A GPU renderer for PS3 static recompilations built on
[ps3recomp](https://github.com/sp00nznet/ps3recomp). It is built to draw what a game asks the PS3's graphics chip (the
RSX) to draw, on Direct3D 12, Vulkan or Metal through SDL3's GPU API. It is the PS3 sibling of
[BaiserPortableRenderer](https://github.com/vVKamiVv/BaiserPortableRenderer), which does the same for PSP recomps.

> **Early stage: no game looks right yet.** A first game, the [Hyperdimension Neptunia
> recomp](https://github.com/vVKamiVv/HyperdimensionNeptunia), starts up and draws its first frames with this
> renderer. Step 1 of [docs/plan.md](docs/plan.md), the first five parts of step 2 and the first three parts of step 3
> are done. The renderer draws shapes with the game's own shaders (small programs that run on the graphics chip),
> which it translates for the computer's GPU. Textures come in step 4. Until then, every texture reads as plain white,
> so a game does not look right. The renderer also fills render targets (the images the RSX draws into) with one
> colour, depth or stencil value (a clear), keeps them in step with the PS3's memory (tiled memory too), makes the
> RSX's plain memory-to-memory copies, and shows finished frames on screen. The plan also lists the gaps in
> ps3recomp's renderers that this renderer is meant to close.

**No game data is in this repository.** The renderer only draws the commands a recompiled game sends it at run time.
Its tests use no game files.

## Where it sits

ps3recomp keeps the work that happens before the graphics chip:
- the game's cellGcm library calls;
- the walk of the game's RSX command buffer (the FIFO);
- the labels and semaphores the game waits on.

The renderer receives every RSX method (one FIFO command: a method number and its argument) that this walk decodes,
except the semaphore commands that ps3recomp handles itself.
It is meant to handle the rest:
- render targets, and keeping them in step with the PS3's memory;
- textures;
- the game's own vertex and fragment programs, translated into shaders for the computer's GPU;
- occlusion queries, with which a game asks how many pixels of a shape are visible;
- presenting the frame.

Textures and occlusion queries are still missing. The renderer already draws with the game's programs (step 3, below),
clears render targets, presents the frame, and keeps render targets in step with the PS3's memory. What works for
render targets:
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
with its own shaders. These shaders come compiled for Direct3D 12 and Vulkan only, and the renderer translates the
game's shaders for those two only. On Metal, it prints a message and skips every draw and every depth and stencil
clear.

Swizzled targets don't work yet for antialiased surfaces, for the two float colour formats (`F_W16Z16Y16X16` and
`F_W32Z32Y32X32`), or when the game moves the surface with the RSX's `WINDOW_OFFSET` setting. The renderer skips them
and prints a warning the first time.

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
  PS3 can give. Draws into the two float formats work;
- clears of only some colour channels;
- doing the work of the RSX's 2D engines (which copy and scale images) and of NV0039 on the GPU. This waits until a
  test on a real PS3 shows how NV3089, the engine that scales images, behaves. Until then, ps3recomp still makes the
  2D engines' copies on the CPU.

[docs/building.md](docs/building.md#render-targets-and-guest-memory) explains the render targets in detail.

Step 3 is about the game's shaders, and most of it is done. A PS3 game brings its own shaders, small programs in the
RSX's own machine code. The RSX runs two kinds: vertex programs, which place each corner of a shape on screen, and
fragment programs, which work out each pixel's colour. The computer's GPU can't run either kind, so the renderer
translates them, in three stages:
1. It reads a program of either kind and turns it into one common form.
2. It writes that form as text in HLSL, Direct3D's shader language. It refuses the programs that it can't translate.
3. It passes the text to DXC, Microsoft's shader compiler, which runs in a small helper program. DXC turns the text
   into the form that Direct3D 12 or Vulkan takes.

The renderer then draws with the translated shaders. [docs/building.md](docs/building.md#drawing) explains the steps of
a draw. It also explains [stages 2 and 3](docs/building.md#from-a-program-to-a-host-shader) and lists the programs that
are refused.

A game does not look right yet. Every texture reads as plain white until step 4 of the plan. Some draw settings have
no effect yet, such as the alpha test, with which a game leaves out see-through pixels, and draws to a few kinds of
surface are skipped. [docs/building.md](docs/building.md#not-implemented-yet) has the full list.

The first time a game draws with a program, the game waits until that program is translated. The renderer keeps the
finished shader in memory for later draws, but not on disk. So the game waits again the next time it is started.

DXC has no way to stop a compile, and a shader built to be slow can keep it busy for about a quarter of an hour. So
the renderer's code does not load DXC into the game. It starts the helper program, `brr_shader_compiler`, which runs
DXC and sends the finished shader back. Each compile has a time limit of 30 seconds. If a compile takes longer, or if
DXC crashes, only the helper ends, not the game. The renderer then prints a message and skips the draws that need that
shader. The next compile starts the helper again. The helper also ends when the game ends.

Two things have no limit yet: the helper's memory, and the time the graphics driver takes to compile the finished
shader. The list "Known limits of shader programs" in [docs/building.md](docs/building.md#shader-programs) has the
details.

More about how the renderer handles the game's programs:
- for some hardware rules, the sources disagree or say nothing, and no test on a real PS3 has settled them. The
  renderer keeps each such rule as one setting with a chosen default. It marks each program that a different choice
  would read differently;
- it gives each program an id, so it can tell programs apart. The id leaves out the constants inside a fragment
  program, because games change them often;
- it can print each program as text. Set the environment variable `BRR_SHADER_DUMP` to `1` before the game or
  `brr_replay` starts. The renderer then prints each new program the first time a draw uses it. This is a tool for
  developers. [docs/building.md](docs/building.md#shader-programs) explains the output.

Still to come in step 3 ([docs/plan.md](docs/plan.md#order-of-the-work) has the full list):
- a stand-in shader, which draws until DXC has finished the real one, so that the game doesn't have to wait;
- a disk cache, which stores the finished shaders for the next time the game is started;
- the draw settings and kinds of surface that draws don't handle yet.

Textures come in step 4, and the rest in later steps.

This repository holds two patches for ps3recomp, in [patches/](patches/README.md):
- the first adds a hook table (`rsx_raw_hooks`) that passes the renderer those methods and each tile the game binds
  or unbinds;
- the second adds the CMake option `PS3RECOMP_RSX_BAISER`, which selects this renderer.

A port (a game's recomp project) applies both patches and turns the option on when it builds ps3recomp. Ports that
leave the option off keep ps3recomp's own renderer. For now the option works on Windows only. Linux and macOS
come with ps3recomp's move from SDL2 to SDL3.

A port that uses this renderer must ship two more files, in the same folder as its own executable. They are looked for
nowhere else:
- `brr_shader_compiler` (`brr_shader_compiler.exe` on Windows), the helper program that compiles shaders. CMake builds
  it together with the renderer. Copy it from the renderer's part of the build folder;
- `dxcompiler.dll`, which is DXC itself. A port's build does not download it. Take it from `dxc_2026_11_26.zip` in
  [DXC's release `v1.10.2611`](https://github.com/microsoft/DirectXShaderCompiler/releases/tag/v1.10.2611), which the
  tests use too. The 64-bit x86 file is in the folder `bin/x64`, the arm64 one in `bin/arm64`. Ship the zip's three
  licence files with it: `LICENCE-MIT.txt`, `LICENSE-LLVM.txt` and `LICENSE-MS.txt`.

If one of the two is missing, the renderer prints a message and skips every draw. Clears still work, and frames are
still shown.

A port should also switch on ps3recomp's page-write watch, which notices when something writes to the PS3's memory. To
switch it on, set the environment variable `PS3RECOMP_VM_WRITE_WATCH` to `1` before the game starts. Without the
watch, every draw reads the whole memory of each of its render targets, to find out whether something else changed it.
That takes about 0.5 ms for each 1280x720 target, so a game with many draws gets slow.
[docs/building.md](docs/building.md#the-page-write-watch) explains the watch.

The renderer is to be offered to [PSRecomp-AutoToolkits](https://github.com/Vorlain/PSRecomp-AutoToolkits), whose
PS3 toolkit builds on ps3recomp.

## Building

You need CMake 3.20 or newer, a C compiler, Git and an internet connection. The first time you run CMake, it downloads
SDL3. For the tests, it also downloads stb and, on Windows, DXC. It always takes the same DXC release, and stops if the
file is not the expected one. You don't have to install a shader compiler to build: the renderer's own shaders are in
the repository, already compiled. DXC is needed only when something is drawn with a game's shaders.

The build makes the renderer, the helper program `brr_shader_compiler` and the tests. If you turn the tests off with
`-DBRR_BUILD_TESTS=OFF`, it still makes the helper. From the repository folder, run:

```sh
cmake -S . -B build
cmake --build build --config Release
ctest --test-dir build -C Release
```

The last command runs the tests. The build is tested on 64-bit x86 Windows only. With Visual Studio, all 26 tests pass
on Direct3D 12 and on Vulkan. With `clang-cl`, Ninja and a patched ps3recomp, all 28 tests pass on both (the 26, plus
two that check the patched ps3recomp). Draws have been tested on one GPU only, and not with Vulkan's validation layers
(its own error checks). Metal, macOS and ARM64 are not tested yet. On Linux, only the code that starts, stops and talks
to the helper program has been tried, with a stand-in for DXC.

[docs/building.md](docs/building.md) covers the rest: how to pick Direct3D 12 or Vulkan, how to build with a patched
ps3recomp, what each test checks, how to record and replay captures, and how to rebuild the renderer's shaders after
changing them.

## Testing

The renderer is tested without any game:
- **Synthetic scenes.** [tests/scenes.c](tests/scenes.c) writes short, hand-made RSX command streams: clears limited
  to a rectangle, two display buffers, several render targets at once, antialiased surfaces, a frame shown before a
  later write into it, an NV0039 copy into a display buffer, a target over a tile, a tile bound over a target after
  a clear, two rectangles drawn with shaders (on Windows only), and bad sizes the renderer must refuse. The reference
  image for each scene is worked out from the scene's own numbers, not drawn by the renderer.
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
- **Program test.** [tests/programs.c](tests/programs.c) and the files beside it check that the renderer reads
  vertex and fragment programs correctly, without a GPU. They use instruction words from a test run on a real PS3,
  programs built with PSL1GHT's `cgcomp` assembler, both choices for each rule about how a program is read, and random
  and damaged programs that the renderer must handle safely. Five more tests replay captures with `BRR_SHADER_DUMP=1`
  and check what it prints.
- **Shader translation test.** The `hlsl` test ([tests/hlsl.c](tests/hlsl.c)) translates hand-made programs, draws
  with them, and compares the pixels with values worked out by hand or measured on a real PS3. It also checks that the
  renderer refuses programs it can't translate, and that random programs compile for both Direct3D 12 and Vulkan. It
  tests the helper program too: a compile that takes too long is stopped, a crash inside DXC ends only the helper, the
  next compile works again, and the helper ends when the program that started it ends. The test needs a GPU and runs
  on Windows only.
- **Drawing tests.** The `draw` test ([tests/draw.c](tests/draw.c)) draws small pictures with hand-made programs and
  compares them with pictures worked out from each draw's own numbers. It checks the ways a game can send vertices,
  depth, stencil, blending, clipping, several targets at once, and draws the renderer must skip. It needs a GPU and
  runs on Windows only. The `draw_state` test ([tests/draw_state.c](tests/draw_state.c)) needs no GPU. It compares the
  parts of a draw that run on the CPU, such as reading each vertex format, with values worked out by hand.
- **Captures and `brr_replay`.** A capture file records everything the renderer receives. `brr_replay` draws a
  capture again and compares the frame with a reference image. For an NV0039 copy, the capture holds the memory on
  both sides as it was before the copy, and `brr_replay` makes the copy again. The capture also records each tile
  change at the point where the renderer took it, and `brr_replay` takes it at the same point. `brr_replay` refuses a
  capture that points past the RSX's memory.
- **ps3recomp's test harness.** With the patches applied, ps3recomp's own default clear scene runs through
  ps3recomp, the hook table and this renderer, and must come out right.

Later steps add two more kinds of test:
- new synthetic scenes written with PSL1GHT's command writers;
- [Project Pyrrhus](https://github.com/undecuple/project-pyrrhus), a recomp of Killzone 2, as the next game. Its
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
  envytools' description of the vertex instruction set is also a reference for the shader decoders, and its hardware
  tests showed how to read one vertex format.
- [SDL3](https://github.com/libsdl-org/SDL) (zlib): the GPU API, window and input.
- [stb](https://github.com/nothings/stb) (public domain or MIT): reads and writes the tests' PNG images. CMake
  downloads it for the tests only.
- [DirectX Shader Compiler](https://github.com/microsoft/DirectXShaderCompiler) (DXC), by Microsoft: compiles the
  translated shaders. CMake downloads it for the tests only, on Windows, and none of its files are in this repository.
  Its release holds an MIT, an LLVM and a Microsoft licence file;
  [docs/plan.md](docs/plan.md#credit-and-copied-third-party-code) has the details.
- [Project Pyrrhus](https://github.com/undecuple/project-pyrrhus) (MIT), a recomp of Killzone 2: its patches to
  ps3recomp showed how to do occlusion queries, write-back of only the render targets the SPUs read, and pipelines
  loaded at start-up. None of its code is here. A code comment will name the patch
  behind each idea when it is reused; so far, none has been.
- [PSL1GHT](https://github.com/ps3dev/PSL1GHT) (MIT): the RSX command writers and the `cgcomp` assembler used to write
  test scenes. The program tests hold words that `cgcomp` assembled from this repository's own test programs.
- [Mesa](https://gitlab.freedesktop.org/mesa/mesa)'s nv30 driver (MIT): a reference for the NV40 shader encoding, the
  formats and the draw settings. Any table copied from it keeps its MIT notice.
- [RPCS3](https://github.com/RPCS3/rpcs3) (GPL-2.0) is read only to see how its renderer solves the same problems.
  None of its code is used here.
