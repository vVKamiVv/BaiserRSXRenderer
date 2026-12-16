# Changelog

## Unreleased

- The repository: licence, README and plan. No code yet.
- Plan: the design from the research step. It covers the hook-table patches for ps3recomp, SDL3 workarounds,
  correct-by-default memory sync, new shader translators and testing without a game.
- Skeleton (step 1 of the plan):
  - the renderer library on SDL3's GPU API, with a window and a headless mode;
  - the register file, vendored from ps3recomp;
  - colour clears bounded by the scissor and the surface clip, MRT, and antialiased surfaces at sample resolution;
  - flips and present, including display buffers that only guest memory holds;
  - capture files of the renderer's inputs, and `brr_replay`, which draws them again and compares the frame with a
    reference image;
  - synthetic test scenes with expected images worked out from each scene's numbers;
  - patches for ps3recomp: the `rsx_raw_hooks` table, and the option that selects this renderer.
