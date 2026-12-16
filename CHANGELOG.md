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
