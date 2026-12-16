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
`--config Release` and `-C Release`. Executables (`brr_replay`, `brr_scenes`) are written to `build/Release/` on
multi-configuration generators and to `build/` on single-configuration generators.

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

The ten standalone tests pass on both `direct3d12` and `vulkan` in an MSVC build. The two extra tests enabled with
`ps3recomp` (below) are tested on `direct3d12`.

### What the tests check

Key terms used in the tests:

- A **capture** (`.brrc`) records the renderer's inputs so a frame can be drawn again without a game.
- A **golden image** is a stored reference PNG under `tests/golden/` that a test compares a rendered frame against.
- A **display buffer** is a buffer in **guest memory** (the emulated PS3's main RAM or RSX local video memory)
  registered for presentation. A **flip** switches the active display buffer to become the visible frame.
- **Pitch** is the stride in bytes between consecutive rows of pixels in memory.

The standalone test suite runs ten CTest cases (each `scene_*` test writes its rendered PNG to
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
records in order reproduces the live inputs.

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

## Current status (step 1)

Step 1 ("Skeleton" in [docs/plan.md](plan.md)) implements:

- Colour clears (`CLEAR_SURFACE` with all four RGBA channels enabled), clipped to the intersection of the scissor
  rectangle and the surface clip.
- Up to four colour targets per clear (multiple render targets, MRT).
- Antialiased surfaces held at sample resolution, with pixel-space scissor coordinates scaled to sample resolution.
- All colour targets held as RGBA8 (`R8G8B8A8_UNORM`), up to 64 targets and up to `8192x8192`.
- Flips and present for up to 8 display buffers (up to `4096x4096`), showing either a matching render target or guest
  memory read as big-endian A8R8G8B8.

Not implemented yet:

- Depth and stencil clears (logged once to `stderr` and ignored).
- Partial colour-channel mask clears (logged once to `stderr` and skipped).
- Draws, textures, shaders, 2D engines, occlusion queries and write-back of render targets to guest memory.

In `ps3recomp`'s host harness (`ps3recomp_host`), only the default clear scene passes. Its draw modes (`--draw`,
`--tex`, `--tex-io`, `--depth`, `--quads`) fail as expected because drawing is not implemented yet. Its other
graphics modes (such as `--shader`, `--rtt` and `--mrt`) print that there is nothing to check, or that they are
skipped, and exit with success.
