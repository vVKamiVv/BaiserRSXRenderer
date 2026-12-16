# Building, testing and integrating BaiserRSXRenderer

BaiserRSXRenderer draws commands from the PS3's graphics chip (the **RSX**) on Direct3D 12, Vulkan or Metal through
SDL3's GPU API. In a recompiled game, [ps3recomp](https://github.com/sp00nznet/ps3recomp) walks the RSX command buffer
(the **FIFO**) and passes decoded **methods** (each FIFO command: a method number and its 32-bit argument) to the
renderer through a callback table (`rsx_raw_hooks`).

## Prerequisites

- **CMake 3.20 or newer.**
- **A C11 compiler** (plus a C++ compiler when building with `ps3recomp`).
- **Git and network access** on the first configure. CMake downloads two dependencies with `FetchContent`:
  - **SDL3** (`https://github.com/libsdl-org/SDL.git`), pinned to commit `4efb4a0d95e8187a77f2574d197e6843e483c5bf`
    (`release-3.4.22`), built as a static library.
  - **stb** (`https://github.com/nothings/stb.git`), pinned to commit `21866938dc8288aec83f31bb02e655a0d3847cd7`
    (public domain or MIT), fetched only when `BRR_BUILD_TESTS` is `ON` (the default) for PNG reading and writing.

The build is tested on Windows with Visual Studio (MSVC) and with `clang-cl` + Ninja.

## Building and running the tests

Configure, build and run the test suite from the repository root:

```sh
cmake -S . -B build
cmake --build build --config Release
ctest --test-dir build -C Release
```

For single-configuration generators such as Ninja, pass `-DCMAKE_BUILD_TYPE=Release` at configure time and omit
`--config Release` and `-C Release`. Executables (`brr_replay`, `brr_scenes`, `brr_memory_test`) are written to
`build/Release/` on multi-configuration generators and to `build/` on single-configuration generators.

To build only the renderer library (`baiser_rsx` and `brr_rsx_dispatch`) without `brr_replay`, `brr_scenes` or the
tests, pass `-DBRR_BUILD_TESTS=OFF`.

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

The twelve standalone tests pass on both `direct3d12` and `vulkan` in an MSVC build. A `clang-cl` build with
`ps3recomp` (below) runs fourteen tests: the twelve standalone tests and two `ps3recomp` tests. All fourteen pass on
`direct3d12`.

### What the tests check

Key terms used in the tests:

