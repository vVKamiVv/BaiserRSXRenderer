# BaiserRSXRenderer

A GPU renderer for PS3 static recompilations built on
[ps3recomp](https://github.com/sp00nznet/ps3recomp). It is meant to draw what a game asked the PS3's graphics chip (the
RSX) to draw, on Direct3D 12, Vulkan or Metal through SDL3's GPU API. It is the PS3 sibling of
[BaiserPortableRenderer](https://github.com/vVKamiVv/BaiserPortableRenderer), which does the same for PSP recomps.

> **Planning stage.** There is no code yet. [docs/plan.md](docs/plan.md) lists the gaps in ps3recomp's renderers that
> this renderer is meant to close, how it is to be built, and the order of the work.

**No game data is in this repository.** The renderer only draws the commands a recompiled game sends it at run time.
Its tests use no game files.

## Where it sits

ps3recomp keeps the work that happens before the graphics chip:
- the game's cellGcm library calls;
- the walk of the game's RSX command buffer (the FIFO);
- the labels and semaphores the game waits on.

The renderer receives every RSX method (one FIFO command: a method number and its argument) that this walk decodes,
and handles the rest:
- render targets, and keeping them in step with the PS3's memory;
- textures;
- the game's own vertex and fragment programs, translated into shaders for the host GPU;
- occlusion queries;
- presenting the frame.

This repository holds a small set of patches for ps3recomp. They add a hook table that passes the renderer those
methods. A port (a game's recomp project) applies the patches and selects this renderer in its `main.cpp`. Ports
that don't select the renderer keep ps3recomp unchanged.

The renderer is to be offered to [PSRecomp-AutoToolkits](https://github.com/Vorlain/PSRecomp-AutoToolkits), whose
PS3 toolkit builds on ps3recomp.

## Testing

The renderer is built and tested without any game first:
- recorded RSX command streams, replayed by a small host program;
- ps3recomp's synthetic test scenes;
- new synthetic scenes written with PSL1GHT's command writers.

Each test compares the frame with a stored reference image.

[Project Pyrrhus](https://github.com/undecuple/project-pyrrhus), a recomp of Killzone 2, comes after that, as the
first game. Its frames are compared with ps3recomp's live-draw renderer and with RPCS3. Neither reference is
pixel-exact, so that comparison looks for large differences. The game files come from the tester's own copy of the
game. None are in this repository, and the tests in it never need them.

## Licence and credits

BaiserRSXRenderer is under the [Mozilla Public License 2.0](LICENSE).

- [ps3recomp](https://github.com/sp00nznet/ps3recomp) (MIT), by sp00nznet and its contributors: the runtime the
  renderer plugs into.
- [SDL3](https://github.com/libsdl-org/SDL) (zlib): the GPU API, window and input.
- [Project Pyrrhus](https://github.com/undecuple/project-pyrrhus) (MIT), a recomp of Killzone 2: its patches to
  ps3recomp showed how to do occlusion queries, write-back of only the render targets the SPUs read, and pipelines
  loaded at start-up. Code comments name the patch behind each idea that is reused.
- [PSL1GHT](https://github.com/ps3dev/PSL1GHT) (MIT): the RSX command writers and the `cgcomp` assembler used to write
  test scenes.
- [Mesa](https://gitlab.freedesktop.org/mesa/mesa)'s nv30 driver (MIT): a reference for the NV40 shader encoding and
  formats. Any table copied from it keeps its MIT notice.
- [RPCS3](https://github.com/RPCS3/rpcs3) (GPL-2.0) is read only to see how its renderer solves the same problems.
  None of its code is used here.
