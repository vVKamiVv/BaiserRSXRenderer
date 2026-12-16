# Vendored from ps3recomp

`rsx_dispatch.c` and `rsx_dispatch.h` are copied, unchanged apart from line endings, from
[ps3recomp](https://github.com/sp00nznet/ps3recomp) at commit `e85647a33ce5f9391788f0e3f52ab395a7fe6a89`
(`libs/video/`). They are under the MIT licence in [LICENSE](LICENSE). The renderer uses them as its register file:
a copy of every RSX register's last written value, plus the decoded getters.

`ps3emu/ps3types.h` and `ps3emu/log_first.h` are small stand-ins written for this repository (MPL-2.0). They provide
only the types and the macro that `rsx_dispatch.c` uses.
