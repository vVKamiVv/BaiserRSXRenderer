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
