# Patches for ps3recomp

These patches let a recompiled game project (a **port**) draw with BaiserRSXRenderer. They apply to
[ps3recomp](https://github.com/sp00nznet/ps3recomp) at commit `e85647a33ce5f9391788f0e3f52ab395a7fe6a89`, the commit
pinned by [PSRecomp-AutoToolkits](https://github.com/Vorlain/PSRecomp-AutoToolkits), and are refreshed when that pin
moves. Ports that do not select BaiserRSXRenderer do not need them.

## Included patches

- **`ps3recomp/0001-raw-hooks.patch`**: adds `libs/video/rsx_raw_hooks.h`, the `rsx_raw_hooks` callback table
  (including the `tile` hook for RSX tile bindings and unbindings) and `rsx_raw_hooks_set`, plus hook calls in
  `libs/video/cellGcmSys.c`. `rsx_raw_hooks_set` replays already-registered display buffers and bound tiles;
  `gcm_tile_publish` calls the `tile` hook under the same lock that orders display-buffer updates. When no table is
  set, ps3recomp behaves as before.
- **`ps3recomp/0002-select-baiser.patch`**: adds the `PS3RECOMP_RSX_BAISER` and `PS3RECOMP_BAISER_DIR` CMake options
  in `CMakeLists.txt`, a BaiserRSXRenderer branch in `templates/project/main.cpp` and `runtime/host/host_posix.c`, and
  Windows stubs in `runtime/host/host_stubs.c` so `ps3recomp_host` (ps3recomp's synthetic test harness) builds on
  Windows when `PS3RECOMP_RSX_BAISER` is `ON`.

`libs/video/rsx_raw_hooks.h` is a byte-for-byte copy of
[include/brr/rsx_raw_hooks.h](../include/brr/rsx_raw_hooks.h), under the MIT licence like ps3recomp.

## What a port must ship

The renderer compiles the game's shaders at run time, so a port must ship two more files in the folder of its own
executable: `brr_shader_compiler.exe`, which the build makes, and `dxcompiler.dll` from DXC, with DXC's licence files.
Without the two, the renderer skips every draw. "From a program to a host shader" in
[docs/building.md](../docs/building.md) has the details.

## Applying the patches

From any directory, apply both patches to a `ps3recomp` checkout at `e85647a33ce5f9391788f0e3f52ab395a7fe6a89`:

```sh
git -C <path-to-ps3recomp> apply <path-to-BaiserRSXRenderer>/patches/ps3recomp/0001-raw-hooks.patch
git -C <path-to-ps3recomp> apply <path-to-BaiserRSXRenderer>/patches/ps3recomp/0002-select-baiser.patch
```

Then configure ps3recomp with `clang-cl` and
`-DPS3RECOMP_RSX_BAISER=ON -DPS3RECOMP_BAISER_DIR=<path-to-BaiserRSXRenderer>`.
`PS3RECOMP_RSX_BAISER` is Windows-only until ps3recomp moves from SDL2 to SDL3 (off Windows, ps3recomp links SDL2,
whose C symbols clash with SDL3), and ps3recomp requires `clang-cl` on Windows.

To build this repository's tests against a patched checkout instead, configure this repository with `clang-cl` and
`-DBRR_PS3RECOMP_DIR=<path-to-ps3recomp>` (see [docs/building.md](../docs/building.md)).
