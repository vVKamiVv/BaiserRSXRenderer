# Patches for ps3recomp

These patches let a port draw with BaiserRSXRenderer. They apply to
[ps3recomp](https://github.com/sp00nznet/ps3recomp) at `e85647a33ce5f9391788f0e3f52ab395a7fe6a89`, the commit that
PSRecomp-AutoToolkits pins. They are refreshed when that pin moves. A port that doesn't select the renderer doesn't
need them.

| Patch | What it changes |
|---|---|
| `ps3recomp/0001-raw-hooks.patch` | Adds `libs/video/rsx_raw_hooks.h`, the hook table, and the calls to it in `libs/video/cellGcmSys.c`. With no table set, ps3recomp behaves as before. |
| `ps3recomp/0002-select-baiser.patch` | Adds the `PS3RECOMP_RSX_BAISER` CMake option, and a BaiserRSXRenderer branch to `templates/project/main.cpp` and the host test harness `runtime/host/host_posix.c`. Also lets the harness build on Windows. |

`libs/video/rsx_raw_hooks.h` is a copy of [include/brr/rsx_raw_hooks.h](../include/brr/rsx_raw_hooks.h), under the
MIT licence like ps3recomp.

## Applying them

```sh
git -C <ps3recomp> apply <BaiserRSXRenderer>/patches/ps3recomp/0001-raw-hooks.patch
git -C <ps3recomp> apply <BaiserRSXRenderer>/patches/ps3recomp/0002-select-baiser.patch
```

Then configure ps3recomp with `-DPS3RECOMP_RSX_BAISER=ON -DPS3RECOMP_BAISER_DIR=<BaiserRSXRenderer>`. On Windows,
ps3recomp builds only with `clang-cl`.

To build the renderer's own tests against a patched checkout instead, configure this repository with
`-DBRR_PS3RECOMP_DIR=<ps3recomp>`.
