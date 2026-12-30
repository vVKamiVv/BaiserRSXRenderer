# Vendored from ps3recomp

`rsx_dispatch.c`, `rsx_dispatch.h` and `rsx_tiling.h` are copied, unchanged apart from line endings, from
[ps3recomp](https://github.com/sp00nznet/ps3recomp) at commit `e85647a33ce5f9391788f0e3f52ab395a7fe6a89`
(`libs/video/`). They are under the MIT licence in [LICENSE](LICENSE); `rsx_tiling.h` also carries the MIT notice of
envytools, whose model of the tiling its address formula is derived from. The renderer uses `rsx_dispatch` as its RSX
register file: a table holding every RSX register's last written value, plus getter functions that decode register
bitfields. From `rsx_tiling.h` it uses only the struct `rsx_tile`, two constants and `rsx_tile_address`, the place in
main memory where a bound tile keeps each byte of the RSX's view; the functions it declares are ps3recomp's and are not
built here.

`ps3emu/ps3types.h` and `ps3emu/log_first.h` are small stand-ins written for this repository (MPL-2.0). They provide
only the integer types and logging macro that `rsx_dispatch.h` and `rsx_dispatch.c` use.

At build time, `CMakeLists.txt` renames the 21 external functions in `rsx_dispatch.c` and `rsx_dispatch.h` to `brr_*`
through `PUBLIC` compile definitions on the `brr_rsx_dispatch` target. This avoids modifying the vendored files while
preventing symbol clashes with ps3recomp's own copy in a combined link.