- A **capture** (`.brrc`) records the renderer's inputs so a frame can be drawn again without a game.
- A **golden image** is a stored reference PNG under `tests/golden/` that a test compares a rendered frame against.
- A **display buffer** is a buffer in **guest memory** (the emulated PS3's main RAM or RSX local video memory)
  registered for presentation. A **flip** switches the active display buffer to become the visible frame.
- **Pitch** is the stride in bytes between consecutive rows of pixels in memory.
- A **render target** is the GPU texture the renderer keeps for a surface the RSX draws into. The surface's bytes
  in guest memory are the target's **guest memory**. **Write-back** copies what the GPU drew into a target back into
  that memory.
- The **walker** is `ps3recomp`'s FIFO walker: the thread that reads the game's RSX commands and calls the
  renderer's hooks. It also does some copies in guest memory on the CPU (a **walker CPU copy**) and tells the
  renderer before it reads and after it writes.
- A **label** is a value the RSX writes to guest memory when it reaches a point in its commands. The game reads it
  to know the GPU work before that point is done. In these tests, a label is a call to the renderer's `sync` hook.

The standalone test suite runs twelve CTest cases (each `scene_*` test writes its rendered PNG to
`<build>/scenes/<name>.png`, and writes `<build>/scenes/<name>.diff.png` on a pixel mismatch):

- **`make_scenes`**: runs `brr_scenes` into `<build>/scenes`, generating the synthetic `.brrc` captures and
  `bad_record.brrc` as a CTest setup fixture.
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
  - a surface whose memory spans exactly 4 GB never asks for 0 bytes of guest memory.
- **`capture_bad_record`**: a crafted capture whose `BRR_REC_MEMORY` byte count (`0xFFFFFFFD`) wraps to 0 when rounded
  up in 32 bits; `brr_replay` must reject it with `"is cut short"`.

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
is set.

Golden comparison checks the RGB channels only; `brr_read_frame` (in [include/brr/brr.h](../include/brr/brr.h)) forces
alpha to `255` on readback. When dimensions match and any pixel differs in R, G or B by more than `N`, `brr_replay`
writes `<stem>.diff.png` beside `FRAME.png` (or beside `REF.png` when `--out` is omitted). Matching pixels show the
reference dimmed to quarter brightness; differing pixels are bright red.

Exit codes:

- `0`: pass.
- `1`: mismatch with the golden reference image (different dimensions or pixels beyond tolerance).
- `2`: invalid arguments, unreadable or truncated capture, no frame flipped, renderer failure, or PNG I/O error.
- `3`: the two replay runs produced different frames.

## Recording and inspecting capture files

A capture records every hook call the renderer receives and every slice of guest memory the renderer reads during those
calls. Guest-memory reads are written as `BRR_REC_MEMORY` records immediately before the hook record that read them.
Flips are written when the render thread processes them (after any guest-memory read they trigger), so replaying the
records in order reproduces the live inputs. `brr_replay` takes each flip at its record, before it reads the next
record.

Before a clear into a render target, or a flip that shows one, the renderer checks the target's guest memory for
writes by something else (see "The page-write watch"). Each check that reads memory reads the target's whole memory,
and a capture records all of it: about 3.7 MB for one `1280x720` `A8R8G8B8` target. Without `ps3recomp`'s page-write
watch, every check reads memory, so these captures grow by that much at every check.

To record a capture when running `ps3recomp_host` or a game port linked with `baiser_rsx_ps3recomp`, set the
`BRR_CAPTURE` environment variable to the output path before starting the program (for example,
`BRR_CAPTURE=frame.brrc`).

From C code, `brr_desc.capture_path` (in [include/brr/brr.h](../include/brr/brr.h)) controls recording:

- a non-empty path records to that file;
- `NULL` reads the `BRR_CAPTURE` environment variable and records to that path if non-empty (this is what
  `src/ps3recomp_glue.c` passes);
- `""` (empty string) disables recording even when `BRR_CAPTURE` is set.

A capture file is little-endian. It starts with an 8-byte header (`BRR_CAPTURE_MAGIC` = `"BRRC"`,
`BRR_CAPTURE_VERSION` = `1`), followed by 4-byte-padded records (`type`, `nwords`, `nbytes`, `uint32_t words[nwords]`,
and `uint8_t bytes[nbytes]`). [include/brr/capture.h](../include/brr/capture.h) defines ten record types:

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

Before a clear into a render target, or a flip that shows one, the renderer checks whether something else (such as
the game's PPU code or an SPU) wrote the target's guest memory since the renderer last looked. It then loads the rows
that changed into the target. `ps3recomp`'s page-write watch (`runtime/memory/vm_watch.h`) can make that check
cheap. The watch is off unless the environment variable `PS3RECOMP_VM_WRITE_WATCH` is set to `1` before the program
starts.

- **With the watch on**, `brr_backend_init` in `src/ps3recomp_glue.c` passes it to the renderer as `brr_desc.watch`
  and `brr_desc.clean_since`. While the watch says nothing has written a target's memory pages since the last look,
  the check reads no guest memory. When it says something has, the check reads and hashes the memory as below.
- **With the watch off**, every check reads the target's whole memory and compares a hash of each row with the hash
  from the last look. The result is the same, but each check costs a read of the whole target, and a capture records
  all of that memory at each check (see "Recording and inspecting capture files").

## Current status (step 1 and the first part of step 2)

Step 1 ("Skeleton" in [docs/plan.md](plan.md)) and the first part of step 2 ("Render targets and memory")
implement the following.

- Colour clears (`CLEAR_SURFACE` with all four RGBA channels enabled), clipped to the intersection of the scissor
  rectangle and the surface clip.
- Up to four colour targets per clear (multiple render targets, MRT).
- Antialiased surfaces held at sample resolution, with pixel-space scissor coordinates scaled to sample resolution.
- Up to 64 colour targets, each up to `8192x8192`, each held in a texture format that matches its RSX format (see
  "Colour formats"). Only a colour clear creates a target.
- Flips and present for up to 8 display buffers, each up to `4096x4096` (see "Display buffers").

### Render targets and guest memory

A target is identified by its location (local or main memory) and its offset.

- **Loading.** A new target is loaded from its guest memory, or cleared to 0 where that memory is not mapped.
- **Checks.** Before a clear into a target, or a flip that shows it straight from the GPU, the renderer reloads the
  rows that something else wrote since it last looked (see "The page-write watch").
- **Drawn pixels.** For each row of a target, the renderer keeps the span of pixels, from the leftmost to the
  rightmost, that the GPU drew and guest memory doesn't have yet. Write-back copies only those spans.
- **Labels and reports.** The `sync` hook runs before each label, report, notify or reference write, and before each
  GCM user command: the points the game can order against GPU output. At each `sync`, the renderer writes back
  every target in main memory and every local target of at most 4096 pixels (samples, for an antialiased target).
  It then waits until the GPU has finished all submitted work. The walker makes the write after the hook returns.
- **Walker reads.** Before a walker CPU copy reads guest memory (the `guest_read` hook), the renderer writes back the
  targets over that memory. Larger local targets are written back only here, or when a flip or another surface
  needs their memory.
- **Walker writes.** After a walker CPU copy writes guest memory (the `guest_wrote` hook), the targets over that
  memory take the written pixels. In a row where the GPU drew something, a target takes only the written pixels. In
  a row where it drew nothing, it takes the whole row from guest memory. After 64 uploads for one write, the rest of
  the write goes up as one rectangle.
- **SPU writes.** The `guest_wrote_ea` hook only records SPU writes in a capture. The next check of a target over
  that memory finds them; `ps3recomp`'s page-write watch sees SPU DMA writes too, so with the watch on that check
  is not skipped.
- **Other surfaces over a target.** When a clear names a surface at a target's offset with another format or pitch,
  or a surface that overlaps another target's memory, the renderer writes those targets back and drops them. The
  new surface is then loaded from guest memory, so it sees what the GPU drew into the old targets.
- **Growing.** When a clear names a wider or taller surface at a target's offset with the same format and pitch,
  the target grows. It keeps what the GPU drew, and the new part is loaded from guest memory.

Known limits:

- A row is the unit of a check. If something else writes a row the GPU drew into before that row is written back,
  the next check loads the whole row from guest memory, and the GPU's pixels in that row are lost. If the write-back
  comes first, it copies only the drawn span, and the next check loads the row with both.
- When one walker write needs more than 64 uploads, the last rectangle can also overwrite pixels the GPU drew that
  the write did not touch.

### Display buffers

A flip shows a display buffer straight from a render target only when the target has the display buffer's location,
offset and pitch, covers its width and height, and is `A8R8G8B8`, `X8R8G8B8_Z8R8G8B8` or `X8R8G8B8_O8R8G8B8`.
Otherwise the renderer writes back the targets over the display buffer's memory and reads the frame from guest
memory as big-endian A8R8G8B8. Either way, the frame's alpha is ignored.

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
format, the low 8 bits for `B8`, and all 32 bits for a 32-bit format (as a 32-bit float for `F_X32`). Since only a
clear creates a target, no target of the two float formats exists yet.

### Not implemented yet

- `G8B8` surfaces.
- Clears of the two float formats (`F_W16Z16Y16X16`, `F_W32Z32Y32X32`).
- Swizzled render targets (surfaces stored in the RSX's swizzled layout rather than row by row).
- Depth and stencil targets and clears.
- Clears of only some colour channels.
- Draws, textures, shaders and occlusion queries.
- The 2D engines on the GPU. In `ps3recomp` they stay walker CPU copies, which reach the renderer through the
  `guest_read` and `guest_wrote` hooks.
- NV0039 (a memory-to-memory copy) on the GPU. `ps3recomp`'s walker copies nothing for NV0039; it logs only the
  first methods it sees.

The renderer prints a one-time warning on `stderr` the first time it skips each of these clears: depth or stencil
(the colour part of the clear still runs), some colour channels only, `G8B8` or a float format (one shared warning),
and swizzled targets.

In `ps3recomp`'s host harness (`ps3recomp_host`), only the default clear scene passes. Its draw modes (`--draw`,
`--tex`, `--tex-io`, `--depth`, `--quads`) fail as expected because drawing is not implemented yet. Its other
graphics modes (such as `--shader`, `--rtt` and `--mrt`) print that there is nothing to check, or that they are
skipped, and exit with success.
