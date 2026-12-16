# Changelog

## Unreleased

- The repository: licence, README and plan. No code yet.
- Plan: the design from the research step. It covers the hook-table patches for ps3recomp, SDL3 workarounds,
  correct-by-default memory sync, new shader translators and testing without a game.
- Skeleton (step 1 of the plan):
  - the renderer library (`baiser_rsx`) on SDL3's GPU API, with windowed and headless modes;
  - the RSX register file, vendored from ps3recomp, with its external functions renamed to `brr_*` at build time to
    prevent symbol clashes with ps3recomp's own copy in a combined link;
  - colour clears bounded by the scissor and surface clip, multiple render targets (MRT), and antialiased surfaces at
    sample resolution;
  - flips and present, including display buffers read from guest memory as big-endian A8R8G8B8;
  - bounds checks on capture record sizes, display-buffer dimensions and pitches, render-target dimensions, and RSX
    local and IO memory ranges;
  - capture files recording the renderer's inputs (writing flips when the render thread processes them so replay keeps
    flips in order with methods and guest-memory reads) and `brr_replay`, which replays twice and compares the frame
    against a reference PNG;
  - synthetic test scenes with reference PNGs computed directly from each scene's coordinates and colours, including
    bounds-check tests for overflowing display pitches and truncated capture records;
  - patches for ps3recomp: the `rsx_raw_hooks` table (safe to install while guest threads run and synchronised with
    display-buffer updates) and the `PS3RECOMP_RSX_BAISER` option (Windows-only until ps3recomp moves from SDL2 to
    SDL3).
- Render targets and memory (first part of step 2 of the plan):
  - colour render targets held on the GPU in their own format: 13 of the RSX's colour surface formats map to an
    SDL3 texture format with the same bits (G8B8 has none yet). Write-back stores each pixel in the RSX's big-endian
    layout and sets the unused bits of the X formats (such as X8R8G8B8) to 0 or 1, as the format's name says;
  - colour clears write `COLOR_CLEAR_VALUE` as one pixel of the surface's own format. Clears of G8B8, of the two
    float formats and of swizzled surfaces are skipped with a one-time warning, so no target of those exists yet.
    Depth and stencil clears are ignored;
  - a new target is loaded from guest memory. Before a clear into a target or a flip that shows it, the renderer
    reloads the rows that something else wrote since it last looked. It finds them by hashing each row, or skips the
    check while ps3recomp's page-write watch says nothing wrote the target's pages;
  - write-back copies, in each row, only the span of pixels the GPU drew. It runs before each label, report or other
    write the game can order against GPU output (the `sync` hook), for targets in main memory and for local targets
    of at most 4096 pixels, and the renderer then waits for the GPU to finish before the write happens. It also runs
    for the targets under a CPU copy that ps3recomp's FIFO walker (the thread that reads the game's RSX commands) is
    about to read (`guest_read`);
  - after a walker CPU copy writes guest memory (`guest_wrote`), the targets over that memory take the written
    pixels;
  - when a surface uses a target's memory in another format or pitch, or overlaps it, the target is written back and
    dropped, and the new surface is loaded from guest memory. A target that grows keeps what the GPU drew;
  - a display buffer is shown straight from an A8R8G8B8 or X8R8G8B8 target that has its offset and pitch and covers
    it. Otherwise the targets over it are written back and the display buffer is read from guest memory;
  - `brr.h`: `brr_guest_fn` now returns `uint8_t*` instead of `const uint8_t*`, because the renderer writes targets
    back through it. `brr_desc` has two optional callbacks, `watch` and `clean_since`, for a page-write watch;
    `src/ps3recomp_glue.c` fills them when ps3recomp's watch is on;
  - `brr_replay` takes each flip at its record in the capture, instead of at the next hook that takes queued flips;
  - tests: the `memory` test (`brr_memory_test`) and the golden scene `flip_then_write`.
- Depth and stencil targets (second part of step 2 of the plan):
  - the RSX's depth and stencil surface (the zeta surface) now has a render target, a depth target. Its location,
    offset, pitch and format come from `DMA_ZETA`, `SURFACE_ZETA_OFFSET`, `SURFACE_PITCH_Z` and the depth field of
    `SURFACE_FORMAT`; bit 12 of `CONTROL0` makes its depth a float. Depth targets follow the colour targets' memory
    rules: they are loaded from guest memory, checked for writes by something else, and updated by walker writes.
    They are written back before walker reads and at labels (in main memory, or local and at most 4096 pixels), and
    written back and dropped when another surface uses their memory;
  - texture formats: `Z16` is held as `D16_UNORM`, and `Z16` with float depth (E4M12) as `D32_FLOAT`. `Z24S8` is
    held as `D24_UNORM_S8_UINT`, or as `D32_FLOAT_S8_UINT` where the GPU lacks `D24_UNORM_S8_UINT`. `Z24S8` with
    float depth (E8M16) is held as `D32_FLOAT_S8_UINT` in a remapped form, so all 2^24 depth values come back exact,
    including infinity and values above 1;
  - `CLEAR_SURFACE`'s depth and stencil bits clear the zeta surface, together or alone, over the same area as a
    colour clear. The clear writes the bits of `ZSTENCIL_CLEAR_VALUE` as they are. A clear of only some colour
    channels is still skipped, but its depth and stencil part now runs;
  - the renderer's first shaders (HLSL in `src/shaders`) move depth and stencil between depth targets and guest
    memory. SDL3's own copies don't work for depth textures: on Vulkan it copies depth and stencil together, which
    Vulkan forbids, and on Direct3D 12 it can copy depth only as whole textures. `tools/build_shaders.py` compiles
    the shaders to DXIL and SPIR-V and writes them into `src/shaders/shaders.h`. The header is committed, so a build
    needs no shader compiler. On a GPU that accepts neither format, such as Metal, depth and stencil clears are
    skipped with a message on `stderr`;
  - a depth target that grows is written back and dropped. The renderer then makes it again from guest memory, at
    the larger width and the larger height of the old and new sizes;
  - when the open command buffer holds more than 256 MB of released textures and transfer buffers (from loads,
    depth write-back, and targets dropped or grown), the renderer submits it, so a long run of them can't use up GPU
    memory;
  - tests, in the `memory` test: each depth format's guest-memory layout after clears, 65536 `Z24S8` depth values,
    every `Z16` depth value and every stencil value through the GPU and back, a depth target that grows, depth
    memory reused as a colour surface, and game and walker writes into depth memory.
