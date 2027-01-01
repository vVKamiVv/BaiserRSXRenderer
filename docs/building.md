# Building, testing and integrating BaiserRSXRenderer

BaiserRSXRenderer draws commands from the PS3's graphics chip (the **RSX**) on Direct3D 12 or Vulkan through SDL3's GPU
API. On Metal, it skips draws and depth and stencil clears so far. In a recompiled game,
[ps3recomp](https://github.com/sp00nznet/ps3recomp) walks the RSX command buffer (the **FIFO**) and passes decoded
**methods** (each FIFO command: a method number and its 32-bit argument) to the renderer through a callback table
(`rsx_raw_hooks`).

## Prerequisites

- **CMake 3.20 or newer.**
- **A C11 compiler** (plus a C++ compiler when building with `ps3recomp`).
- **Git and network access** on the first configure. CMake downloads up to three dependencies with `FetchContent`:
  - **SDL3** (`https://github.com/libsdl-org/SDL.git`), pinned to commit `4efb4a0d95e8187a77f2574d197e6843e483c5bf`
    (`release-3.4.22`), built as a static library.
  - **stb** (`https://github.com/nothings/stb.git`), pinned to commit `21866938dc8288aec83f31bb02e655a0d3847cd7`
    (public domain or MIT), fetched only when `BRR_BUILD_TESTS` is `ON` (the default) for PNG reading and writing.
  - **DXC**, Microsoft's DirectX Shader Compiler: the archive `dxc_2026_11_26.zip` of release `v1.10.2611`
    (`https://github.com/microsoft/DirectXShaderCompiler`), pinned by its SHA-256. CMake fetches it only on Windows
    and only when `BRR_BUILD_TESTS` is `ON`, for the tests that draw with shader programs. The build copies its
    `dxcompiler.dll` (the x64 or arm64 one, to match the compiler's target) beside `brr_shader_compiler`, in the
    folder that the tests run from.

You don't have to install a shader compiler to build: the renderer's own shaders are committed, already compiled, in
`src/shaders/shaders.h` (see "Rebuilding the renderer's shaders"). Compiling a game's uncached shader programs needs
DXC at run time (see "From a program to a host shader").

The build is tested on Windows with Visual Studio (MSVC) and with `clang-cl` + Ninja.

## Building and running the tests

Configure, build and run the test suite from the repository root:

```sh
cmake -S . -B build
cmake --build build --config Release
ctest --test-dir build -C Release
```

For single-configuration generators such as Ninja, pass `-DCMAKE_BUILD_TYPE=Release` at configure time and omit
`--config Release` and `-C Release`. Executables (`brr_shader_compiler`, `brr_replay`, `brr_scenes`, `brr_memory_test`,
`brr_program_test`, `brr_draw_state_test` and, on Windows, `brr_hlsl_test` and `brr_draw_test`) are written to
`build/Release/` on multi-configuration generators and to `build/` on single-configuration generators.

To build only the renderer library (`baiser_rsx` and `brr_rsx_dispatch`) and its shader compiler helper
(`brr_shader_compiler`) without `brr_replay`, `brr_scenes` or the tests, pass `-DBRR_BUILD_TESTS=OFF`. CMake always
builds `brr_shader_compiler`, even with `BRR_BUILD_TESTS=OFF`, because the renderer runs DXC through it. Any port that
ships the renderer must ship both `brr_shader_compiler` (`.exe` on Windows) and `dxcompiler.dll` (`libdxcompiler.so`
off Windows) beside its executable (see "From a program to a host shader").

### Selecting the GPU backend

SDL3 picks a GPU backend automatically, and `brr_create` logs the chosen driver to `stderr` (`[brr] GPU driver: ...`).
Set SDL's `SDL_GPU_DRIVER` environment variable to force a specific backend:

```sh
SDL_GPU_DRIVER=direct3d12 ctest --test-dir build -C Release
SDL_GPU_DRIVER=vulkan ctest --test-dir build -C Release
```

On Windows PowerShell:

```powershell
$env:SDL_GPU_DRIVER = "direct3d12"; ctest --test-dir build -C Release
$env:SDL_GPU_DRIVER = "vulkan"; ctest --test-dir build -C Release
```

On Windows the standalone suite has twenty-six tests. Elsewhere it has twenty-three, because `hlsl`, `draw` and
`scene_draw` need DXC, which CMake fetches on Windows only. In an MSVC Release build, all twenty-six pass on
`direct3d12` and on `vulkan`. A `clang-cl` build with `ps3recomp` (below) runs twenty-eight tests (the twenty-six
standalone tests and two `ps3recomp` tests), and all pass on both drivers. Both are x64 builds and give no
warnings; this repository's own code is built with `/W4`. Draws have been tested on one GPU, and not on Linux, macOS or
ARM64, nor with Vulkan's validation layers.

`brr_program_test` runs with no errors under clang's AddressSanitizer and UndefinedBehaviorSanitizer. So does a
separate check, not in the repository, that puts random programs through the decoders and the HLSL emitter.

### What the tests check

Key terms used in the tests:

- A **capture** (`.brrc`) records the renderer's inputs so **replay** (`brr_replay`) can draw a frame again without a
  game.
- A **golden image** is a stored reference PNG under `tests/golden/` that a test compares a rendered frame against.
- A **display buffer** is a buffer in **guest memory** (the emulated PS3's main RAM or RSX local video memory)
  registered for presentation. A **flip** switches the active display buffer to become the visible frame.
- **Pitch** is the stride in bytes between consecutive rows of pixels in memory.
- A **linear** surface stores pixels row by row, separated by its pitch. A **swizzled** surface ignores pitch and
  packs its pixels into one contiguous block in 2D **Morton order** (interleaving the bits of each pixel's `(x, y)`
  coordinates to place nearby 2D pixels near each other in memory).
- A **render target** is the GPU texture the renderer keeps for a surface the RSX draws into. The surface's bytes
  in guest memory are the target's **guest memory**. **Write-back** copies what the GPU drew into a target back into
  that memory.
- A **depth target** is the render target for the RSX's depth and stencil surface, which the RSX's registers call
  the **zeta surface**.
- The **walker** is `ps3recomp`'s FIFO walker: the thread that reads the game's RSX commands and calls the
  renderer's hooks. It also does some copies in guest memory on the CPU (a **walker CPU copy**) and tells the
  renderer before it reads and after it writes.
- A **label** is a value the RSX writes to guest memory when it reaches a point in its commands. The game reads it
  to know the GPU work before that point is done. In these tests, a label is a call to the renderer's `sync` hook.
- A **subchannel** is one of eight numbered slots (0-7) in the RSX FIFO. Each method encodes a 3-bit subchannel number
  selecting which RSX engine receives it.
- An **object handle** is a 32-bit identifier for an RSX engine (such as `0x31337000` for the 3D engine).
  **`SET_OBJECT`** (method 0) binds an object handle to a subchannel.
- **`NV0039`** is the RSX memory-to-memory copy engine. It copies lines of bytes between RSX local memory and main
  memory, with optional pitches and byte strides.
- A **tile** is a main-memory region configured by `cellGcmSetTile` whose bytes the RSX rearranges instead of storing
  in linear order: it splits the region into 64-row **bands** (each `64 * pitch` bytes, divided into 256-byte x 64-row
  16 KB blocks) interleaved across four memory **banks** (`0-3`). The CPU and SPUs still read raw bytes at their
  physical addresses, so the renderer must translate addresses through the tile when reading or writing guest memory.
  A tiled operation's **window** is its linear byte range widened over each touched tile to whole 64-row bands rounded
  out to 64 KB (a four-block bank group) and clamped to that tile.
- A **vertex program** and a **fragment program** are the game's shaders in the RSX's own machine code
  (**microcode**). Both are made of 16-byte **slots** of four 32-bit words.
- The **transform program store** is the RSX's 544-slot memory for vertex programs (slots 0-543). The game uploads
  slots into it with RSX methods, and the `VP_START_FROM_ID` register names the slot the current vertex program
  starts at. A fragment program lies in guest memory instead, at the location in the `SHADER_PROGRAM` register.
- An **inline constant** is a slot of four floats that follows a fragment instruction which reads a constant. A
  fragment program carries all its constants this way, inside its own microcode.
- "Shader programs" (below) defines the terms for the decoded programs: the intermediate form, policy fields,
  ambiguity bits and program identity. "From a program to a host shader" there defines the terms for the shaders made
  from them: HLSL, the emitter, DXC, DXIL, SPIR-V and the key. "Drawing" (below) defines the terms for draws.

The standalone test suite runs these CTest cases (each `scene_*` test writes its rendered PNG to
`<build>/scenes/<name>.png`, and writes `<build>/scenes/<name>.diff.png` on a pixel mismatch):

- **`make_scenes`**: runs `brr_scenes` into `<build>/scenes`, generating the synthetic `.brrc` captures,
  `bad_record.brrc`, `far_record.brrc` and the five `ucode_*.brrc` captures as a CTest setup fixture.
- **`scene_clear`**: one full-surface `1280x720` colour clear (`0xFF101830`), flipped.
- **`scene_clear_scissor`**: a full-surface clear followed by a second clear bounded by a scissor rectangle.
- **`scene_clear_clip`**: a full-surface clear followed by a second clear bounded by a surface clip rectangle away
  from the origin.
- **`scene_double_buffer`**: two display buffers cleared to different colours and flipped in turn; verifies that the
  second flip is shown.
- **`scene_mrt_clear`**: multiple render targets (`COLOR_TARGET` `0x13`, enabling targets 0 and 1); one clear writes
  both targets, and the display shows the second.
- **`scene_aa_scissor`**: a 2x2 antialiased surface (`640x360` pixels stored at `1280x720` sample resolution), checking
  that pixel-space scissor coordinates scale to sample resolution.
- **`scene_cpu_display`**: a `64x32` display buffer never drawn by the GPU, read from guest memory as big-endian
  A8R8G8B8 with a 320-byte pitch and white padding bytes past each 256-byte row.
- **`scene_bad_pitch`**: a `1x3` display buffer with pitch `0x80000000`, which overflows 32-bit span arithmetic; must
  output a black frame rather than read past the 4 bytes in guest memory.
- **`scene_flip_then_write`**: a `64x32` target is cleared to blue and flipped, and then a walker CPU copy writes
  green into row 16 of it. The frame must show the target as it was at the flip, all blue. This checks that
  `brr_replay` takes the flip at its record and not at the copy that follows it.
- **`scene_m2mf_display`**: an `NV0039` copy on subchannel 1 fills rows 8-23 of a `64x32` display buffer (recorded
  black, with no render target) from a 272-byte-pitch local source starting at `x = 2` (byte offset 8). This checks
  that `brr_replay` executes the copy in its single per-location guest memory array and displays the copied rows.
- **`scene_tiled_target`**: a `64x80` `A8R8G8B8` target (`2048`-byte pitch) over a main-memory tile (`bank` 1) loaded
  from tiled guest memory, cleared across the end of the first 64-row band, and flipped. Checks that `brr_replay` takes
  the tile, loads the target through it, and displays the pixels in order rather than scrambled.
- **`scene_tile_after_draw`**: a linear `64x80` target cleared red, followed by a `BRR_REC_TILE` binding a tile over
  it, guest memory filled with green, and a blue clear over part of the target. Checks that `brr_replay` applies the
  tile at its record (flushing the red target before the green memory record lands) rather than at the next method.
- **`scene_draw`** (Windows only): two rectangles over a `1280x720` clear, drawn through the vertex and fragment program
  decoders, the emitter and DXC. The first comes from vertex arrays and 16-bit indices in guest memory, the second from
  an `INLINE_ARRAY` stream. The viewport has y up, as games set it.
- **`memory`**: runs `brr_memory_test` (`tests/memory.c`). The test keeps guest memory in its own process, so it
  needs no capture and no `ps3recomp`. It checks that:
  - each of the 11 formats with clears (see "Colour formats") is written back at a label in its guest-memory
    layout, with the unused bits of the X formats set; this runs for small local targets and once for a target in
    main memory;
  - a large local target stays on the GPU at a label, and is written back before a walker CPU copy reads its memory;
  - walker CPU copies into a cleared target change only the pixels they wrote: a rectangle, a run across the end of
    one row and the start of the next, and runs at twice the target's pitch;
  - a walker write over a drawn row and undrawn rows keeps the drawn pixels it didn't write, and takes the undrawn
    rows from guest memory whole;
  - a walker write over 400 rows, drawn and undrawn in turn, reaches the target in full, past the limit of 64
    uploads for one write;
  - a write by the game to a target's memory is found without a watch, is ignored when a watch says nothing was
    written, and is found when a watch says it was. After a write-back at a label, the next check trusts the watch
    and reads no guest memory;
  - in rows where the GPU drew only some pixels, write-back keeps the game's pixels next to the drawn ones, and rows
    the GPU didn't draw are not written back;
  - a target that grows keeps what the GPU drew, and loads the new part from guest memory;
  - a `B8` surface at the offset of an `A8R8G8B8` target first writes that target back;
  - a flip that is queued before a walker CPU copy and taken during it writes the target back without losing the
    copy's pixels;
  - a display buffer over an `A8B8G8R8` target, and one taller than the target at its offset, are read from guest
    memory;
  - a surface whose memory spans exactly 4 GB never asks for 0 bytes of guest memory;
  - each of the four depth formats (see "Depth formats") is cleared over random bytes with eight values, each in
    its own 2x2 block, in three rows of blocks: depth and stencil together, depth only, and stencil only. The
    values include each encoding's extremes: unorm 0 and 1; E4M12 with `E` = 0, and its largest value; E8M16 below
    2^-125, 1, 2, just above 2^127, infinity, and `ZSTENCIL_CLEAR_VALUE`'s reset value `0xFFFFFF00`. At a label,
    guest memory holds each clear's bits as they are, and the bytes no clear touched are unchanged, so a stencil-only
    clear of `Z16` writes nothing;
  - 65536 different `Z24S8` depth values, unorm and float, and every stencil value are loaded from main memory and
    come back unchanged at a label: a stencil-only clear sends the loaded depth back, and a depth-only clear sends
    the loaded stencil back;
  - every 16-bit depth value, in a `Z16` target (unorm, then float), is loaded from main memory and comes back
    unchanged at a label. Each row holds 256 of them between its first and its last pixel. Two clears cover those
    two pixels in every row, so the whole row goes back, the loaded values included;
  - when a depth target grows, both what the GPU drew into the smaller target and a clear into the larger one
    reach guest memory;
  - an `A8R8G8B8` surface at a depth target's offset first writes the depth target back;
  - a write into a depth target's memory, by the game (found by hashing) or by a walker CPU copy, reaches the target:
    a later stencil-only clear writes the new depth bits back;
  - clears of swizzled `A8R8G8B8`, `R5G6B5` and `B8` surfaces (`16x4`, `4x16` and `8x8` in local memory, plus `1x8`,
    `8x1` and `1x1` in local memory and `128x32` in main memory for `A8R8G8B8`), with two clears per row where wide
    enough so loaded pixels between them go back unchanged, and bytes past the surface's end stay untouched;
  - clears of swizzled `Z16` and `Z24S8` depth surfaces, including a `Z24S8` stencil-only clear that sends loaded
    depth bits back;
  - a walker CPU write into a swizzled target over a contiguous pixel run that is not a rectangle on the surface: only
    those pixels take the written bytes, while an earlier clear goes back everywhere else and a later clear overwrites
    its own area;
  - one memory range used in turn as swizzled `32x4`, swizzled `32x8`, swizzled `32x4` again, linear `32x4` (at a
    128-byte pitch, matching the packed row size) and swizzled `32x4` again, each clear landing in its own layout;
  - a flip over a swizzled `A8R8G8B8` target: the renderer writes the target back and reads guest memory row by row
    rather than showing the target straight from the GPU;
  - a game write to a pixel in a swizzled target, followed by two clears of that row bracketing the written pixel,
    found both by row hashing and with a page-write watch;
  - `NV0039` copies between and within local and main memory (plain, single block, negative pitches, byte strides 1-4,
    forward, backward, vertical and strided overlap, destination pitch 0 writing all lines to one line, overlapping
    destination lines, and default DMA locations when no DMA methods are sent), checked against an independent model
    over both whole memories;
  - refused `NV0039` copies leave guest memory unchanged: stride 0 or 5, over 64 MB copied
    (`LINE_LENGTH * LINE_COUNT`), a source byte span over 64 MB (refused before requesting guest memory), source or
    destination past mapped memory or wrapping 4 GB, source below offset 0, pitch `INT32_MIN`, line length or line
    count 0, and a non-memory DMA handle;
  - subchannel bindings with `SET_OBJECT`: moving `NV0039` to subchannel 2, binding the 3D engine to subchannel 1
    (where clears reach the 3D engine and `NV0039` methods copy nothing), and binding an unknown object handle (whose
    methods do nothing);
  - `NV0039` copies out of a local render target (reading what the GPU drew) and into one (plain, every other byte,
    negative destination pitch writing lines upwards, and overlapping destination lines), followed by a partial clear
    and a label: write-back keeps both the copied bytes and untouched GPU pixels, and a flip shows the copied bytes
    straight from the GPU target even while the page-write watch reports no external writes (confirming the renderer
    uploaded the copy into the target);
  - recording a capture during an overlapping `NV0039` copy inside a render target writes only two `BRR_REC_MEMORY`
    records for the copy itself (source and destination), holding memory as it was before the copy wrote anything;
  - tiled main memory (checked against the vendored `rsx_tile_address` formula): write-back of tiled targets across
    four pitch/bank combinations (pitches 8192/bank 0, 2048/bank 1, 4096/bank 3 and 768/bank 2); loading a tiled target
    from guest memory and checking every pixel via a flip; a walker CPU write across the end of the first 64-row band
    into a cleared tiled target;
  - tile changes and validation: unbinding and binding a tile under a drawn target; binding a tile over a drawn linear
    target while a walker write arrives (keeping the walker's bytes on top of the flushed target); rebinding a tiled
    `R5G6B5` target in place as half-width `A8R8G8B8`; and refusing invalid or local tiles so memory stays linear
    (offset or size not a multiple of 64 KB, a pitch `cellGcmSetTile` rejects, wrapping past 4 GB, ending within one
    64-row band of 4 GB, and tiles over local memory);
  - tiled `NV0039` copies and captures: copies into, out of, within and across the end of a tile, lines copied upwards
    with stride 4, and a copy into a cleared tiled target; plus recording a capture of a tiled target's load and
    checking that `BRR_REC_TILE` precedes the first method and `BRR_REC_MEMORY` covers every guest byte under the
    target;
  - captures of guest memory that is committed only when touched (on Windows; elsewhere, of ordinary memory): a 256 KiB
    `BRR_REC_MEMORY` record holds the written bytes, and zeros where nothing was written, and the record after it is
    intact.
- **`capture_bad_record`**: a crafted capture whose `BRR_REC_MEMORY` byte count (`0xFFFFFFFD`) wraps to 0 when rounded
  up in 32 bits; `brr_replay` must reject it with `"is cut short"`.
- **`capture_far_record`**: a crafted capture with a 4-byte `BRR_REC_MEMORY` record at offset `0xFFFFFFFC` in local
  memory (past RSX local memory's 256 MB limit); `brr_replay` must reject it with `"is outside RSX memory"`.
- **`programs`**: runs `brr_program_test` (`tests/programs.c`, `tests/program_vp.c`, `tests/program_fp.c` and
  `tests/program_common.c`), which needs no GPU and no capture. It tests the program decoders, the intermediate form,
  the disassembler and the program identity (see "Shader programs") with:
  - an encoder written separately from the decoders, from envytools' Curie bit numbering (vertex) and RPCS3's struct
    layouts (fragment), used as facts only;
  - the seven vertex instruction words of a real-RSX test (RPCS3 issue #19778), each decoded with the default policy
    and with each vertex field of `brr_policy` flipped;
  - each `brr_policy` field: its default value, and a decode with the field set the other way;
  - the opcode tables of both stages, row by row;
  - fragment byte order, the slot walk, flow blocks, and no read past the end of the bytes given;
  - the field-by-field text, parsed back into the same words;
  - identity: the same vertex program at another slot, and fragment programs that differ only in their inline
    constants, must each get the same id;
  - the text written into every buffer size from 0 to one byte past its full length, with no byte written past the
    buffer;
  - random and mutated programs, checked by `check_contract` against the rules listed at the top of `src/program.h`;
  - four programs assembled by PSL1GHT's `cgcomp` (commit `63bed9b`). Their expected text was written by hand from the
    words, and their fragment constant offsets are checked against `cgcomp`'s own offset table.
- **`hlsl`** (Windows only): runs `brr_hlsl_test` (`tests/hlsl.c`), which tests the whole path from a program to a
  pixel: the decoders, the HLSL emitter, DXC and SDL3 (see "From a program to a host shader"). It needs a GPU, and
  both `brr_shader_compiler` and `dxcompiler.dll` beside it, where the build puts them. It needs no capture.
  `SDL_GPU_DRIVER` picks the driver, and with it DXIL or SPIR-V. The test draws with programs encoded by hand and
  compares one pixel of each colour target with values worked out by hand. These draws check:
  - the arithmetic and compare instructions of both stages, and the fragment texture, pack and unpack instructions;
  - result scale, saturate and precision, source modifiers, half registers as the halves of full ones, conditions and
    `KIL`;
  - fragment inputs, fog modes, depth textures that compare, up to four colour outputs, and depth output;
  - `IF`, `LOOP` and `REP`, and vertex jumps, calls and address registers;
  - the seven vertex instruction words of RPCS3 issue #19778, which must give the bytes that a real RSX gave;
  - each of the nine `brr_hlsl_policy` fields, set both ways;
  - the limits: 768 inline constants, 65536 instructions run by one vertex or pixel, and eight nested calls.

  The disk cache test reloads both shaders and a refusal without opening DXC. It draws a pixel with a changed
  inline constant and checks that damaged, incompatible or rejected entries are replaced.

  The other checks draw nothing:
  - the emitter must refuse an input that does not exist, an op of unknown meaning, a `BRK` (break) outside a loop, a
    jump through the address register, 1633 instructions, and 769 inline constants;
  - the four `cgcomp` programs above and 120 short random programs (60 of each stage) must compile to both DXIL and
    SPIR-V. Every add and multiply in the SPIR-V must carry the mark that forbids a driver to fuse it with another,
    and the SPIR-V of a vertex program must set the size of points;
  - a chain of 1632 instructions, each using the result of the one before, must compile to both forms without
    overflowing the stack. This check runs only on a driver that takes DXIL;
  - the shader compiler helper (`brr_shader_compiler`): a slow compile stopped at its time limit, a crash inside DXC,
    DXC's own error text, a compile after each of these, a file that was open when the helper started (which must still
    be deletable), a crash while other concurrently started processes remain alive, and the helper ending when the
    running program ends in the middle of a compile.
- **`draw`** (Windows only): runs `brr_draw_test` (`tests/draw.c`), which draws through the renderer's hooks (see
  "Drawing"). It keeps guest memory in its own process, so it needs no capture. It needs a GPU, and
  `brr_shader_compiler` and `dxcompiler.dll` beside it. The programs mostly copy their inputs, and the test works out
  every expected picture from the draw's own numbers. It checks:
  - the same rectangle from six primitives and five sources of vertices, the restart index, points and lines;
  - which elements a draw reads: gaps between ranges, offsets, base indices, numbers that wrap and frequency dividers;
  - vertices in tiled main memory, and in a surface that the GPU drew and that was not written back;
  - vertex program constants and inline constants that change between draws;
  - vertex program constants, the vertex base offset, the base index and the arrays' offsets that change between the
    batches of one draw;
  - depth and its range, the depth offset on `Z24S8` and `Z16`, stencil, blending, colour masks, culling, the scissor,
    clip and viewport, and window positions;
  - four targets at once, surface B alone, swizzled and antialiased targets, float targets, and `WINDOW_OFFSET`;
  - back colours, fog and texture coordinates;
  - more programs and more pipelines than the caches keep, more vertices than one block holds, more vertex memory than
    may wait for the GPU, and more samplers than fit in SDL's heap;
  - draws that can't be done, which must leave the picture as it was, and textures, which must read as white;
  - a capture, which must hold the vertices, the indices and the fragment program that a draw reads.
- **`draw_state`**: runs `brr_draw_state_test` (`tests/draw_state.c`), which needs no GPU. It compares the parts of a
  draw that run on the CPU alone with values worked out by hand: each vertex format, each primitive as a list, the
  viewport and clip rectangle, and the draw registers as SDL3's state.
- **`ucode_dump`**, **`ucode_far`**, **`ucode_noend`**, **`ucode_start`** and **`ucode_target`**: run `brr_replay`
  with `BRR_SHADER_DUMP=1` (see "Shader programs") on captures written by `tests/scenes.c`, and check its `stderr`:
  - `ucode_dump`: a draw with a vertex program at slot 10 (a real-RSX `RCP` word, then `END`) and a fragment program
    with one inline constant, then a draw with the same vertex program at slot 300. Both programs must be printed,
    and neither may be printed twice in one replay run. This proves the program at slot 300 gets the same id;
  - `ucode_far`: a fragment program 16 bytes before the end of local memory, with no guest memory recorded there, must
    give `"reaches unmapped guest memory"`;
  - `ucode_noend`: a fragment program of 8193 slots with no `END`, one more than the limit, must give
    `"fragment program is not decoded: ... no END within"`;
  - `ucode_start`: a `VP_START_FROM_ID` past the 544-slot store must give
    `"vertex program is not decoded: ... past slot 543"`;
  - `ucode_target`: a vertex program that branches to slot 700, and a fragment program whose `IF` ends at an offset
    that is not on a slot boundary, must each give
    `"... program is not decoded: a branch or block target lies outside the program"`.

## Synthetic scenes and golden images

`tests/scenes.c` builds `brr_scenes`, which writes each synthetic scene as a hand-crafted RSX method stream in a
`.brrc` file, with no game and no `ps3recomp`. When passed `--golden <dir>`, `brr_scenes` also computes each scene's
expected PNG frame directly from the scene's own coordinates and colour values rather than through the renderer.

To regenerate `tests/golden/` after changing or adding a scene (using the built `brr_scenes` executable):

```sh
brr_scenes <out-dir> --golden tests/golden
```

`<out-dir>` receives the generated `.brrc` capture files (for example, `build/scenes`). CMake automatically discovers
new `.png` files placed in `tests/golden/`.

## Rebuilding the renderer's shaders

The renderer's own shaders, `src/shaders/*.hlsl`, move depth and stencil between depth targets and guest memory
(see "Depth formats"). They are compiled ahead of time: `tools/build_shaders.py` compiles each one to DXIL (for
Direct3D 12) and SPIR-V (for Vulkan) and writes both as byte arrays into `src/shaders/shaders.h`. The header is
committed, so building the renderer needs no shader compiler. After changing or adding a shader, run the script
from the repository root and commit the new header with the shader:

```sh
python tools/build_shaders.py
```

The script takes the shader stage from the file name (`<name>.vert.hlsl` or `<name>.frag.hlsl`), and the entry
point is always `main`. The header names the arrays `brr_sh_<name>_dxil` and `brr_sh_<name>_spv`.

The script needs Python 3.10 or newer and two tools:

- **DXC** makes the DXIL, with shader models `vs_6_0` and `ps_6_0`. The `dxc.exe` in the Windows SDK is enough.
- **glslang** (`glslangValidator`) makes the SPIR-V from the same HLSL. The script passes it
  `--auto-sampled-textures`, so the glslang version must have that option.

By default the script runs `dxc` and `glslangValidator` from `PATH`. To run other commands, set the `DXC` and
`GLSLANG` environment variables. The script splits each value like a shell command line, so write Windows paths
with forward slashes and put quotes around a path with spaces. `GLSLANG="wsl glslangValidator"` runs glslang in
WSL; this works because the script passes paths relative to the repository root. The intermediate `.dxil` and
`.spv` files go to `build/shaders/`. If a tool fails, the script prints the command and the tool's output and
stops.

## Replaying captures with `brr_replay`

`brr_replay` feeds a `.brrc` capture file into the renderer and checks the last flipped frame:

```sh
brr_replay CAPTURE [--out FRAME.png] [--golden REF.png [--tolerance N]] [--update] [--window]
```

Options:

- `--out FRAME.png`: writes the last flipped frame to a PNG file.
- `--golden REF.png`: compares the last flipped frame against `REF.png`.
- `--tolerance N`: allows each RGB channel to differ by at most `N` (`0` by default; negative values are rejected).
- `--update`: used with `--golden REF.png`; overwrites `REF.png` with the rendered frame instead of comparing.
- `--window`: opens a `1280x720` window on the first run and presents the last flipped frame until the window closes.

`brr_replay` always replays the capture twice (the second run is headless) and verifies that both runs produce
byte-identical frames. It sets `capture_path` to `""`, so a replay never records a new capture even if `BRR_CAPTURE`
is set. With `BRR_SHADER_DUMP=1`, it prints the capture's shader programs (see "Shader programs").

Golden comparison checks the RGB channels only; `brr_read_frame` (in [include/brr/brr.h](../include/brr/brr.h)) forces
alpha to `255` on readback. When dimensions match and any pixel differs in R, G or B by more than `N`, `brr_replay`
writes `<stem>.diff.png` beside `FRAME.png` (or beside `REF.png` when `--out` is omitted). Matching pixels show the
reference dimmed to quarter brightness; differing pixels are bright red.

Exit codes:

- `0`: pass.
- `1`: mismatch with the golden reference image (different dimensions or pixels beyond tolerance).
- `2`: invalid arguments, a capture that is unreadable, truncated or has an out-of-range memory record, no frame
  flipped, renderer failure, or PNG I/O error.
- `3`: the two replay runs produced different frames.

## Recording and inspecting capture files

A capture records every hook call the renderer receives and every slice of guest memory the renderer reads during those
calls. Guest-memory reads are written as `BRR_REC_MEMORY` records immediately before the hook record that read them.
Flips are written when the render thread processes them (after any guest-memory read they trigger), and tile changes
are written as `BRR_REC_TILE` records when the render thread applies them (followed by a `BRR_REC_MEMORY` record if a
concurrent walker write had to be restored on top of flushed targets), so replaying the records in order reproduces
the live inputs. `brr_replay` applies each `BRR_REC_FLIP` and `BRR_REC_TILE` at its record before reading the next
record. Because `brr_replay` skips unknown record types, adding `BRR_REC_TILE` keeps `BRR_CAPTURE_VERSION` at `1`.

An `NV0039` copy records its source and destination spans (or tile windows, when a side touches a tile; see "Tiled
main memory") after writing back overlapping render targets and before writing guest memory. It records nothing it
writes, because replay executes the copy again. `brr_replay` stores guest memory as one array per location (local and
main) up to the furthest recorded byte (unrecorded bytes below it read as 0), so bytes loaded from `BRR_REC_MEMORY`
records and bytes written by the renderer share the same buffer. `brr_replay` refuses records with an unknown location
or past RSX memory (256 MB for local memory, 512 MB of IO space for main memory).

Every draw records the guest memory that it reads (its vertices, indices and fragment program), even when the bytes are
the same as at the draw before.

Before a clear or a draw into a render target, or a flip that shows one, the renderer checks the target's guest memory
for writes by something else (see "The page-write watch"). Each check that reads memory reads the target's whole memory,
and a capture records all of it: about 3.7 MB for one `1280x720` `A8R8G8B8` target. Without `ps3recomp`'s page-write
watch, every check reads memory, so these captures grow by that much for each target of every draw.

To record a capture when running `ps3recomp_host` or a game port linked with `baiser_rsx_ps3recomp`, set the
`BRR_CAPTURE` environment variable to the output path before starting the program (for example,
`BRR_CAPTURE=frame.brrc`).

Guest memory is copied into the file 64 KiB at a time through a buffer of the renderer's own. A port may commit guest
memory only when an exception handler sees it touched, and on Windows a file write straight from such a page can fail
without calling the handler. When a write to the file fails, for example because the disk is full, the renderer prints
`[brr] capture write failed; stopping capture` and records nothing more.

From C code, `brr_desc.capture_path` (in [include/brr/brr.h](../include/brr/brr.h)) controls recording:

- a non-empty path records to that file;
- `NULL` reads the `BRR_CAPTURE` environment variable and records to that path if non-empty (this is what
  `src/ps3recomp_glue.c` passes);
- `""` (empty string) disables recording even when `BRR_CAPTURE` is set.

A capture file is little-endian. It starts with an 8-byte header (`BRR_CAPTURE_MAGIC` = `"BRRC"`,
`BRR_CAPTURE_VERSION` = `1`), followed by 4-byte-padded records (`type`, `nwords`, `nbytes`, `uint32_t words[nwords]`,
and `uint8_t bytes[nbytes]`). [include/brr/capture.h](../include/brr/capture.h) defines eleven record types:

- `BRR_REC_METHOD` (`method`, `arg`): one decoded RSX method.
- `BRR_REC_FLIP` (`buffer_id`): a display flip.
- `BRR_REC_DISPLAY_BUFFER` (`id`, `location`, `offset`, `pitch`, `width`, `height`): a display-buffer registration.
- `BRR_REC_MEMORY` (`location`, `offset`, plus raw bytes): guest memory read by the renderer.
- `BRR_REC_SYNC` (`site`, `arg`): a synchronisation point before a guest-visible write or user command.
- `BRR_REC_REPORT` (`type`, `offset`, `walker_value`): a `GET_REPORT` query (for example, an occlusion query).
- `BRR_REC_GUEST_READ` (`location`, `offset`, `pitch`, `row_bytes`, `rows`): a CPU copy `ps3recomp`'s walker is about
  to read from RSX memory.
- `BRR_REC_GUEST_WROTE` (`location`, `offset`, `pitch`, `row_bytes`, `rows`): a CPU copy `ps3recomp`'s walker wrote
  into RSX memory.
- `BRR_REC_GUEST_WROTE_EA` (`ea`, `size`): an SPU (PS3 co-processor) DMA write to guest effective address `ea`.
- `BRR_REC_IDLE` (`why`): the end of a FIFO drain pass.
- `BRR_REC_TILE` (`index`, `location`, `offset`, `size`, `pitch`, `bank`): a tile binding or unbinding (the six words
  passed to the `tile` hook, recorded when the render thread applies it).

Because captures include the guest memory bytes the renderer read, captures recorded from a game contain game data and
must not be committed to this repository.

## Building with `ps3recomp`

Integration with `ps3recomp` targets commit `e85647a33ce5f9391788f0e3f52ab395a7fe6a89` (`e85647a`).

1. Apply both patches from `patches/ps3recomp/` to a `ps3recomp` checkout at `e85647a`. See
   [patches/README.md](../patches/README.md) for the `git apply` commands.
2. Configure this repository with `-DBRR_PS3RECOMP_DIR=<path-to-ps3recomp>` using `clang-cl` (`ps3recomp` builds only
   with `clang-cl` on Windows):

   With the Visual Studio `ClangCL` toolset (requires Visual Studio's "C++ Clang tools for Windows" component):

   ```sh
   cmake -S . -B build-ps3recomp -T ClangCL -DBRR_PS3RECOMP_DIR=<path-to-ps3recomp>
   cmake --build build-ps3recomp --config Release
   ctest --test-dir build-ps3recomp -C Release
   ```

   Or with Ninja from a Visual Studio Developer Command Prompt:

   ```bat
   cmake -S . -B build-ps3recomp -G Ninja ^
     -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl ^
     -DCMAKE_BUILD_TYPE=Release -DBRR_PS3RECOMP_DIR=<path-to-ps3recomp>
   cmake --build build-ps3recomp
   ctest --test-dir build-ps3recomp
   ```

To configure from `ps3recomp` (or a game port) instead, use `clang-cl` and pass `-DPS3RECOMP_RSX_BAISER=ON` and
`-DPS3RECOMP_BAISER_DIR=<path-to-BaiserRSXRenderer>`. In that direction, `ps3recomp`'s CMake sets
`BRR_BUILD_TESTS=OFF` and links `baiser_rsx_ps3recomp` into `ps3recomp_runtime`.

Adding `ps3recomp` builds the `baiser_rsx_ps3recomp` glue library (`src/ps3recomp_glue.c`). When `BRR_BUILD_TESTS` is
`ON`, it also enables two extra CTest tests:

- **`ps3recomp_host_clear`**: runs `ps3recomp_host` (ps3recomp's synthetic test harness) with `BRR_HEADLESS=1`, testing
  its default clear scene through `ps3recomp`'s FIFO walker, `rsx_raw_hooks` and this renderer.
- **`patch_hooks_header`**: verifies that `include/brr/rsx_raw_hooks.h` and `<ps3recomp>/libs/video/rsx_raw_hooks.h`
  are byte-for-byte identical.

Setting `BRR_HEADLESS=1` (any non-empty value not starting with `0`) tells `brr_backend_init` in `src/ps3recomp_glue.c`
to create the renderer without a window. Flips then fill only the offscreen front frame read by `ps3recomp_host`
(`brr_backend_readback_center`).

**Windows-only for now:** `PS3RECOMP_RSX_BAISER` stops with a CMake error off Windows. On Linux and macOS, `ps3recomp`
currently links SDL2, whose C symbols clash with SDL3. Support off Windows waits until `ps3recomp` moves from SDL2 to
SDL3.

### The page-write watch

Before a clear or a draw into a render target, or a flip that shows one, the renderer checks whether something else
(such as the game's PPU code or an SPU) wrote the target's guest memory since the renderer last looked. It then loads
the rows that changed into the target. `ps3recomp`'s page-write watch (`runtime/memory/vm_watch.h`) can make that check
cheap. The watch is off unless the environment variable `PS3RECOMP_VM_WRITE_WATCH` is set to `1` before the program
starts.

- **With the watch on**, `brr_backend_init` in `src/ps3recomp_glue.c` passes it to the renderer as `brr_desc.watch`
  and `brr_desc.clean_since`. While the watch says nothing has written a target's memory pages since the last look,
  the check reads no guest memory. When it says something has, the check reads and hashes the memory as below.
- **With the watch off**, every check reads the target's whole memory and compares a hash of each row with the hash
  from the last look. The result is the same, but each check costs a read of the whole target, and a capture records
  all of that memory at each check (see "Recording and inspecting capture files").

Drawing needs the watch for speed, because every draw checks each of its targets. With the watch off, one check of a
`1280x720` target takes about 0.5 ms, so a thousand draws into such a target take about half a second for the checks
alone.

## Current status

Step 1 ("Skeleton" in [docs/plan.md](plan.md)), the first five parts of step 2 ("Render targets and memory": colour
targets, depth and stencil targets, swizzled render targets, `NV0039` copies and subchannel bindings, then tiled main
memory) and the completed parts of step 3 (the program decoders, HLSL emitter, DXC helper, drawing and shader disk
cache) implement the following.

- FIFO subchannel tracking via `SET_OBJECT` (method 0) across all eight subchannels, starting from the default
  bindings of `libgcm` (the PS3's low-level RSX graphics library; see "Subchannel bindings and NV0039 copies").
- `NV0039` memory-to-memory copies on the CPU, kept in step with render targets on both sides and routed through bound
  main-memory tiles (see "Subchannel bindings and NV0039 copies" and "Tiled main memory").
- Up to 15 bound tiles over main memory (indices 0-14), with render targets, loads, write-back and `NV0039` copies
  going through them (see "Tiled main memory").
- Colour clears (`CLEAR_SURFACE` with all four RGBA channels enabled), clipped to the intersection of the scissor
  rectangle and the surface clip (and, for a swizzled surface, its size).
- Depth and stencil clears (bit 0 and bit 1 of `CLEAR_SURFACE`'s argument, together or alone) into the zeta
  surface, over the same area as colour clears (see "Depth formats").
- Draws with the game's own vertex and fragment programs: every primitive and every source of vertices except indices
  sent through the command stream, with depth, stencil, blending, culling, depth offset and colour masks. Textures read
  as white for now (see "Drawing" and "Not implemented yet").
- Up to four colour targets per clear or draw (multiple render targets, MRT).
- Antialiased linear surfaces held at sample resolution, with pixel-space scissor coordinates scaled to sample
  resolution.
- Up to 64 render targets in all, colour and depth, linear, swizzled or tiled, each up to `8192x8192`, each held in an
  SDL3 texture format chosen for its RSX format (see "Colour formats", "Depth formats", "Swizzled surfaces" and "Tiled
  main memory"). Clears and draws create targets.
- Flips and present for up to 8 display buffers, each up to `4096x4096` (see "Display buffers").
- Decoders for the game's vertex and fragment programs, with a disassembler. Every draw runs both decoders (see "Shader
  programs").
- An emitter that writes a decoded program as HLSL (Direct3D's shader language), and a helper program
  (`brr_shader_compiler`) that runs DXC to compile the HLSL for Direct3D 12 or Vulkan with a per-compile time limit.
  Draws can reuse compiled shaders across runs with the optional disk cache (see "Shaders and pipelines").

### Render targets and guest memory

A target is identified by its location (local or main memory) and its offset. The rules below apply to colour and
depth targets alike, except where a rule says otherwise.

- **Loading.** A new target is loaded from its guest memory, or cleared to 0 where that memory is not mapped.
- **Checks.** Before a clear or a draw into a target, or a flip that shows it straight from the GPU, the renderer
  reloads the rows that something else wrote since it last looked (see "The page-write watch").
- **Drawn pixels.** For each row of a target, the renderer keeps the span of pixels, from the leftmost to the
  rightmost, that the GPU drew and guest memory doesn't have yet. Write-back copies only those spans. A draw counts the
  whole rectangle that it may touch as drawn (see "Viewport, clip and depth range"), not only the pixels that its
  shapes cover.
- **Labels and reports.** The `sync` hook runs before each label, report, notify or reference write, and before each
  GCM user command: the points the game can order against GPU output. At each `sync`, the renderer writes back
  every target in main memory and every local target of at most 4096 pixels (samples, for an antialiased target).
  It then waits until the GPU has finished all submitted work. The walker makes the write after the hook returns.
- **Walker reads.** Before a walker CPU copy reads guest memory (the `guest_read` hook), the renderer writes back the
  targets over that memory. Larger local targets are written back only here, before an `NV0039` copy (see "Subchannel
  bindings and NV0039 copies"), when a flip or another surface needs their memory, or before a draw reads vertices,
  indices or a fragment program from it.
- **Walker writes.** After a walker CPU copy writes guest memory (the `guest_wrote` hook), the targets over that
  memory take the written pixels. In a row where the GPU drew something, a target takes only the written pixels. In
  a row where it drew nothing, it takes the whole row from guest memory. After 64 uploads for one write, the rest of
  the write goes up as one rectangle.
- **SPU writes.** The `guest_wrote_ea` hook only records SPU writes in a capture. The next check of a target over
  that memory finds them; `ps3recomp`'s page-write watch sees SPU DMA writes too, so with the watch on that check
  is not skipped.
- **Other surfaces over a target.** When a clear or a draw names a surface at a target's offset with another format,
  pitch or layout (linear versus swizzled), or a swizzled surface of another size, or a surface that overlaps another
  target's memory, the renderer writes those targets back and drops them. The new surface is then loaded from guest
  memory, so it sees what the GPU drew into the old targets.
- **Growing.** When a clear or a draw names a wider or taller linear surface at a target's offset with the same format
  and pitch, the target grows. It keeps what the GPU drew, and the new part is loaded from guest memory. A linear depth
  target can't grow that way, because SDL3 on Direct3D 12 can't copy part of one depth texture into another. Instead,
  the renderer writes it back, drops it, and makes a new one from guest memory, at the larger width and the larger
  height of the old and new sizes. A swizzled target never grows: its Morton layout depends on its width and height,
  so a surface of another size writes the old target back and drops it, as above.
- **`WINDOW_OFFSET`** (`0x02B8`, x in bits 0-15 and y in bits 16-31) moves where the surfaces of clears and draws
  start in memory. The renderer adds y rows and x pixels to the offset of each colour surface and of the depth surface.
  It counts in pixels, so on an antialiased surface each step covers a whole pixel's samples (see "Open questions" in
  [docs/plan.md](plan.md)). The rule comes from RPCS3 (`RSXGraphEngine.cpp`), which found a game that declares its
  surfaces with this register alone.
- **GPU memory.** The renderer records GPU work into an SDL3 **command buffer** and submits it as one batch. SDL3 frees
  a released texture or transfer buffer only when the command buffer that uses it finishes. The renderer releases them
  often: each load from guest memory creates a transfer buffer (and, for a depth target, two textures) and releases them
  at once, write-back releases the textures it packs depth into, and a target that is dropped or grows releases its old
  texture. Draws add their vertices, indices and uniform data. The renderer adds up these bytes for the open command
  buffer and submits it once they pass 256 MB (`BRR_CMD_BUDGET` in `src/brr.c`). It also counts the bytes of submitted
  command buffers in lots: a lot ends when it passes 256 MB, and the renderer then waits until the GPU has finished the
  lot before it. At most two lots are therefore in flight, and a long run of loads or draws can't use up GPU memory.

Known limits:

- A row is the unit of a check. If something else writes a row the GPU drew into before that row is written back,
  the next check loads the whole row from guest memory, and the GPU's pixels in that row are lost. If the write-back
  comes first, it copies only the drawn span, and the next check loads the row with both.
- When one walker write needs more than 64 uploads, the last rectangle can also overwrite pixels the GPU drew that
  the write did not touch.
- The unused bits of an X format (such as `X8R8G8B8`) are set only in guest memory. The target itself keeps the alpha
  that the draws wrote until its rows are loaded from guest memory again. A blend that uses the destination's alpha can
  therefore differ.
- There are at most 64 targets (`BRR_MAX_TARGETS`). A target goes only when another one overlaps it or a tile over it
  changes. Clears and draws to a 65th place are skipped with a one-time warning.

### Display buffers

A flip shows a display buffer straight from a render target only when the target is linear or tiled, has the display
buffer's location, offset and pitch, covers its width and height, and is `A8R8G8B8`, `X8R8G8B8_Z8R8G8B8` or
`X8R8G8B8_O8R8G8B8`. Otherwise the renderer writes back the targets over the display buffer's memory and reads the
frame from guest memory as big-endian A8R8G8B8. A display buffer has only a linear pitch and no swizzle mode, so a
flip over a swizzled target shows guest memory row by row as it lies. A display buffer in main memory that no matching
target holds is also read linearly, ignoring tiles (`ps3recomp` passes local display buffers only, so this can only
occur in hand-made captures). Either way, the frame's alpha is ignored.

### Colour formats

Each colour target is held in an SDL3 texture format with the same bits as its RSX format. In guest memory, a pixel
is one big-endian word: 8, 16 or 32 bits wide. The two float formats store one big-endian word per component instead,
in the order X, Y, Z, W. The texture holds the same words in little-endian byte order. The **X formats**
(`X1R5G5B5_*`, `X8R8G8B8_*`, `X8B8G8R8_*`) have unused bits; write-back sets them to 0 for the `Z` variants and to 1
for the `O` variants. If the GPU cannot render to a format, the renderer prints an error on `stderr` and does not
create the target.

| RSX format (`SURFACE_FORMAT`) | Value | Bytes per pixel | SDL3 texture format | Clears |
|---|---|---|---|---|
| `X1R5G5B5_Z1R5G5B5` | 1 | 2 | `B5G5R5A1_UNORM` | Yes |
| `X1R5G5B5_O1R5G5B5` | 2 | 2 | `B5G5R5A1_UNORM` | Yes |
| `R5G6B5` | 3 | 2 | `B5G6R5_UNORM` | Yes |
| `X8R8G8B8_Z8R8G8B8` | 4 | 4 | `B8G8R8A8_UNORM` | Yes |
| `X8R8G8B8_O8R8G8B8` | 5 | 4 | `B8G8R8A8_UNORM` | Yes |
| `A8R8G8B8` | 8 | 4 | `B8G8R8A8_UNORM` | Yes |
| `B8` | 9 | 1 | `R8_UNORM` | Yes |
| `F_W16Z16Y16X16` | 11 | 8 | `R16G16B16A16_FLOAT` | No |
| `F_W32Z32Y32X32` | 12 | 16 | `R32G32B32A32_FLOAT` | No |
| `F_X32` | 13 | 4 | `R32_FLOAT` | Yes |
| `X8B8G8R8_Z8B8G8R8` | 14 | 4 | `R8G8B8A8_UNORM` | Yes |
| `X8B8G8R8_O8B8G8R8` | 15 | 4 | `R8G8B8A8_UNORM` | Yes |
| `A8B8G8R8` | 16 | 4 | `R8G8B8A8_UNORM` | Yes |

A clear writes the bits of `COLOR_CLEAR_VALUE` as one pixel of the surface's format: the low 16 bits for a 16-bit
format, the low 8 bits for `B8`, and all 32 bits for a 32-bit format (as a 32-bit float for `F_X32`).

Draws can write every format in the table except `B8`. The RSX writes the blue output to a `B8` surface, but the
target's texture holds one red channel, so the renderer skips these draws. A target of one of the two wide float formats
(`F_W16Z16Y16X16` and `F_W32Z32Y32X32`) can only come from a draw, because clears of them are skipped.

### Depth formats

Four registers set the zeta surface: `DMA_ZETA` (`0x0198`) gives its location, `SURFACE_ZETA_OFFSET` (`0x0214`) its
offset, `SURFACE_PITCH_Z` (`0x022C`) its linear pitch (ignored for a swizzled surface), and the depth field of
`SURFACE_FORMAT` (`0x0208`, bits 5-7) its format. When bit 12 of `CONTROL0` (`0x03B0`) is set, the depth is a float.
A depth target is sized like a colour target: a linear one reaches the right and bottom edges of the surface clip,
while a swizzled one uses the `2^lw` x `2^lh` size from `SURFACE_FORMAT` (see "Swizzled surfaces"). When the depth
field is neither 1 nor 2, there is no depth surface, and the depth and stencil part of a clear does nothing.

| RSX depth format | Depth field | Float depth | Guest word (big-endian) | SDL3 texture format |
|---|---|---|---|---|
| `Z16` | 1 | No | u16: unorm16 depth | `D16_UNORM` |
| `Z16` | 1 | Yes | u16: E4M12 depth | `D32_FLOAT` |
| `Z24S8` | 2 | No | u32: unorm24 depth in bits 31-8, stencil in bits 7-0 | `D24_UNORM_S8_UINT`, or `D32_FLOAT_S8_UINT` where the GPU lacks `D24_UNORM_S8_UINT` |
| `Z24S8` | 2 | Yes | u32: E8M16 depth in bits 31-8, stencil in bits 7-0 | `D32_FLOAT_S8_UINT` |

A depth target holds a guest word's stencil byte as its stencil, and the word's depth bits `d` as follows:

- **Unorm depth** (unsigned normalised: `n` bits that stand for 0 to 1) as `d / (2^n - 1)`, with `n` = 16 for `Z16`
  and 24 for `Z24S8`.
- **E4M12** (16-bit float depth with no sign bit: a 4-bit exponent `E`, a 12-bit mantissa `M` and bias 16) as its
  exact value, `2^(E-16) * (1 + M/4096)`, or `M * 2^-27` when `E` is 0. The largest value, `0xFFFF`, is just
  below 1. Write-back stores depth of 1 or more as `0xFFFF`, as a PS3 does.
- **E8M16** (24-bit float depth: the bits of a positive 32-bit float shifted right by 7, which leaves an 8-bit
  exponent and 16 mantissa bits) as the float whose bits are `(d << 5) + 0x00800000`. E8M16 reaches values above 1
  and infinity, but the host keeps depth only in the range 0 to 1, so the target can't hold the value itself. The
  floats it holds instead keep the guest values' order, are never denormal (a GPU may flush a denormal to 0), and
  are all below 2^-62. All 2^24 values therefore come back exact, including infinity. Draws can't write depth in this
  form yet, so the renderer skips a draw that tests depth or stencil on such a surface.

A clear writes the bits of `ZSTENCIL_CLEAR_VALUE` as they are: the low 16 bits for `Z16`, and for `Z24S8` bits 31-8
as depth and bits 7-0 as stencil. This holds for the float formats too. A clear of only the depth or only the
stencil keeps the other. `Z16` has no stencil, so a stencil-only clear of `Z16` does nothing.

SDL3's own copies between textures and transfer buffers (the buffers that carry data between the CPU and the GPU)
don't work for depth textures. On Vulkan, SDL3 copies a texture's depth and stencil together, which Vulkan
forbids. On Direct3D 12, it can copy depth only as whole subresources (here, whole textures), not the rectangles
that loads and write-back move. So the renderer moves depth and stencil with its own shaders (see "Rebuilding the
renderer's shaders"):

- **Clear:** one draw over the clear's area writes the depth from a uniform and the stencil byte through the
  stencil reference.
- **Load:** the CPU turns each guest word into a host depth value and a stencil byte, and uploads them as an
  `R32_FLOAT` texture and an `R8_UNORM` texture. One draw writes the depth into the target and sets the stencil
  to 0. For `Z24S8`, eight more draws each set one stencil bit where the stencil byte has it, through the stencil
  write mask.
- **Write-back:** one draw turns the depth into guest bits in an `R32_UINT` texture (`src/shaders/pack.frag.hlsl`).
  For `Z24S8`, eight more draws read the stencil back one bit each: an `EQUAL` stencil test passes only where the
  bit is set, and additive blending adds the bit's value into an `R8_UNORM` texture. The renderer downloads both
  textures and packs them into guest words on the CPU.

The shaders are built only as DXIL (Direct3D 12) and SPIR-V (Vulkan). On a GPU backend that accepts neither, such
as Metal, the first depth or stencil clear, or the first draw, prints this on `stderr`:
`[brr] this GPU driver takes neither DXIL nor SPIR-V; draws and depth and stencil clears are skipped`.
The colour part of a clear still runs.

Known limits of depth targets:

- Write-back sends back, in each row, the span from the first to the last pixel that clears and draws covered. A `Z16`
  value loaded from guest memory goes back where it lies inside such a span without being replaced: between two clears
  in one row, where a walker CPU copy wrote into a cleared row, or in a part of a draw's rectangle where the draw wrote
  no depth. The `memory` test checks the first case for every 16-bit value. In a `Z24S8` target, a clear of only the
  depth or only the stencil writes the other half back as it was loaded; the `memory` test checks that path too.
- Unorm depth comes back exact only if the GPU converts between float and unorm exactly for these values: from
  float to unorm when a draw writes depth into a `D16_UNORM` or `D24_UNORM_S8_UINT` target, and back when
  write-back reads it. On the one GPU tested, with Direct3D 12 and with Vulkan, a one-off run (not in the
  repository) took all 2^24 `Z24S8` depth values, unorm and float, through the GPU and back exactly. The `memory`
  test checks 65536 of these `Z24S8` values, and every `Z16` value. The software devices WARP and lavapipe (see
  "CI without a GPU" in [docs/plan.md](plan.md)) have not run the `memory` test yet; the first CI runs on them are
  to check it.
- A draw's depth can fall between two guest values. In a `D16_UNORM` or `D24_UNORM_S8_UINT` target, the GPU rounds it
  when it writes it. A target held as 32-bit float keeps the unrounded value, so later depth tests compare with that
  value, and write-back rounds it to the nearest guest value (`src/shaders/pack.frag.hlsl`). How the RSX rounds 24-bit
  float depth is an open question in [docs/plan.md](plan.md).

### Swizzled surfaces

Unlike a linear surface stored row by row with a pitch between rows, a **swizzled** surface packs its pixels into one
contiguous block in 2D **Morton order** (Z-order) so nearby 2D pixels sit close together in memory.

In RSX registers, a swizzled surface is `SURFACE_FORMAT` (`0x0208`) type 2 (bits 8-11). Its width and height are
`2^lw` and `2^lh`, where `lw` is bits 16-23 and `lh` is bits 24-31 of `SURFACE_FORMAT`. Clears and draws clip to the
intersection of the scissor rectangle, the surface clip and that `2^lw` x `2^lh` size. The renderer ignores surface
pitches, so guest memory holds one packed block of `width * height * bytes per pixel` bytes. Each pixel's index in the
block interleaves the bits of its `(x, y)` coordinates from the lowest bit up (an `x` bit, then a `y` bit) while both
axes have bits left, then appends the longer axis's remaining bits in order (`brr_swizzle_masks`, `brr_deposit` and
`brr_extract` in `src/surface.c`). Because `SURFACE_FORMAT` has one layout type field for both colour and depth, the
depth (zeta) surface is swizzled whenever the colour surface is, at the same `2^lw` x `2^lh` size with its own pixel
size (2 bytes for `Z16`, 4 bytes for `Z24S8`).

Each swizzled target keeps a host copy of its guest memory with rows in linear order, so row hashing and drawn-span
tracking work just as for linear targets:

- **Loads and checks.** Loading a new swizzled target, or checking it for external writes (when the page-write watch
  is off or reports writes; while the watch reports the pages clean, no memory is read), reads the swizzled block from
  guest memory and deswizzles all rows into the host copy.
- **Write-back.** Write-back reads the swizzled block without recording a capture entry, deswizzles the rows covering
  the vertical span of drawn rows into the host copy (so row hashes can be checked and updated), writes each drawn
  row's drawn pixel span into the copy, and scatters only those drawn pixels back to their Morton-order positions in
  guest memory.
- **Walker CPU writes.** For a walker CPU write into a swizzled target, each contiguous byte range overlapping the
  target splits into aligned runs of `2^k` pixels (starting at a pixel index divisible by `2^k`, at most two runs of
  each size per contiguous range). Varying only the low `k` index bits covers a full rectangle of `(x, y)` pixels in
  Morton order, so each run uploads as a rectangle on the surface. The renderer reads and deswizzles the swizzled
  block once per write, at the first rectangle that lands in the target. A capture therefore records the block once,
  and a strided write whose bounding span overlaps the target but whose individual row runs all miss it reads nothing.
- **Aliasing and flips.** Because the Morton layout depends on the width and height, a swizzled target never grows: a
  surface at the same offset with another swizzled size, or switching between linear and swizzled, writes the old target
  back and drops it. A flip of a display buffer over a swizzled target writes the target back and reads guest memory
  row by row (see "Display buffers").

Known limits of swizzled surfaces:

- Antialiased swizzled surfaces, swizzled surfaces larger than `8192x8192` (`lw` or `lh` above 13) and swizzled
  surfaces moved by `WINDOW_OFFSET` are not implemented; clears of them and draws to them are skipped whole, depth and
  stencil included.
- Swizzled surfaces of formats wider than 4 bytes (`F_W16Z16Y16X16` and `F_W32Z32Y32X32`, which also have no clears yet)
  are not implemented, and draws to them are skipped, because the 4-byte swizzle unit for wide texels (see "Hardware
  facts" in [docs/plan.md](plan.md)) is not coded yet.
- The `2^lw` x `2^lh` size from `SURFACE_FORMAT` sets the Morton layout and bounds the surface. No source settles what
  the RSX does when the surface clip is smaller than that size, which changes where pixels land in guest memory: RPCS3
  takes the clip as the size, while Mesa's nv30 driver sets both to the same power of two (see "Open questions" in
  [docs/plan.md](plan.md)).
- The renderer uses render-target offsets as written to the RSX registers, without rounding. Mesa's nv30 driver
  (`src/gallium/drivers/nouveau/nv30/nv30_state_validate.c`) notes that the hardware rounds render-target offsets down
  to 64 bytes, and the driver clears the low 6 bits of the colour and depth offsets for linear and swizzled targets.

### Subchannel bindings and NV0039 copies

The RSX FIFO has eight numbered subchannels (0-7). Each method encodes a 3-bit subchannel number `(method >> 13) & 7`
and a method offset `method & 0x1FFC`. `hook_method` tracks `SET_OBJECT` (method 0), which binds a 32-bit object handle
to a subchannel, and routes later methods on that subchannel to the engine of the bound object (`object_of` in
`src/brr.c`). Until a `SET_OBJECT` arrives, the default bindings from `libgcm` (the PS3's low-level RSX graphics
library) apply:

- subchannel 0: 3D engine (`NV4097`, handle `0x31337000`);
- subchannel 1: memory-to-memory copy (`NV0039`, `0x31337303`);
- subchannel 2: unbound;
- subchannel 3: linear 2D surface (`NV3062`, `0x313371C3`);
- subchannel 4: swizzled 2D surface (`NV309E`, `0x31337A73`);
- subchannel 5: inline image upload (`NV308A`, `0x31337808`);
- subchannel 6: scaled image copy (`NV3089`, `0x3137AF00`);
- subchannel 7: driver object (`0xCAFEBABE`, whose methods the walker runs).

When `SET_OBJECT` names an unknown object handle, the renderer marks that subchannel unbound, prints a one-time warning
on `stderr`, and ignores later methods on that subchannel. Methods sent to subchannels bound to `NV3062`, `NV309E`,
`NV308A`, `NV3089` or the driver object are recorded in captures and left to `ps3recomp`'s walker. Unlike `ps3recomp`'s
walker, which by default routes both subchannels 0 and 1 to the 3D engine, this renderer starts from `libgcm`'s
bindings and follows `SET_OBJECT`. If a game binds `NV4097` to subchannel 1 with `SET_OBJECT`, the renderer routes
subchannel 1 to the 3D engine; if it sends 3D methods on subchannel 1 without a `SET_OBJECT`, the renderer treats them
as `NV0039` methods.

Because `ps3recomp`'s walker only logs `NV0039` methods and copies nothing, this renderer runs `NV0039` copies on the
CPU. Writing `BUFFER_NOTIFY` (`0x0328`) copies `LINE_COUNT` (`0x0320`) lines of `LINE_LENGTH` (`0x031C`) bytes from
`OFFSET_IN` (`0x030C`) to `OFFSET_OUT` (`0x0310`). Consecutive lines are separated by signed `PITCH_IN` (`0x0314`) and
`PITCH_OUT` (`0x0318`) bytes. `FORMAT` (`0x0324`) sets the source byte stride in bits 0-7 and the destination byte
stride in bits 8-15 (each 1-4: one byte is read every in-stride bytes and written every out-stride bytes). `DMA_IN`
(`0x0184`) and `DMA_OUT` (`0x0188`) select the source and destination memory locations using DMA handles `0xFEED0000`
(local memory) or `0xFEED0001` (main memory); they reset to main memory in and local memory out.

- **Render targets.** Before copying, the renderer writes back all render targets overlapping the source or destination
  span. Destination targets are written back too because a copy can overwrite part of a pixel or skip bytes with a
  stride, and updating a target afterwards uploads whole pixels from guest memory. After writing guest memory, targets
  overlapping the destination upload the copied bytes without recording extra capture reads.
- **Overlap.** When source and destination overlap (checked on host pointers), the renderer reads the whole source into
  a temporary buffer before writing the destination. This matches RPCS3; actual hardware behaviour on overlap is an
  open question in [docs/plan.md](plan.md).
- **Refused copies.** A `LINE_LENGTH` or `LINE_COUNT` of 0 does nothing. Invalid parameters skip the copy with a
  one-time warning: a non-memory DMA handle, a stride outside 1-4, more than 64 MB copied (`LINE_LENGTH * LINE_COUNT`),
  a source or destination byte span over 64 MB, or a span outside the 4 GB offset range (below 0 or past 4 GB).
  Unmapped guest memory skips the copy with a separate one-time warning. Per PSL1GHT's `rsxSetTransferData`, `libgcm`
  splits transfers into at most 2047 lines of at most `0x3FFFFF` bytes with pitches within `+-32768`, so valid copies
  stay well under 64 MB.

`NV3062`, `NV309E`, `NV308A` and `NV3089` stay walker CPU copies until the 2D engines move to the GPU.

### Tiled main memory

A game can bind up to 15 **tiles** (indices `0-14`) over main memory with `cellGcmSetTile`. Inside a bound tile, the
RSX does not store rows linearly: it divides the range into 64-row **bands** (`64 * pitch` bytes each), splits each
band into 256-byte x 64-row (16 KB) blocks, and interleaves groups of four blocks (64 KB) across four memory **banks**
(`0-3`). Within each block, the low 5 bits of the offset stay unchanged, so aligned 32-byte runs remain contiguous in
guest memory. Because the CPU (PPU) and SPUs still read and write raw bytes at their physical addresses, the renderer
must translate addresses through any bound tile whenever it loads, checks, writes back or copies tiled main memory;
otherwise pixels and data are scrambled. Under `ps3recomp`'s model (not a recorded hardware test), tiles over RSX
local memory change nothing the CPU or SPUs see, so the renderer ignores local tiles.

Address translation uses `ps3recomp`'s `rsx_tile_address` formula (MIT, derived from envytools' model, MIT), vendored
unchanged as `third_party/ps3recomp/rsx_tiling.h` from `ps3recomp` `e85647a` (the renderer uses only `rsx_tile`,
`rsx_tile_address` and their two constants). It matches a PS3 hardware dump of tiled main memory at pitch 8192 across
banks `0-3` (see "Hardware facts" in [docs/plan.md](plan.md)).

- **Hook and queueing.** Guest PPU threads call `rsx_raw_hooks.tile` with `(index, location, offset, size, pitch,
  bank)`; a `size` or `pitch` of 0 unbinds that slot, and indices `15` and above are ignored. In `ps3recomp`,
  `gcm_tile_publish` updates the walker's tile table first and then calls `tile` under the lock that orders
  display-buffer updates, passing `cellGcmSetTile`'s stored `bank` value (which the renderer masks to `0-3`).
  `rsx_raw_hooks_set` replays already-bound tiles when the hook table is installed. Because `tile` runs on guest PPU
  threads, the renderer queues the latest arguments for each tile index and applies them on the render thread at its
  next call (`method`, `sync`, `guest_read`, `guest_wrote`, `idle`, `brr_present` or `brr_read_frame`).
- **Validation.** Local tiles and tiles with `size` or `pitch` 0 unbind the slot silently. Any other main-memory tile
  is taken as unbound with a one-time warning unless:
  - its `offset` and `size` are multiples of 64 KB (`CELL_GCM_TILE_ALIGN_OFFSET` and `CELL_GCM_TILE_ALIGN_SIZE`);
  - its `pitch` is valid for `cellGcmSetTile` (512 bytes to 64 KB: 1, 3, 5, 7 or 13 times a power of two times 256);
  - it ends at least one 64-row band (`64 * pitch` bytes) below 4 GB, so block numbers in the address formula do not
    wrap 32 bits.

  `ps3recomp`'s own tile table (`rsx_tiling_set`) keeps any main-memory tile with a non-zero size and pitch, so its
  walker goes through a misaligned tile or one ending near 4 GB; its `rsx_tile_address` finds no place for any byte of
  a tile whose pitch `cellGcmSetTile` does not take.
- **Tile changes and concurrent walker writes.** When the render thread applies queued changes, it writes back
  (through the old tiles) and drops every render target overlapping the old or new range of any tile that actually
  changed, so those targets reload through the new tiles when next used. Because `gcm_tile_publish` updates the
  walker's tile table before calling the renderer's `tile` hook, a walker CPU write (`guest_wrote`) can arrive while
  the tile change is still queued, having already written bytes through the new tiles. For a main-memory walker write
  whose window overlaps a drawn target that the tile change is about to flush, the renderer saves the walker's written
  rows through the new tiles first, flushes and drops the affected targets through the old tiles, installs the new
  tiles, writes the saved rows back through the new tiles, and records that guest-memory window after `BRR_REC_TILE`
  so replay restores the walker's bytes on top of the flushed targets too.
- **Render targets and windows.** A render target whose linear rows touch a bound main-memory tile keeps a host copy
  of its rows in RSX-view order (`pitch` bytes apart), filled from and written back to guest memory in aligned 32-byte
  runs through `rsx_tile_address`. The guest bytes it touches form its **window**: the target's linear byte range,
  widened over each touched tile to whole 64-row bands rounded out to 64 KB (the four-block bank group) and clamped to
  that tile. Mapping checks, the page-write watch, guest-memory reads and capture records all operate on that window.
  Loads and external-write checks read the window once, extract rows into the host copy, and hash each row just as for
  linear and swizzled targets; write-back writes only drawn pixel spans back through the tile. A tiled colour target
  grows in place if the grown size stays tiled, fits in 4 GB and has a mapped window; otherwise the old target is
  written back and dropped. A target touching a tile is skipped with a one-time warning if its rows overlap, its range
  or window exceeds 4 GB, or its window is unmapped. A flip shows a matching tiled target straight from its GPU
  texture (see "Display buffers").
- **`NV0039` copies.** When an `NV0039` copy's source or destination touches a tile, mapping checks and capture
  records cover each side's window. After flushing overlapping targets, the renderer reads every source line through
  the tile into a temporary buffer (so overlapping source and destination see the original source), then reads,
  updates and writes back each destination line through the tile (keeping bytes skipped by a destination stride
  intact), and uploads the copied bytes into targets over the destination.

Known limits of tiled main memory:

- Swizzled surfaces over a tile are not drawn (skipped with a one-time warning).
- A main-memory display buffer with no matching render target is read linearly, ignoring tiles (`ps3recomp` passes
  local display buffers only, so this can occur only in hand-made captures).
- Tile compression is not implemented (the `tile` hook carries no compression fields).
- Tiled `NV0039` copies of very many short lines are slow because each source and destination line goes through the
  tile address formula separately.

### Shader programs

The RSX runs two kinds of shader program, both written in its own microcode of 16-byte slots (four 32-bit words):

- A **vertex program** runs from the **transform program store**, a 544-slot memory on the RSX (slots 0-543). The
  game uploads slots into the store with RSX methods, and writes the slot to start at into `VP_START_FROM_ID`.
- A **fragment program** is read from guest memory. Bits 0-1 of `SHADER_PROGRAM` name the memory (1 local, 2 main),
  and the other bits give the byte offset. Its constants are **inline constants**: each is a slot of four floats
  placed right after the instruction that reads it.

The renderer decodes both kinds into one **intermediate form** (`src/program.h`): a list of instructions in which
every encoding detail is already worked out, so that code reading it never looks at raw bits. The HLSL emitter reads
this form (see "From a program to a host shader"). A later part of step 3 is to read it too: the interpreter shader (one
generic shader that runs any program until its compiled shader is ready). The renderer decodes both programs at the end
of every draw, with the default policy (see "Drawing").

- **Vertex programs.** `brr_vp_decode` starts at the slot in `VP_START_FROM_ID`. It decodes only the slots the
  program can reach: it follows jumps and calls and stops at `END`. A program that reaches slot 543 without `END`
  ends there and is flagged `NO_END`. A start past slot 543, or a branch to a slot past it, refuses the program: the
  decoder returns an error code and no program.
- **Fragment programs.** `brr_fp_decode` takes the bytes its caller fetched from `SHADER_PROGRAM`. It walks them slot
  by slot to the instruction with `END`, plus that instruction's inline-constant slot if it has one. If the bytes run
  out first, it returns `BRR_DECODE_NEED_MORE`, and the caller fetches more and calls again. It refuses a program with
  no `END` within 8192 slots. It also refuses an `IF`, `LOOP` or `REP` whose offsets are not on a slot boundary, do
  not point forward, or point past the end of the program.
- **The intermediate form.** Each instruction has an explicit operation, its operands in a fixed order for that
  operation, its own precision, saturate and scale, a predicate (the condition under which it writes), and, for
  texture operations, a kind (plain, projected, bias, LOD, gradient or bump environment) and a texture unit.
  Properly nested fragment `IF`/`ELSE`, `LOOP` and `REP` blocks become block markers. A fragment program whose blocks
  overlap, nest deeper than 64, or break outside a loop gets no markers and is flagged `UNSTRUCTURED`. A vertex jump
  or call keeps its target instruction. Each program also keeps the raw words of every decoded slot, and lists the
  inputs, outputs, registers, texture units and constants it uses.
- **Policy fields.** Some hardware rules are unsettled: the sources disagree on them or say nothing, and no PS3 test
  has decided them. Each such rule is one **policy field**. Its default and evidence live in one place, so a later
  hardware result changes one default. The fields are in two structs, and "Hardware facts" in [docs/plan.md](plan.md)
  lists every field of both:
  - `brr_policy` holds the rules that decoding depends on, such as which bits name a register. The decoders apply
    them, and nothing outside the decoders depends on the choice. Defaults: `brr_policy_default` (`src/program.c`);
  - `brr_hlsl_policy` holds nine rules about values, which decoding does not depend on, such as how a result is
    rounded. The HLSL emitter applies them. Defaults: `brr_hlsl_policy_default` (`src/hlsl.c`).
- **Ambiguity bits.** Each decoded program carries one **ambiguity bit** per `brr_policy` field. The bit is set when
  the field's other setting would decode this program differently, so the program depends on an unsettled rule. A
  fragment program also records which of the other instruction-boundary rules (`fp_data_slot`'s alternatives) would
  split its bytes into slots differently.
- **Identity.** Each program gets an **id**: a 64-bit FNV-1a hash of a **canonical stream** (canon), a copy of the
  program's words in a form that drops what should not tell two programs apart. The stream is kept so that two programs
  with the same id can be compared exactly. The shader cache does that; the dump compares ids only. The vertex stream
  counts slots from the program's lowest reached slot, so the same program loaded at another slot, with its branch
  targets moved to match, gets the same id. (A program flagged `INDIRECT` is counted from slot 0 instead.) The fragment
  stream leaves out inline constants, because games patch them, and a constant change must not count as a new program.
  The policy values are not hashed, but a field that changes which slots belong to a program, or where its branches go,
  changes the stream and so the id.
- **Text.** `brr_prog_text` (`src/program_text.c`) writes a program as assembler-like text (`BRR_TEXT_ASM`) or field
  by field (`BRR_TEXT_FIELDS`). The field-by-field form keeps every bit, so a parser can rebuild each slot's words
  from it. Both forms write at most the buffer size they are given and return the full length, as `snprintf` does.
- **Untrusted input.** The decoders treat a program as untrusted input. They never read past the bytes they are given.
  Every loop and allocation has a fixed limit, and every branch and block target is checked. The vertex decoder copies
  the store once on entry. The fragment decoder walks the bytes to find the program's slots, then copies them once;
  the rest of the decode reads only that copy and the slot map from the walk. A game that writes its program during
  a decode therefore cannot make either decoder read or write out of bounds.

#### From a program to a host shader

The host GPU can't run RSX microcode. Two pieces of code turn a decoded program into a shader that it can run. A draw
calls them through `src/pipeline.c` when it needs an uncached shader (see "Shaders and pipelines").

1. The **emitter**, `brr_hlsl_emit` (`src/hlsl.c`), writes the program as text in **HLSL**, Direct3D's shader language.
2. The **DXC helper** (`src/dxc.c`, `src/dxc_pipe.h` and `brr_shader_compiler` in `src/shader_compiler.c`) runs
   **DXC**, Microsoft's DirectX Shader Compiler, in a separate process so each compile has a time limit and a crash
   inside DXC does not end the game. DXC compiles the text to **DXIL**, the form Direct3D 12 takes, or **SPIR-V**, the
   form Vulkan takes. The same text serves both.

"Shaders" in [docs/plan.md](plan.md) explains the design: why one text serves both, what the text does with jumps and
loops, and why the constants lie where they do.

To emit a shader:

- **The key.** Some of the RSX's draw state changes the shader itself, such as the number of colour targets, each
  texture unit's dimension or the fog mode. The caller passes that state in a `brr_hlsl_key` (`src/hlsl.h` describes
  each field). A program drawn with two different keys needs two shaders.
- **The policy.** The caller also passes a `brr_hlsl_policy`, normally `brr_hlsl_policy_default` (see "Policy fields"
  above).
- **What the emitter returns.** `brr_hlsl` holds the text (entry point `main`), the RSX texture unit of each sampler
  slot, and the number of samplers and uniform buffers. The two numbers go into SDL3's `SDL_GPUShaderCreateInfo`.
  `brr_hlsl_free` frees the text.
- **Refused programs.** The decoders accept some programs that the emitter can't translate. For these it returns an
  error code and no text:
  - `BRR_HLSL_REFUSED`: the decoder flagged the program (`BRR_PF_*` in `src/program.h`) as one of:
    - `INDIRECT`: a vertex program that jumps through the address register (scalar op `0x08`). The decoder can't
      follow such a jump, so it may have missed slots;
    - `UNKNOWN`: the program has an instruction of unknown meaning. Fragment `CAL` is one;
    - `INVALID`: the program uses an operand or register that does not exist, such as fragment input 15;
    - `UNSTRUCTURED`: a fragment program whose blocks overlap, nest deeper than 64, or break outside a loop. The
      emitter refuses these until there is a structuring pass, which would rewrite them as nested blocks;
  - `BRR_HLSL_TOO_LONG`: the program has more than 1632 instructions (`BRR_HLSL_MAX_INS`, the most that a vertex
    program can decode to: three for each of the 544 slots), or is a fragment program with more than 768 inline
    constants.

  It returns `BRR_HLSL_NO_MEMORY` when memory runs out.

To draw with an emitted shader:

- **Inputs.** Vertex input `v[n]` arrives as the vertex attribute at location `n`.
- **Point size.** In SPIR-V, the vertex shader also writes a point size of 1.0, because Vulkan leaves the size of a
  point undefined without it. Direct3D 12's points are always one pixel.
- **Uniform buffers.** A **uniform buffer** is a block of values that the CPU sets for each draw and the shader only
  reads. The caller fills them:

  | Uniform buffer | Vertex shader | Fragment shader |
  |---|---|---|
  | 0 | `brr_vs_state`: the scale and offset to the host's clip space, and `TRANSFORM_BRANCH_BITS` | `brr_fs_state`: the transform of the pixel position (`WPOS`), and the fog parameters |
  | 1 and up, 256 constants to a buffer | Constants 0-511 in buffers 1 and 2, if the program reads any constant | The inline constants in program order, up to 768 in buffers 1 to 3 |

To compile the text with DXC (`src/dxc.h`):

- **Required files.** Both `brr_shader_compiler` (`.exe` on Windows) and `dxcompiler.dll` (`libdxcompiler.so` off
  Windows) must sit beside the running executable. Neither is searched for anywhere else, so a file planted in the
  working directory or on `PATH` is never run. If either file is missing, the first attempt to compile prints
  `[brr] cannot compile uncached shaders: ...` once. Draws with both shaders cached still work, as do clears and flips.
  The build puts both beside the tests on Windows. A port takes `brr_shader_compiler` from the build and
  `dxcompiler.dll` from DXC's GitHub release or the Vulkan SDK (the Windows SDK's copy cannot produce SPIR-V). It should
  ship DXC's three licence files too (see "Credit and copied third-party code" in [docs/plan.md](plan.md)).
- **Starting the helper.** Call `brr_dxc_open(limit_ms)` to start one `brr_shader_compiler` process with a per-compile
  time limit of `limit_ms` milliseconds (`BRR_DXC_LIMIT_MS` is 30 s, the renderer's limit). Each thread needs its own
  `brr_dxc` handle, and the helper stays alive between compiles until `brr_dxc_close`. Start-up itself has a 30 s limit
  (normally ~15 ms on Windows x64, but an antivirus scanner can delay process start for seconds). If the helper cannot
  start, times out during start-up or cannot load DXC, `brr_dxc_open` returns `NULL` with the reason in `SDL_GetError`.
- **Compiling.** Call `brr_dxc_compile(d, stage, spirv, hlsl, len, &size)` with `stage` set to `BRR_VERTEX` or
  `BRR_FRAGMENT`, `spirv` non-zero for SPIR-V (0 for DXIL), and UTF-8 HLSL 2021 text (`main`, shader model 6.0). It
  sends the text to the helper over `stdin` and reads the compiled shader back over `stdout`. On success, it returns a
  buffer of `*size` bytes that the caller frees with `SDL_free`. Inputs and compiled outputs over 64 MiB
  (`BRR_DXC_MAX_BYTES`) are refused.
- **Errors, timeouts and crashes.** On any failure, `brr_dxc_compile` returns `NULL`, sets `*size` to 0 and puts the
  reason in `SDL_GetError`:
  - *DXC compile error or input over 64 MiB:* `SDL_GetError` holds DXC's messages (or the size error) and the helper
    stays alive.
  - *Time limit, crash or invalid reply:* if the compile exceeds `limit_ms`, the helper ends (for example from a crash
    in DXC) or its reply is malformed or over 64 MiB, `brr_dxc_compile` terminates the helper and sets `SDL_GetError`.
    The next `brr_dxc_compile` starts a new helper automatically (up to 30 s extra if an antivirus scanner delays
    start-up).
- **Lifetime and handles.** While a worker thread inside `brr_shader_compiler` runs DXC, the helper's main thread waits
  on `stdin`. When the game exits or crashes, even mid-compile, `stdin` closes and the helper terminates immediately.
  On Windows, the helper starts with no console window, disables Windows crash error windows, and inherits only its own
  `stdin` and `stdout` pipe handles so it never holds the game's open files locked.

#### The shader dump (`BRR_SHADER_DUMP`)

The shader dump prints the programs a game or a capture draws with, as text, so a developer can see what the
decoders make of them. Set the environment variable `BRR_SHADER_DUMP` to `1` before the game or `brr_replay` starts;
the renderer reads it once, in `brr_create`. Any non-empty value other than `0` turns it on:

```sh
BRR_SHADER_DUMP=1 brr_replay capture.brrc
```

On Windows PowerShell:

```powershell
$env:BRR_SHADER_DUMP = "1"; brr_replay capture.brrc
```

At the end of a draw, the renderer prints the draw's vertex and fragment programs to `stderr`. It prints each program id
once, up to 256 programs. For example, the `ucode_dump` test prints:

```text
[brr] vertex program 1946fbf83f506907:
vp start 10 slots 2 ins 2 id 1946fbf83f506907
flags -
ambiguous -
in -
out o[1].xyzw
tex -
const -
   0  10   sca RCP R0.xyzw+o[1], R4.xxxx  ; 001f9c6c 1000000d 8486c343 623e0004
   1  11   END  ; 00000000 00000000 00000000 00000001
[brr] fragment program ea371603b2a582bb:
fp slots 2 size 32 ins 1 id ea371603b2a582bb
flags -
ambiguous -
slot rules -
in -
tex -
const k0@0x0010
   0  0    MOVR R0.xyzw, k0.xyzw  ; 01001e01 1c9dc802 00000000 00000000
     data 1  (0.5, 0.25, 1, 0)  ; 3f000000 3e800000 3f800000 00000000
```

How to read the output:

- The `[brr]` line names the stage and gives the program's id.
- The next line gives, for a vertex program, its start slot, its slot count, its instruction count and the id again.
  For a fragment program it gives the slot count, the size in bytes, the instruction count and the id.
- `flags` lists the program's flags, such as `GOTO`, `INDIRECT`, `NO_END` or `UNSTRUCTURED` (`BRR_PF_*` in
  `src/program.h`).
- `ambiguous` lists the policy fields whose ambiguity bits are set. `slot rules` (fragment only) lists the other
  instruction-boundary rules that would split the bytes into slots differently.
- `in`, `out` (vertex only), `tex` and `const` list the inputs, outputs, texture units and constants the program uses.
  `k0@0x0010` means inline constant 0, at byte offset `0x10` from `SHADER_PROGRAM`.
- Each instruction line gives the instruction's index, its slot, the instruction, and that slot's four words after
  the `;`. A vertex slot number counts in the store; a fragment slot number counts from the program's first slot.
- A `data` line is an inline-constant slot: its slot number, its four values as floats, and its four words.
- `-` means none.

What else to know about the dump:

- **Refused programs.** A program that does not decode is not printed, and its draws are skipped. The renderer prints a
  one-time warning for each stage and reason instead, with or without the dump. The warning starts with
  `[brr] a vertex program is not decoded: ` or `[brr] a fragment program is not decoded: `, and the reason follows, such
  as `a vertex program starts past slot 543`. Two more cases have their own one-time warning: a `SHADER_PROGRAM` whose
  bits 0-1 name neither local nor main memory, and
  `[brr] a fragment program reaches unmapped guest memory and is not decoded`. A `SHADER_PROGRAM` of 0 means the draw
  has no fragment program. Such a draw is skipped with no warning; the dump still prints its vertex program.
- **More than 256 programs.** The dump says once that it prints no more.
- **Guest memory.** The renderer does not know a fragment program's length before it decodes it. It reads the
  program in growing windows (256 bytes, then 1 KB, 4 KB, 16 KB, 64 KB and 128 KB, which is 8192 slots) until the
  decoder finds `END`. Where the window lies over a tile in main memory, it is read through the tile, as the RSX sees
  it. Each window is copied once, and that copy is both what is decoded and what a capture records. So
  `brr_replay` of that capture, with the variable set, prints the same programs.
- **Replay.** `brr_replay` replays each capture twice, so it prints each program once per run, twice in all.
- **Off by default.** With the variable unset, empty or `0`, the renderer prints no programs.
- **Cost.** The dump adds only the printing. Every draw decodes both programs, whether the dump is on or not.
- **Use.** Run a capture through `brr_replay` with the variable set to see which of its programs depend on which
  unsettled rules (the `ambiguous` and `slot rules` lines). Captures from a game contain game data and must not be
  committed to this repository.

Known limits of shader programs:

- **What the time limit does not cover.** A slow compile stops at its time limit (`BRR_DXC_LIMIT_MS`, 30 s) and inputs
  or outputs over 64 MiB are refused, but four limits remain:
  - the helper's memory is not bounded, and each helper process uses its own memory (on Windows x64, a slow
    1632-instruction test program peaked at 526 MiB within the 30 s limit, and up to 815 MiB without a limit);
  - a compile cannot be cancelled before its time limit;
  - the graphics driver's own compile time (when SDL3 creates the GPU shader from DXIL or SPIR-V) is not bounded;
  - the helper is not a security sandbox: it runs with the game's OS permissions and isolates crashes and timeouts, not
    untrusted code execution.
- **Slow SPIR-V compiles can hit the limit.** On Windows x64, ordinary DXIL compiles finish well within 30 s, whereas
  heavily conditional SPIR-V shaders that sample textures can exceed 30 s (for example, 36 s at 1024 instructions).
  "DXC." in [docs/plan.md](plan.md) lists all measured compile times.
- **The step limit bounds a program, not a draw.** Every emitted program ends, because its jumps and loops stop once
  one vertex or pixel has run 65536 instructions (see "Control flow" in [docs/plan.md](plan.md)). A large draw whose
  vertices or pixels reach that limit can still take seconds. The graphics driver may then reset the GPU, and the
  renderer does not recover from that yet.
- The HLSL emitter refuses some programs that the decoders accept and the dump prints (see "Refused programs" in "From
  a program to a host shader").
- **Platform coverage.** CMake fetches DXC and tests with the real `dxcompiler.dll` on Windows only. On Linux, the
  build does not provide `libdxcompiler.so` and the real library has not been tried; the helper and pipe code were
  tested on Linux with a stand-in library for DXC (time limit, crash, restart, killing the parent mid-compile, and
  eight concurrent threads). macOS has not been tried at all, and off Windows the helper currently looks only for
  `libdxcompiler.so`.
- A fragment program is not decoded when its read window runs past the end of mapped guest memory, even if the program
  itself ends before that point. Its draws are skipped.

### Drawing

A game begins a draw by naming a **primitive** (a kind of shape, such as triangles or a line strip) with
`VERTEX_BEGIN_END` (`0x1808`). It then names the vertices, and ends the draw with `VERTEX_BEGIN_END` 0. The renderer
draws at that end, with the values that the registers hold at that moment. Only then does it read vertex arrays,
indices and the fragment program from guest memory. The code is in four places:

- `src/brr.c`, the section "draws": the steps of a draw, its vertices and its render targets;
- `src/vertex.c`: the vertex formats, and primitives turned into lists;
- `src/state.c`: the RSX's draw registers as SDL3's state, and the viewport;
- `src/pipeline.c`: the caches of shaders and pipelines.

At the end of a draw, the renderer:

1. decodes the vertex and the fragment program (see "Shader programs");
2. finds or makes the render targets, and loads what something else wrote into their guest memory (see "Render targets
   and guest memory"). This check runs for each target of every draw, and is slow without ps3recomp's page-write watch
   (see "The page-write watch");
3. looks up each shader in memory and on disk, compiling it on a miss (see "Shaders and pipelines");
4. reads the vertices and indices, and converts them;
5. gets the pipeline (see "Where the draw state goes"), and records one render pass with one indexed draw.

When a step can't be done, the renderer skips the draw, which leaves the picture as it was. "Shaders and pipelines",
"Limits of a draw" and "Not implemented yet" list the cases and say which of them print a message.

**Draws that are cut in two.** A game names its vertices in **batches**: one `DRAW_ARRAYS` (`0x1814`) or
`DRAW_INDEX_ARRAY` (`0x1824`) method names up to 256 vertices. Between two batches, it may change registers that the
batches so far still need with their old values: the vertex base offset (`0x1738`), the base index (`0x173C`), an
array's offset (`0x1680`-`0x16BC`) or a vertex program constant (`0x1F00`-`0x1F7C`). Before such a change, the renderer
draws the batches that are waiting (`ends_batches` in `src/brr.c`). RPCS3 cuts a draw at the same registers. A write of
the value that a base or offset register already holds does not cut the draw; a write of a constant always does. A
strip, a fan or a line loop does not go on across a cut.

#### Vertices and indices

**Sources.** A draw takes its vertices from one source. When a game mixes sources in one draw, only the last one counts:

- **arrays** in guest memory, read in order (`DRAW_ARRAYS`);
- **indexed arrays**: the same arrays, read in the order that 16-bit or 32-bit indices in guest memory give
  (`DRAW_INDEX_ARRAY`);
- an **inline array** (`INLINE_ARRAY`, `0x1818`): the vertices' bytes lie in the command stream itself. In each vertex,
  the attributes that have a format follow each other in index order. The register file
  (`third_party/ps3recomp/rsx_dispatch.c`) collects the bytes and hands them over at the end of the draw, so an inline
  array counts as the last source;
- **immediate vertices**: the game writes attribute values into registers. Each write that completes attribute 0 makes
  one vertex of the values that all 16 attributes have at that moment.

**Attributes.** A vertex has up to 16 **attributes**, such as a position or a colour. The renderer reads only those that
the vertex program uses. An attribute without an array has one value for all vertices, from its registers at `0x1C00`.
These start as (0, 0, 0, 1).

**Elements.** An array is a row of **elements**, `stride` bytes apart. Element 0 lies at the vertex base offset plus the
array's offset; that sum wraps at 256 MiB. The number of the element that a vertex reads depends on the draw and on the
array's **frequency divider** (bits 16-31 of its format register). In this table, `v` is the vertex number that
`DRAW_ARRAYS` counts, or the index:

| Array | Element |
|---|---|
| No divider, `DRAW_ARRAYS` | `v` |
| No divider, `DRAW_INDEX_ARRAY` | `v` plus the base index, wrapped at 20 bits |
| Divider `f`, the attribute's bit in `FREQUENCY_DIVIDER_OPERATION` (`0x1FC0`) clear | `v / f`: one element for `f` vertices |
| Divider `f`, the bit set | `v mod f`: the first `f` elements repeat |

A divider of 0 means no divider, and so does a divider of 1 with the bit clear. A divider of 1 with the bit set gives
element 0 for the whole draw (see "Open questions" in [docs/plan.md](plan.md)). The base index is not added where there
is a divider. Dividers have no effect on inline arrays.

**The restart index.** While `RESTART_INDEX_ENABLE` (`0x1DAC`) is on, an index equal to `RESTART_INDEX` (`0x1DB0`) ends
the primitive, and the next index begins a new one. The indices are compared before the base index is added. A restart
index over `0xFFFF` never matches 16-bit indices.

**Formats.** The CPU converts each element to four 32-bit floats. An element has 1 to 4 big-endian components.
Components that it lacks are 0 for x, y and z, and 1 for w:

| Type | Component in guest memory | Value in the shader |
|---|---|---|
| 1 | signed 16-bit integer | `(2x + 1) / 65535` |
| 2 | 32-bit float | unchanged |
| 3 | 16-bit float | the same value |
| 4 | byte | `x / 255` |
| 5 | signed 16-bit integer | `x` |
| 6 | one 32-bit word for x, y and z, as signed integers of 11, 11 and 10 bits from the low end | x and y: `32n / 32767`; z: `64n / 32767` |
| 7 | byte | `x`, from 0 to 255 |

The rule for type 1 comes from envytools' hardware tests of two older NVIDIA chips, the NV10 and the NV20, and RPCS3
uses it for the RSX. An array of type 0 is not read: the renderer says so once, and the attribute keeps one value for
all vertices (see "Open questions" in [docs/plan.md](plan.md)).

**Primitives.** The renderer turns every primitive into a list of points, lines or triangles. Line loops and line strips
become lines. Triangle strips, fans, quads, quad strips and polygons become triangles that all keep their winding (the
direction in which their corners go round). Vertices left over after the last whole primitive are dropped.

**Guest bytes.** The renderer reads vertices, indices and fragment programs as the RSX sees them. If the GPU drew over
their bytes, the render target is written back first. If a tile covers them, they are read through the tile. The
renderer copies the bytes once, and that copy is both what it draws with and what a capture records, so a game that
writes them meanwhile can't make the two differ. Arrays whose bytes overlap or touch, such as those of interleaved
vertices, are read as one run, from the lowest element that the draw uses to the highest.

**The vertex block.** The converted vertices and 32-bit indices go into one block of GPU memory, at least 4 MiB
(`BRR_GEOMETRY_BYTES`), which the draws of one SDL3 command buffer share. The block is uploaded in a command buffer of
its own, submitted just before theirs. When a draw doesn't fit, the renderer submits what it has and starts a new block.
When a block can't be made, the draw is skipped, and the renderer prints `[brr] vertex memory: <reason>` each time.

The block is one buffer with both of SDL3's usages `VERTEX` and `INDEX`. `SDL_gpu.h` calls that combination invalid, but
SDL 3.4.22 accepts it. A newer SDL that refuses it needs a second buffer (`geometry` in `src/brr.c`).

#### Where the draw state goes

A **pipeline** is SDL3's fixed bundle of two shaders and most of the draw state. Changing anything in it takes another
pipeline. The rest is set for each draw: as **dynamic state**, which SDL3 sets on the render pass, or in uniform
buffers.

| Where | What | Registers |
|---|---|---|
| Shader text (the key) | Which registers hold the colours, whether the program writes depth | `SHADER_CONTROL` (`0x1D60`) |
| | Number of colour targets | `COLOR_TARGET` (`0x0220`) |
| | Two-sided colours, fog mode, 2D texture coordinates | `0x142C`, `FOG_MODE` (`0x08CC`), `TEX_COORD_CONTROL` (`0x0B40`) |
| Pipeline | Kind of list, formats of the targets | `VERTEX_BEGIN_END`, `SURFACE_FORMAT` |
| | Culling and winding; polygons only | `0x183C`, `0x1830`, `0x1834` |
| | Depth offset; polygons only | `0x0A68`, `0x0A78`, `0x0A7C` |
| | Clip or clamp at the near and far planes | `ZMIN_MAX_CONTROL` (`0x1D78`) |
| | Depth test, compare and write | `0x0A74`, `0x0A6C`, `0x0A70` |
| | Stencil compare, operations and masks | `0x0328`-`0x0344`; back faces: `0x0348`-`0x0364` |
| | Blending | `0x0310`-`0x0320`; other targets on or off: `0x036C` |
| | Colour masks | `0x0324`; other targets: `0x0370` |
| Dynamic state | The rectangle that a draw may touch, the depth range | See "Viewport, clip and depth range" |
| | Blend constant | `BLEND_COLOR` (`0x031C`), and `0x037C` for `F_W16Z16Y16X16` |
| | Stencil reference | `0x0334` |
| Uniform buffers | Viewport transform, `TRANSFORM_BRANCH_BITS` (`0x1FF8`), vertex program constants | `0x0A20`-`0x0A3C`, `0x1F00`-`0x1F7C` |
| | Window position, fog parameters, inline constants | `SHADER_WINDOW` (`0x1D88`), `0x08D0`-`0x08D4`, the fragment program itself |

While the depth test, the stencil test or blending is off, changes to its other registers make no new pipeline.

A draw uses its colour surfaces when `COLOR_TARGET` names them and some colour mask lets a channel through. It uses the
depth surface when the depth or the stencil test is on. A draw that uses neither is skipped.

**Depth offset.** The game gives the constant part of a depth offset in units. The renderer takes a unit as 2^-24 for
`Z24S8`, because Mesa's nv30 driver writes twice OpenGL's units, which are 2^-23 for that format. It takes a unit as
2^-16 for `Z16`, which is an assumption (see "Open questions" in [docs/plan.md](plan.md)). Direct3D 12 counts the same
way. NVIDIA's Vulkan driver counts in units of 2^-23 and 2^-15, measured with the `draw` test, so `src/brr.c` halves the
offset for both formats there (RPCS3's `VKDraw.cpp` does so for `Z24S8` only). On a target held as 32-bit float, the
offset reaches the host unchanged, in the host's own units.

#### Viewport, clip and depth range

- **Position.** The host's viewport is always the whole target. The vertex shader puts each vertex where
  `VIEWPORT_SCALE` and `VIEWPORT_TRANSLATE` place it on the surface. The RSX counts y downwards from the top left corner
  and the host's clip space has y up, so the shader turns y over.
- **Clip.** A draw touches only the pixels that lie in the surface clip, the scissor rectangle, the viewport's rectangle
  (`0x0A00` and `0x0A04`) and the target. A clear ignores the viewport's rectangle. RPCS3 does the same
  (`RSXGraphEngine.cpp`).
- **Antialiased surfaces.** They are held at sample resolution, so positions and rectangles are scaled up to samples.
  Each sample is drawn as a pixel of its own.
- **Depth.** `CLIP_MIN` (`0x0394`) and `CLIP_MAX` (`0x0398`) become the depth range of the host's viewport; either may
  be the lower one. The shader scales depth so that it keeps the value that the RSX's viewport gives it.
  `ZMIN_MAX_CONTROL` then chooses what happens outside the range: with bit 0 set and bit 4 clear, the shape is cut
  there; otherwise its depth is clamped to the range.
- **Window position.** A fragment program that reads its position gets it in the RSX's pixels, not in samples.
  `SHADER_WINDOW` chooses whether y counts from the top or from the bottom of the window height it holds, and whether a
  pixel's centre lies at .5 or at a whole number.

#### Shaders and pipelines

- **The shader cache.** A shader is looked up by the program's id, its stage, its canonical stream and the key. Key
  fields that the program does not depend on are left out first, so they make no second shader.
- **The disk cache is optional.** Set `BRR_SHADER_CACHE` to a private directory to reuse shaders across runs.
  A non-empty `brr_desc.shader_cache_dir` overrides the environment. `NULL` uses the variable if non-empty and
  otherwise leaves caching off. `""` always disables disk caching. Replays and renderer tests ignore the variable.
  The renderer creates the directory on the first write. Use a trusted directory because the checksum detects
  accidental damage but cannot authenticate shader code.
- **The first use of an uncached program waits.** The draw waits for the emitter, DXC and the graphics driver.
  DXC alone may take up to its 30 s limit. A matching `.brrsc` file skips emission and DXC, but the driver still has
  to create the shader. DXIL and SPIR-V have separate entries. Changing inline constants reuses the same shader.
  If the file is damaged, incompatible or rejected by the driver, the renderer tries to compile a replacement.
- **When a shader can't be made.** This happens when the emitter refuses the program, DXC fails or runs out of time, or
  the driver refuses the shader. The renderer prints `[brr] draws with vertex program <id> are skipped: <reason>` (or
  `fragment program`) once for each program and key in memory and skips draws that need it. Only programs the
  emitter refuses as unsupported or too long leave a failure on disk. Compiler, memory and driver failures do not.
- **The pipeline cache.** A pipeline is looked up by its shaders, its state and the formats of its targets. If one can't
  be made, the renderer prints `[brr] draws with one pipeline are skipped: <reason>` once for that pipeline.
- **When too much is kept.** Before the next draw, if the shader cache exceeds 128 MiB, the renderer drops the least
  recently used shaders and every pipeline that uses them. If more than 4096 pipelines remain, it drops the least
  recently used pipelines. Each shader counts as the size of its program's canonical stream plus 16 KiB for what the
  driver may keep. A draw that needs a dropped shader checks the disk cache again. These limits apply only to memory.

#### Limits of a draw

| Limit | Value | What happens there |
|---|---|---|
| Vertices, or separate ranges of them, in a draw | 4,194,304 (`BRR_MAX_VERTICES`) | The draw is skipped |
| Immediate vertices in a draw | 262,144 (`BRR_MAX_IMMEDIATE`) | The draw is skipped |
| `INLINE_ARRAY` data in a draw | 64 KiB (`RSX_DSP_INLINE_MAX_BYTES`, a limit of the vendored register file) | The draw is skipped |
| Guest memory from the first byte to the last of a draw's indices, or of one run of its arrays | 64 MiB (`BRR_MAX_SPREAD`) | The draw is skipped |
| Samplers bound in one command buffer | 2048 (`BRR_CMD_SAMPLERS`) | The command buffer is submitted first; see "SDL3's GPU API" in [docs/plan.md](plan.md) |
| Upload and other short-lived GPU memory | 256 MB for each command buffer (`BRR_CMD_BUDGET`) | The renderer submits, or waits for the GPU; see "GPU memory" in "Render targets and guest memory" |
| Pipelines and programs kept | 4096 pipelines, 128 MiB of programs | See "Shaders and pipelines" |

A draw skipped at one of these limits has a one-time message (see "Not implemented yet"). These draws are skipped with
no message:

- a draw with no fragment program (`SHADER_PROGRAM` 0);
- a draw with no vertices, no whole primitive or an unknown primitive;
- a draw whose rectangle is empty, and polygons with both faces culled;
- a draw that uses neither a colour nor a depth surface.

### Not implemented yet

- `G8B8` surfaces.
- Clears of the two wide float formats (`F_W16Z16Y16X16`, `F_W32Z32Y32X32`).
- Antialiased swizzled surfaces, swizzled surfaces larger than `8192x8192`, swizzled surfaces of formats wider than
  4 bytes (`F_W16Z16Y16X16`, `F_W32Z32Y32X32`), swizzled surfaces moved by `WINDOW_OFFSET`, and swizzled surfaces over a
  tile in main memory.
- Tile compression, and reading a main-memory display buffer without a matching render target through a tile
  (`ps3recomp` passes local display buffers only, so this can occur only in hand-made captures).
- Depth targets and draws on a GPU backend that accepts neither DXIL nor SPIR-V shaders, such as Metal (see "Depth
  formats").
- Clears of only some colour channels.
- Textures. Each one reads as white, in both shader stages (step 4 in "Order of the work" in [docs/plan.md](plan.md)).
- Occlusion queries.
- The interpreter shader. A program missing from both caches still makes the game wait for DXC (see "Shaders and
  pipelines").
- Draws to `B8` and `G8B8` colour surfaces and to 24-bit float depth surfaces. They are skipped.
- Indices sent through the command stream (`ARRAY_ELEMENT16` and `ARRAY_ELEMENT32`). The vendored register file does not
  pass them on, so a draw that has only such indices has no vertices, and is skipped with no message.
- Draw state that has no effect yet: alpha test, depth bounds test, sRGB output, point size (points are one pixel),
  point sprites, flat shading, user clip planes, the mask of vertex outputs in use (`VP_RESULT_EN`), polygon modes
  (faces drawn as lines or points), line width, logic ops and dithering.
- Three details of blending and stencil:
  - the back faces of two-sided stencil use the front's reference and masks, because SDL3 has one of each for both;
  - a blend that multiplies one colour by the blend constant's colour and the other by its alpha uses the colour for
    both;
  - the signed blend equations (`0xF005` to `0xF007`) blend as the plain ones.
- Recovery when the graphics driver resets the GPU (see "Known limits of shader programs").
- The 2D engines (`NV3062`, `NV309E`, `NV308A`, `NV3089`) on the GPU. In `ps3recomp` they stay walker CPU copies, which
  reach the renderer through the `guest_read` and `guest_wrote` hooks.
- `NV0039` copies on the GPU (currently made by the renderer on the CPU; see "Subchannel bindings and NV0039 copies").

The renderer prints a one-time warning on `stderr` the first time it skips each of these:

- a flip to a display buffer that was never set, or that is larger than `4096x4096` (ignored), and one to a display
  buffer that is neither a render target nor readable guest memory (shown as black);
- a clear of only some colour channels (the depth and stencil part of the clear still runs);
- a colour clear of `G8B8` or of one of the two wide float formats (one warning for both; the depth and stencil part of
  the clear still runs);
- a clear of, or a draw to, a swizzled surface that is antialiased, larger than `8192x8192` or moved by `WINDOW_OFFSET`
  (one warning for all three; skipped whole, depth and stencil included);
- a draw to a swizzled surface of a format wider than 4 bytes (`F_W16Z16Y16X16` or `F_W32Z32Y32X32`; clears don't reach
  this, since those formats have no clears yet);
- a swizzled surface over a tile in main memory (not drawn);
- a render target larger than `8192x8192`, and one more target than the 64 the renderer keeps (not drawn);
- a render target over a tile whose rows overlap, whose range or window does not fit in 4 GB, or whose window is not
  mapped (not drawn);
- a main-memory tile with an offset, size or pitch that `libgcm` does not take, or that ends within a 64-row band of
  4 GB (taken as unbound);
- a `SET_OBJECT` naming an object handle the renderer does not know (methods on that subchannel are ignored);
- an `NV0039` copy with a DMA handle, format or size the renderer does not take (non-memory DMA handle, stride outside
  1-4, over 64 MB copied (`LINE_LENGTH * LINE_COUNT`), a source or destination byte span over 64 MB, or a span outside
  the 4 GB offset range);
- an `NV0039` copy whose source or destination falls outside mapped guest memory;
- a draw with a program that does not decode (one warning for each stage and reason; see "The shader dump");
- a draw to a `B8` or `G8B8` surface, or to a 24-bit float depth surface;
- a draw whose colour or depth surfaces overlap;
- a draw of over 4 million vertices; and one with too many ranges, immediate vertices or `INLINE_ARRAY` bytes, or for
  which memory ran out (see "Limits of a draw");
- a draw whose vertices, or whose indices, reach unmapped guest memory or lie too far apart (one warning for each).

Two more one-time warnings belong to draws that are done, but not as the RSX does them: a program that samples a texture
(it reads as white), and a vertex array of type 0 (it is not read).

In `ps3recomp`'s host harness (`ps3recomp_host`), only the default clear scene passes. The modes `--draw`, `--depth` and
`--quads` fail because they draw without a fragment program, and the renderer skips such draws. The modes `--tex` and
`--tex-io` fail because their texture reads as white. To run these two, put `brr_shader_compiler` and `dxcompiler.dll`
beside `ps3recomp_host`; a Ninja build puts them one folder higher. The harness's other graphics modes (such as
`--shader`, `--rtt` and `--mrt`) check nothing: they print that there is nothing to check, or that they are skipped, and
exit with success.
