# BaiserRSXRenderer

A GPU renderer for PS3 static recompilations built on
[ps3recomp](https://github.com/sp00nznet/ps3recomp). It is meant to draw what a game asked the PS3's graphics chip (the
RSX) to draw, on Direct3D 12, Vulkan or Metal through SDL3's GPU API. It is the PS3 sibling of
[BaiserPortableRenderer](https://github.com/vVKamiVv/BaiserPortableRenderer), which does the same for PSP recomps.

> **Planning stage.** There is no code yet. [docs/plan.md](docs/plan.md) lists the gaps in ps3recomp's renderers that
> this renderer is meant to close, how it is to be built, and the order of the work.

**No game data is in this repository.** The renderer only draws the commands a recompiled game sends it at run time.
Its tests are not to use any game files.

## Where it sits

ps3recomp keeps everything up to the graphics chip:
- the game's cellGcm library calls;
- the walk of the game's RSX command buffer (the FIFO);
- the labels and semaphores the game waits on.

The renderer receives every RSX method (a command that sets one RSX register) that this walk decodes, and handles
the rest:
- render targets, and keeping them in step with the PS3's memory;
- textures;
- the game's own vertex and fragment programs, translated into shaders for the host GPU;
- occlusion queries;
- presenting the frame.

A port (a game's recomp project) selects this renderer the same way it selects ps3recomp's built-in ones: in its
`main.cpp`, through three functions: init, present and message pump.

The renderer is to be offered to [PSRecomp-AutoToolkits](https://github.com/Vorlain/PSRecomp-AutoToolkits), whose
PS3 toolkit builds on ps3recomp.

## Test game

[Project Pyrrhus](https://github.com/undecuple/project-pyrrhus), a recomp of Killzone 2, is the first test game. Its
frames are compared with two references:
- ps3recomp's live-draw renderer, which Project Pyrrhus uses today;
- RPCS3 running the same scenes.

Neither reference is pixel-exact, so the comparison looks for large differences, not exact matches. The game files
come from the tester's own copy of the game. None are in this repository, and its tests are never to need them.

## Licence and credits

BaiserRSXRenderer is under the [Mozilla Public License 2.0](LICENSE).

- [ps3recomp](https://github.com/sp00nznet/ps3recomp) (MIT), by sp00nznet and its contributors: the runtime the
  renderer plugs into.
- [SDL3](https://github.com/libsdl-org/SDL) (zlib): the GPU API, window and input.
- [RPCS3](https://github.com/RPCS3/rpcs3) (GPL-2.0) is read only to see how its renderer solves the same problems.
  None of its code is used here.
