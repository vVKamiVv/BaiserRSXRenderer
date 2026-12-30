# Plan

This plan lists what BaiserRSXRenderer is meant to fix in ps3recomp's graphics, how it is to be built, and in what
order. Step 1 (the skeleton), the first five parts of step 2 (colour targets, depth and stencil targets, swizzled
render targets, NV0039 memory-to-memory copies and FIFO subchannel bindings, then tiled main memory) and the first
three parts of step 3 (the shader program decoders, the HLSL emitter and the DXC helper, then drawing) are done; see
[building.md](building.md) for how to build and test them.

File references are to ps3recomp at `e85647a` (2026-11-22), under `libs/video/` unless a path says otherwise.
References under `port/` are to [Project Pyrrhus](https://github.com/undecuple/project-pyrrhus) at `1b95f51`.

## What ps3recomp's renderers lack

ps3recomp walks the game's RSX command buffer (the FIFO) on a host thread, the frame-clock thread that
`templates/project/main.cpp:204` starts. The walk itself is `gcm_rsx_process_fifo_unlocked` (`cellGcmSys.c:2447`).
It feeds one of three separate draw paths:

- **D3D12 (`rsx_d3d12_backend.c`):** the default on Windows. It uploads only a texture's first mip level. It has no
  polygon offset, depth bounds, user clip planes or point size. It waits for the GPU to finish at every flip.
- **Live draw (`rsx_live_draw.c`):** a second, separate D3D12 engine. It is off unless the `RSX_LIVE_DRAW`
  environment variable is set to 1.
- **The register-file draw engine (`rsx_draw_engine.c`):** keeps its own copy of the RSX registers and builds draws
  from them. The Vulkan and Metal backends use it.

The table lists gaps in the register-file draw engine, and in code that more than one path uses: the FIFO walk in
`cellGcmSys.c`, the shader translators and the texture decoder.

| Gap | Where | What it breaks |
|---|---|---|
| glslang translates each generated HLSL shader to SPIR-V on the command-buffer thread, taking 20-150 ms per shader | `rsx_shader_spirv.cpp:17-18` | Stutter the first time each shader is used, such as on entering a new area |
| Render targets are written back to the PS3's memory only in two cases: an RSX 2D transfer (NV3089) reads them, or a draw samples one as a texture in another format | `rsx_draw_engine.c:1096`, `:1760`, `:1811` | Effects that the SPUs (the Cell's co-processors) compute from a rendered image, such as post-processing and lighting, read stale bytes |
| Occlusion queries always answer "visible" | `cellGcmSys.c:2383` | Lens flares, fades, and any culling a game does from query results |
| Most render-target formats become RGBA8 | `rsx_draw_engine.c:700-708` | Precision and blending of 16-bit (R5G6B5, X1R5G5B5) and single-channel (B8) targets |
| Textures: some formats are not decoded. There is no LOD bias and no anisotropic filtering. Changes are found by hashing a sample of each texture's bytes, so in a texture over 16 KB a small write can go unseen for up to 8 frames | `rsx_texture_layout.c:61-96`, `rsx_draw_engine.c:1880`, `:1462-1497` | Missing or stale textures |
| The fragment-program translator keeps the 16-bit (H) and 32-bit (R) registers apart, although on the RSX each H register is half of an R register. It also drops the third source's absolute-value flag and ignores destination precision | `rsx_fp_decompiler.c:397`, `:817` | Wrong results in programs that mix register sizes or rely on precision clamping |
| The fragment-program instructions LIT, DST, DP2A, RFL, TEXBEM and CAL/RET are not translated. Loops run the wrong number of iterations | `rsx_fp_decompiler.c:889-899`, `:907-909`, `:1111-1119` | Missing or wrong effects in the programs that use them |
| The CPU decodes every vertex, for every draw | `rsx_draw_engine.c:2760-2850` | CPU time per draw |
| ps3recomp's host test scenes check only the centre pixel of the frame | `runtime/host/host_posix.c:1692-1700` | Regressions elsewhere in the frame go unseen |

Project Pyrrhus, a recomp of Killzone 2, fixes several of these on the live-draw path with its own patches under
`port/patches/`:
- occlusion queries;
- write-back of the render targets the SPUs read;
- a pipeline cache loaded at start-up;
- 2x internal resolution.

A comment in its `main.cpp` records a cost. Writing back render targets in RSX local memory that nothing read cost
about 60 ms of GPU waits per frame (`port/kz2/main.cpp:1164-1169`). Patch 6008 added that write-back: every
local-memory colour target, at every sync point such as a semaphore release. A later diagnostic, patch 2084, hooked
every SPU DMA read and found that the SPUs read only main-memory surfaces. Patch 6056 names two of them, 640x360 and
320x180 downsamples. The local write-back fed no reader. Write-back therefore has to follow what is actually read,
target by target.

## Design

### Where it attaches

- **Raw RSX methods.** An RSX method is one command in the FIFO: a method number and its argument.
  - ps3recomp keeps the command-buffer walk, JUMP/CALL and the semaphore waits.
  - A new hook table passes the renderer every method the walk decodes, in FIFO order (except the NV406E semaphore
    commands, which the walk handles; a release arrives as a `sync` call). It also tells the renderer of each
    flip, display-buffer change and tile binding, and calls it before each label and report write.
  - The hook table also reports writes that ps3recomp makes to the PS3's memory on the game's behalf, such as SPU DMA.
    Writes by the PPU (the main CPU) are found through ps3recomp's page-write tracking (see "Correct by default").
  - The renderer keeps its own register file: a copy of every RSX register's last written value. It is
    ps3recomp's `rsx_dispatch.c` (MIT), copied unchanged.
  - ps3recomp's own backend interface (`rsx_draw_backend`, 40 callbacks) is not used, for three reasons:
    - its layout differs between ps3recomp versions;
    - it passes HLSL that ps3recomp generated, not the game's shader microcode;
    - it has no labels, reports or occlusion queries.
- **A patch set, not a fork.** The changes to ps3recomp are a small set of patches kept in this repository.
  - A port applies them only when it selects this renderer. They target the ps3recomp commit that
    PSRecomp-AutoToolkits pins (`e85647a`).
  - The patches are refreshed when that pin moves.
  - The core patch adds the hook table to `cellGcmSys.c`.
  - The 2D engines are to move to the renderer, so render targets can stay on the GPU. So far it makes only the NV0039
    copies, on the CPU. The engines are NV3062 and NV309E (the linear and swizzled destination surfaces), NV308A
    (image data written inline in the FIFO), NV3089 (scaled image copy) and NV0039 (memory copy).
    In ps3recomp the 2D engines copy on the CPU, and NV0039 is not implemented: the walk only logs it.
- **SDL2.** On Linux and macOS, ps3recomp uses SDL2 for pads (cellPad) and audio (cellAudio). On Windows it does not
  use SDL2. SDL3 replaces SDL2 there once the renderer runs on Linux and macOS.

### SDL3's GPU API

One backend, SDL3's GPU API, covers Direct3D 12, Vulkan and Metal. SDL3 gives no access to the native Direct3D 12,
Vulkan or Metal objects underneath, so the renderer cannot fall back to the native API for a missing feature. Each
missing feature is emulated with what SDL3's GPU API offers. A row that says "Planned" is not built yet; "Not
implemented yet" in [building.md](building.md) says what draws do until then:

| Missing in SDL3 | Emulation |
|---|---|
| Occlusion queries. Graphics shaders can't write to storage buffers or textures, so a fragment shader can't count either | Planned (step 6): an extra R32_FLOAT colour target with additive blending while a query is active. The renderer sums it when the game reads the report. Tested on Direct3D 12: the count is exact. |
| Logic ops | Planned: the fragment shader reads a copy of the target. Only draws that enable a logic op pay for the copy. |
| Depth bounds | Planned: the fragment shader tests a copy of the depth buffer. |
| Separate stencil reference and masks for front and back faces | Planned: front and back faces are drawn as two draws. |
| The blend constant's alpha as a factor for colour | `src/state.c` puts the alpha into the constant's colour channels. A blend that uses the constant's colour as well gets the colour for both. |
| Point size on Direct3D 12 | Planned: points are drawn as quads. |
| Primitive restart | The CPU converts every primitive to a list of points, lines or triangles, and starts a new strip or fan in that list at each restart index (`src/vertex.c`, and `order_vertices` in `src/brr.c`). |
| Room for the samplers of a command buffer on Direct3D 12. SDL 3.4.22 keeps them in a heap of 2048 and takes a new heap only when that one is already full, so a draw whose samplers don't fit in the rest writes past its end (`D3D12_INTERNAL_WriteGPUDescriptors` in `SDL_gpu_d3d12.c`; Direct3D's debug layer reports error 646) | `src/brr.c` counts the samplers that a command buffer binds (`samplers`) and submits it before a draw that would not fit. |
| GPU copy between a buffer and a texture | Planned: a compute shader does the copy. |
| Working copies of depth textures. On Vulkan, SDL3 copies a texture's depth and stencil to and from buffers together, which Vulkan forbids. On Direct3D 12, it copies depth only as whole subresources (here, whole textures), so it can't move a rectangle of a depth target to or from memory, or copy part of one depth texture into another | The renderer's own shaders (`src/shaders`). A clear draws the depth from a uniform and sets the stencil through the stencil reference. A load uploads host depth values and stencil bytes as two textures; one draw writes the depth and sets the stencil to 0, then one draw per stencil bit sets that bit through the stencil write mask. Write-back draws the depth as guest bits into an R32_UINT texture. It reads the stencil back one bit per draw: an EQUAL stencil test passes only where the bit is set, and additive blending adds the bit's value into an R8_UNORM texture. The renderer downloads both and packs them into guest words on the CPU. A depth target that grows is written back and made again from guest memory, at the larger width and the larger height of its old and new sizes. Tested on Direct3D 12 and Vulkan: in the `memory` test, 65536 Z24S8 depth values, every Z16 depth value and every stencil value come back exact; in a one-off run, all 2^24 Z24S8 depth values, unorm and float. |
| The base vertex in the shader's vertex ID | Planned (step 5): the base vertex is passed in a uniform, and draws use a first vertex of 0. Until then, no translated shader uses the vertex ID: the CPU writes the vertices in the order that the draw names them. |
| A pipeline cache | The renderer keeps the shaders and pipelines it has made while it runs (`src/pipeline.c`). Planned: a disk cache of the translated shader bytecode, and creating the pipelines a game needs at start-up. |

Every RSX surface and texture format has an SDL3 format on Direct3D 12 and Vulkan, with 2x and 4x MSAA. This was
tested with one GPU vendor's drivers and with the two software devices below. D24S8 falls back to D32S8 where a
driver lacks it. The RSX's float depth formats are held in 32-bit float depth textures, and a shader turns them
back into guest bits on write-back (see "Hardware facts"). 16-bit float depth (E4M12) is held in D32_FLOAT as its
exact value, which is always below 1. 24-bit float depth (E8M16) reaches values above 1 and infinity, but the host
keeps depth only in the range 0 to 1. So D32_FLOAT_S8_UINT holds each guest value `d` as the float whose bits are
`(d << 5) + 0x00800000`. These floats keep the guest values' order, are never denormal (a GPU may flush a denormal
to 0), and are all below 2^-62, so all 2^24 values come back exact. Draws can't write depth in this form yet.

**CI without a GPU.** The format checks, pipeline creation and the occlusion count all passed on two software
devices, and the occlusion count was exact on both:
- WARP, Direct3D 12's software device. SDL3 has no setting to pick WARP; it always takes adapter 0, which is WARP
  on a machine with no GPU. The test ran on a modified SDL3 copy that selects WARP explicitly. Unmodified SDL3 on a
  GPU-less CI runner, such as GitHub's Windows runners, has not been run yet: there is no CI yet, and its first run
  is to check it.
- lavapipe, Mesa's software Vulkan, with unmodified SDL3. It has no 2x MSAA, only 4x, so tests that use 2x MSAA
  supersample on it instead.

### Correct by default

- Render targets are written back to the PS3's memory wherever something outside the GPU can read them. A target
  is loaded from the PS3's memory when the game wrote that memory after the renderer last did.
- A label or report reaches the PS3's memory only after the GPU work submitted before it has finished.
- Speed comes from two things, not from settings that turn correctness off:
  - ps3recomp's page-write tracking (`runtime/memory/vm_watch.h`, off unless `PS3RECOMP_VM_WRITE_WATCH=1`);
  - writing back only where a reader can exist. Reads can't be observed, only writes, so the starting rule is:
    - targets in main memory are written back at each label or report write, where the PPU and SPUs can look;
    - targets in RSX local memory are written back when a known reader appears: a 2D transfer, an NV0039 copy, a
      flip, another surface over the target, or a draw that reads vertices, indices or a fragment program there; from
      step 4 on, also a texture that samples the target in another format;
    - small local targets, colour or depth, of at most 4096 pixels (64x64), are also written back at each label or
      report write. They are copied in the same batch as the main-memory targets, and the label waits for that
      batch, as every label waits for the GPU work before it. The inFAMOUS 2 port instead lets the copies reach
      memory about a frame later; this renderer doesn't, so the game never reads a stale target.

    The games checked so far follow this rule. In Killzone 2 and 3, inFAMOUS 2, Uncharted 2 (RPCS3 issue #19845) and
    MLB 16, the PPU and SPUs read a render target only after the RSX has put it in main memory. The RSX either draws
    the target in main memory, or copies it there before the semaphore that lets the reader run. One case is open:
    inFAMOUS 2's port says the game reads a 20x11 luminance target "from VRAM" with the CPU. The port records no
    address, so it is unknown whether that target is in local memory. The small-target rule covers it either way.
    Homebrew does read local targets from the PPU, and a real PS3 returns the right data (RPCS3 issue #20212). The
    hardware allows such reads; the games checked so far don't make them.

    The hardware explains why. The PS3 Developer wiki's RSX page gives measured bandwidth for Cell reads of RSX local
    memory as 16 MB/s, against 16.8 GB/s for reads of main memory; the RSX itself reads local memory at 22.4 GB/s. At
    16 MB/s, a CPU read of one 1280x720 colour target takes about 230 ms, so a game that needs a target on the CPU
    has the RSX copy it into main memory first. Small reads, like inFAMOUS 2's 20x11 target (under 1 KB), stay cheap
    enough for a game to make; the small-target rule covers those.
  - Planned: an opt-in check mode that finds reads that the rule misses. At each label or report write, it would remove
    all access to the memory pages of local targets. A PPU or SPU read of those pages would then fault. The renderer
    would write the target back, restore access to its pages and log the read. The mode would cost nothing when off. It
    needs a second, unprotected mapping of the PS3's memory, so that the renderer's own reads (texture uploads, vertex
    fetch, the command-buffer walk) don't fault. ps3recomp doesn't provide that mapping yet.
- Vertex data stays big-endian and in the PS3's formats. The vertex shader decodes it. This comes in step 5; until then,
  the CPU converts each vertex to 32-bit floats.

### Shaders

- **New translators.** A new decoder turns the game's vertex and fragment programs into a small intermediate form,
  and one emitter writes host shaders from it. ps3recomp's translators (MIT) are read as a reference; their code is
  not used.
  - Reason: ps3recomp's translators decode and print HLSL in one pass, and later features are patched into the
    generated text.
  - Some hardware rules are unsettled: the sources disagree on them or say nothing, and no PS3 test has decided
    them. Each such rule is one **policy field**, with its default and evidence in one place. The fields are in two
    structs, and "Hardware facts" lists every field of both:
    - `brr_policy` holds the rules that decoding a program depends on, such as which bits name a register. Only the
      decoders apply them, so nothing that reads the intermediate form looks at raw bits. The defaults are in
      `brr_policy_default` (`src/program.c`). Each decoded program carries an ambiguity bit per field, set when the
      field's other setting would decode that program differently.
    - `brr_hlsl_policy` holds the rules about values, which decoding does not depend on, such as how a result is
      rounded to a 16-bit float. Only the emitter applies them, when it writes the HLSL. The defaults are in
      `brr_hlsl_policy_default` (`src/hlsl.c`). These fields have no ambiguity bits.
- **RSX rules the translators follow:**
  - Each H register is half of an R register (the default of `fp_alias`; see "Hardware facts").
  - Each instruction can have its own precision (fp32, fp16, fx12, fx9).
  - A bit in the SHADER_CONTROL register (0x40) selects whether the colour outputs come from R registers (R0, R2,
    R3, R4) or H registers (H0, H4, H6, H8). Depth comes from R1.z.
  - A fixed epilogue, code appended to every vertex program, maps its output to the host's clip space and depth
    range.
  - The vertex program's EXP and LOG write a different value to each component (x, y, z, w), not one value
    repeated in every component. A 4479-case vertex-instruction test run on a real RSX confirms this (RPCS3 issue
    #19778), and NVIDIA's NV_vertex_program2 spec says the same.
  - RCC keeps the sign of its input. This comes from NVIDIA's vertex-program specs; no RSX test covers it.
  - Condition codes start as EQ. An instruction updates them only in the components it writes. A branch is taken
    when any of the four swizzled components passes; ps3recomp tests only the first of them. These rules come from
    the NV_vertex_program2 spec.
- **Output form.** The emitter (`brr_hlsl_emit`, `src/hlsl.c`) writes a program as text in HLSL 2021, Direct3D's shader
  language. DXC, Microsoft's DirectX Shader Compiler, compiles the text to DXIL, the form Direct3D 12 takes, or to
  SPIR-V, the form Vulkan takes. "From a program to a host shader" in [building.md](building.md) says how to call both.
  - **One text serves both.** Direct3D 12 finds a shader's textures and buffers by register and space, and Vulkan by
    set and binding. SDL3 fixes the numbers for both. The emitter writes both sets of numbers on every texture,
    sampler and buffer (Vulkan's as `[[vk::binding]]` attributes), so no remapping step follows. For SPIR-V, DXC's
    option `-fvk-use-dx-position-w` gives the pixel position the same w as in DXIL.
  - **The key** (`brr_hlsl_key`) is the RSX draw state that the text depends on. The program alone is not enough. For
    example, HLSL declares a cube map and a 2D texture as different types, and the program does not say which one a
    texture unit holds. The key holds:
    - from `SHADER_CONTROL`, whether the program writes depth and whether its colour outputs are 32-bit;
    - the number of colour targets, and whether back faces read the back colours (two-sided colours);
    - each texture unit's dimension (1D, 2D, 3D or cube), and which units hold a depth texture that compares (a sample
      gives the result of comparing a reference value with the stored depth);
    - which texture coordinates are 2D (`TEX_COORD_CONTROL` bit 0), and the fog mode.

    A vertex program uses only the texture dimensions.
  - The emitter also returns what SDL3 needs to create the shader: the texture unit of each sampler slot, and the
    number of samplers and uniform buffers. Nothing has to read the compiled shader back.
  - Both stages declare the same 15 **varyings** (the values a vertex shader passes to a fragment shader), so any
    vertex shader goes with any fragment shader. An output that a vertex program does not write reads (0, 0, 0, 1). A
    back colour that it does not write copies the front colour.
- **Control flow.** A vertex program with jumps becomes a loop around a `switch`, with one case for each jump target
  and return point, and an eight-entry call stack. A ninth nested call ends the program. Fragment `IF`, `LOOP` and
  `REP` become HLSL `if` and `for`.
  - **The step limit.** The shader counts the instructions it runs. Once one vertex or pixel has run 65536 of them
    (`BRR_HLSL_MAX_STEPS`), its jumps and loops stop. A vertex program ends there; a fragment program leaves its loops
    and runs on to its end. The number is the limit in NVIDIA's NV_vertex_program2 and NV_fragment_program2 specs. It
    makes every program end. It does not make a draw fast, because it counts for each vertex or pixel alone.
  - `KIL`, which discards a pixel, only marks it, and the discard comes after the program has run. SPIR-V's discard
    ends the pixel at once, but the pixels beside it still need its values to choose their mip levels.
- **DXC.** DXC runs in a separate helper program, `brr_shader_compiler` (`src/shader_compiler.c`), rather than inside
  the game's process. DXC cannot cancel an in-flight compile, pathological programs can keep it busy for about 16
  minutes, and a crash inside DXC would otherwise end the game. Running DXC out of process lets `src/dxc.c` enforce a
  per-compile time limit (`BRR_DXC_LIMIT_MS`, 30 s) and restart the helper after a timeout or crash, while keeping one
  helper process alive per thread between compiles. "From a program to a host shader" in [building.md](building.md)
  covers calling `brr_dxc_open` and `brr_dxc_compile`, packaging the two required files, error recovery and handle
  lifetime.
  - Measured compile times through the helper on Windows x64 (starting the helper takes about 15 ms):
    - a fragment program of one line: 6.1 ms (4.7 ms with DXC loaded into the calling program);
    - a chain of 60 multiply-adds, one in five a texture sample: 12.2 ms as DXIL and 9.2 ms as SPIR-V; 400 instructions
      of the same kind: about 70 ms;
    - ordinary textured programs as DXIL: 512 instructions in 0.16 s, 1024 in 0.5 s, 1632 in 1.3 s;
    - every instruction conditional, half precision, as DXIL: 512 instructions in 2.2 s, 1632 in 9.2 s;
    - every instruction conditional, one in five a texture sample, as SPIR-V: 512 instructions in 8.2 s, 1024 in 36 s
      (over the 30 s limit), 1632 over 45 s.
  - DXC recurses along chains of instructions, and a long program can overflow a default 1 MiB stack. Each compile
    therefore runs inside the helper on a thread with a 64 MiB stack.
  - SPIR-V is compiled without optimisation (`-Od`), because the graphics driver optimises it anyway. For a
    1000-instruction program, this cut DXC's time to a thirtieth; it saves little for programs that sample textures.
    DXIL keeps DXC's optimiser on.
  - Remaining limits (unbounded helper memory, no early cancel, unbounded driver compile time and non-sandboxed
    execution) and platform test status (Windows tested with real `dxcompiler.dll`; Linux tested with a stand-in
    library only; macOS untried) are detailed under "Known limits of shader programs" in [building.md](building.md).
  - Metal support comes later: SPIRV-Cross converts the SPIR-V to MSL.
  - Since DXC 1.8.2502, DXC signs DXIL itself, so `dxil.dll` isn't shipped.
  - The Windows SDK's DXC can't produce SPIR-V. The Vulkan path needs DXC's GitHub release build or the Vulkan SDK's.
  - SDL_shadercross isn't used at run time. It has no releases yet. By default its HLSL-to-DXIL path runs DXC twice:
    HLSL to SPIR-V, back to HLSL through SPIRV-Cross, then to DXIL.
- **Exact arithmetic.** Every value in the emitted text is `precise`, an HLSL keyword. DXC then neither reorders
  arithmetic nor fuses a multiply and an add into one step. The same instructions therefore give the same position in
  every shader, and NaN and infinity are kept.
  - A not-equal is written `!(x == y)`. DXC compiles `x != y` to a compare that fails for NaN in SPIR-V and passes for
    it in DXIL.
  - The emitter's own NaN checks are `isnan()` or integer bit tests, never a self-compare such as `x == x`. DXC's
    default fast math deletes self-compares. `precise` stops DXC doing so, but a GPU driver may still do it.
    ps3recomp's NaN cleanup of fragment outputs, `(_o == _o) ? _o : 0`, is such a self-compare; compiled by DXC with
    default flags, it would do nothing.
- **Constants.** The emitted shader reads its constants from **uniform buffers**: blocks of values that the CPU sets for
  each draw and the shader only reads. The text holds none of the constants' values, so a constant change never forces
  a recompile. This matters most for a fragment program, which carries its constants inside its microcode (**inline
  constants**), where games patch them. The program's hash leaves them out for the same reason.
  - A buffer holds 256 constants, because SDL3's Vulkan backend lets a shader read only 4 KiB of a uniform buffer.
  - SDL3 gives each stage four uniform buffers. Buffer 0 holds other values of the draw, which leaves three for
    constants. The 512 vertex constants fill two. A fragment program can have up to 768 inline constants.
    "From a program to a host shader" in [building.md](building.md) lists what each buffer holds.
- **Compiling never blocks drawing.** Programs compile off the command-buffer thread. Until a program is ready, an
  interpreter shader draws with it: one generic shader that runs the program's intermediate form, in a packed
  encoding, rather than its microcode. The interpreter then needs no decoding rules of its own; they all stay in the
  decoder. It must follow the same rules about values (`brr_hlsl_policy`) as the emitter. Otherwise a draw would change
  when its compiled shader is ready. Compiled shaders go into a disk cache. None of this is built yet: today the draw
  that first uses a program waits for DXC, and compiled shaders are kept only while the renderer runs.

### Window and extras

The window and present work as in [BaiserPortableRenderer](https://github.com/vVKamiVv/BaiserPortableRenderer).
Post-processing, the pipeline warm-up list and texture packs are to follow it too; none of them is built yet.

## Testing without a game

The renderer is built and tested without any game first:

- **A replay host:** a small program that feeds the renderer RSX methods and memory blocks recorded in files. The
  renderer can record the methods and memory of the frames it draws in the same file format.
- **ps3recomp's synthetic host scenes,** built for Windows and run through this renderer. About twenty scenes cover
  textures, MRT, depth, mipmaps, cube maps, float targets and more. So far only the default clear scene is a test here;
  "Not implemented yet" in [building.md](building.md) says what the others do.
- **New synthetic scenes,** written by hand (`tests/scenes.c`), and later also with PSL1GHT's RSX command writers (MIT),
  which build and run on a PC. PSL1GHT's `cgcomp -a` assembles NV40 programs without NVIDIA's Cg library; some of the
  test programs come from it. Only synthetic inputs like these can go into this repository and its CI, because they
  hold no game data.
- **Golden images:** each scene has a reference image, and the frame must match it exactly (`brr_replay` can allow a
  `--tolerance`). A failing test writes a difference image. A second run checks that the output repeats.

A developer's RPCS3 captures of games they own can check the command stream locally. They never go into this
repository. They aren't complete frames: they lack the vertex-program constants, the label and report memory, and
the render targets' contents at the start of the frame.

## Order of the work

1. **Skeleton (done).** Renderer library on SDL3's GPU API, hook-table patches, colour clears, flips and present,
   captures, `brr_replay`, synthetic golden-image tests, and ps3recomp's host clear scene on Windows.
2. **Render targets and memory (under way).**
   - Done:
     - colour targets tracked by memory range and held in their own formats: every colour format except G8B8, with
       clears for all of them except the two float formats;
     - targets loaded from the PS3's memory when it changes, found by the page-write tracking when it is on and by
       hashing each row when it is off;
     - write-back of main-memory targets and small local targets at each label and report, and of any target before
       a CPU copy by ps3recomp's command-buffer walk (the walker) reads its memory;
     - the walker's CPU writes copied into the targets over them;
     - labels and reports written only after the GPU work before them has finished;
     - depth and stencil targets (Z16 and Z24S8, each with float depth or not) and their clears, tracked by memory
       range like colour targets, and moved between the GPU and the PS3's memory by the renderer's own shaders;
     - swizzled colour and depth (zeta) targets (`SURFACE_FORMAT` type 2: pixels packed into one block in 2D Morton
       order, interleaving the bits of `(x, y)` coordinates rather than storing rows in order) up to `8192x8192` for
       non-antialiased surfaces in formats up to 4 bytes per pixel, with write-back of drawn pixels, each contiguous
       byte range of a walker write split into aligned power-of-two runs, and write-back and drop when the same memory
       is reused as a linear target or another swizzled size;
     - FIFO subchannel tracking across all eight numbered subchannels (0-7) via `SET_OBJECT` (method 0, which binds a
       32-bit object handle to a subchannel), starting from the default bindings of `libgcm` (the PS3's low-level RSX
       graphics library): `NV4097` on 0, `NV0039` on 1, `NV3062` on 3, `NV309E` on 4, `NV308A` on 5, `NV3089` on 6,
       and the driver object on 7;
     - `NV0039` memory-to-memory copies executed by the renderer on the CPU (since `ps3recomp`'s walker only logs
       `NV0039`), with signed pitches, byte strides 1-4, overlapping source and destination buffered as reading the
       whole source first, render targets over the source or destination written back beforehand, and destination
       targets updated afterwards; plus single-array-per-location guest memory in `brr_replay` (so captured memory
       reads and renderer writes share one buffer) with RSX memory bounds checks (256 MB local, 512 MB main IO space);
     - tiled main memory: up to 15 main-memory tiles via the `tile` hook (rearranging the RSX's view into 64-row bands
       of 16 KB blocks interleaved across four banks, using ps3recomp's vendored `rsx_tile_address` formula); tile
       changes queued from guest PPU threads and applied on the render thread after writing back and dropping targets
       over old and new ranges (preserving any concurrent walker write that flushed targets could overwrite); tiled
       render targets and `NV0039` copies reading and writing through bound tiles using 64-row-band windows rounded out
       to 64 KB; and `BRR_REC_TILE` records in captures and `brr_replay`.
   - Left:
     - G8B8, clears of the two wide float formats (`F_W16Z16Y16X16` and `F_W32Z32Y32X32`), and swizzled targets for
       those two formats (which need the 4-byte swizzle unit);
     - clears of only some colour channels;
     - clears of, and draws to, swizzled surfaces that are antialiased, larger than `8192x8192`, over a tile, or moved
       by `WINDOW_OFFSET`;
     - the 2D engines (`NV3062`, `NV309E`, `NV308A`, `NV3089`) and `NV0039` on the GPU, once a PS3 test settles how
       `NV3089` clips, where it samples within a source pixel, how it filters and how it converts formats (see "Open
       questions"). Until then, the 2D engines stay CPU copies made by `ps3recomp`'s walker (reported to the renderer
       through the `guest_read` and `guest_wrote` hooks), and `NV0039` runs on the CPU in this renderer.
3. **Shaders (under way).**
   - Done (see "Shader programs" and "Drawing" in [building.md](building.md)):
     - the vertex program decoder: it reads the RSX's 544-slot transform program store from the slot in
       `VP_START_FROM_ID`, and decodes only the slots the program can reach through jumps, calls and `END`;
     - the fragment program decoder: it reads the program from guest memory at `SHADER_PROGRAM`, slot by slot, to
       `END` and its inline-constant slot, and refuses a program with no `END` within 8192 slots (`fp_max_slots`);
     - one intermediate form for both stages (`src/program.h`). It keeps every decoded slot's raw words and lists the
       resources each program uses;
     - `brr_policy`, one field per unsettled hardware rule that decoding depends on, and an ambiguity bit per field on
       every decoded program;
     - the program identity: a 64-bit FNV-1a hash of a canonical stream of the program. The stream leaves fragment
       inline constants out and counts a vertex program from its lowest reached slot;
     - a disassembler with two forms: an assembler-like text, and a field-by-field form that keeps every bit;
     - the `BRR_SHADER_DUMP` debug switch, which prints each new program at its first draw, live or in `brr_replay`;
     - the HLSL emitter (`src/hlsl.c`), which writes one HLSL text for each program and key. It refuses the programs
       that it can't translate; "Refused programs" in [building.md](building.md) lists them;
     - `brr_hlsl_policy`, one field for each of the nine unsettled hardware rules about values;
     - the DXC helper (`src/dxc.c`, `src/dxc_pipe.h` and `brr_shader_compiler` in `src/shader_compiler.c`), which
       compiles that text to DXIL or SPIR-V in a separate process with a per-compile time limit (`BRR_DXC_LIMIT_MS`,
       30 s) so a slow compile can be stopped and a crash inside DXC does not end the game;
     - drawing with those shaders (the "draws" section of `src/brr.c`, `src/vertex.c`, `src/state.c` and
       `src/pipeline.c`): vertices from arrays, indexed arrays, inline arrays and immediate vertices, converted on the
       CPU and sent as the vertex attributes that the emitted shaders take (step 5 changes that); every primitive, as a
       list; the viewport, clip and depth range; depth and stencil tests, blending, colour masks, culling and depth
       offset; the uniform buffers; and caches of shaders and pipelines in memory.
   - Left:
     - the interpreter shader and the disk cache. Until they exist, a new program makes the game wait for DXC;
     - the draw state, surface formats and details of blending and stencil that draws don't handle yet, and indices
       sent through the command stream. "Not implemented yet" in [building.md](building.md) lists them;
     - dropping only the shaders and pipelines that were not used lately when too many are kept, instead of all of them;
     - recovery when the graphics driver resets the GPU, which it may do when one draw takes seconds;
     - a structuring pass, which would rewrite a fragment program whose blocks do not nest as nested blocks. The emitter
       refuses such programs until the pass exists.
4. **Textures.** Until this step, each texture reads as white.
   - Every format, with swizzled and tiled layouts.
   - LOD bias and anisotropic filtering.
   - Changes found by tracking writes rather than by hashing.
5. **Vertex data** read in the vertex shader. Then draws are measured, and what shows up is made cheaper: today every
   draw decodes both its programs again and has a render pass of its own, and every submission has its own vertex
   buffers.
6. **Occlusion queries** with the blend counter, and conditional rendering.
7. **Games.** The first, Hyperdimension Neptunia, already draws its first frames, with every texture white until step 4.
   Next is Project Pyrrhus (Killzone 2), compared with ps3recomp's live-draw renderer and with RPCS3.
8. **Enhancements.** Internal resolution, MSAA, texture packs.

## Hardware facts

The renderer's defaults for these facts come from two kinds of evidence: test results that RPCS3 contributors
recorded on a real PS3 and posted on GitHub, and RPCS3 changes that fixed games. Where neither covers a fact, the
default follows what RPCS3's or Mesa's source does, read for the facts only. Each fact is coded in one place, with a
test pinned to the current default, so a later hardware result changes one place.

The rows marked `brr_policy` are the unsettled rules that decoding a shader program depends on. Each row lists its
fields in the same order in both cells. The default comes first; where the field has one other setting, it follows in
brackets. All their defaults are set in `brr_policy_default` (`src/program.c`). Each field's effect is coded in the
decoder of its stage, in the functions the row names. W0-W3 are the four 32-bit words of a fragment program slot, and
D0-D3 those of a vertex program slot, as the decoders hold them (`words` in `src/program.h`). A vertex slot can hold
one op for the vector unit and one for the scalar unit; a flow op (branch, call or return) takes the scalar unit's
place.

The rows marked `brr_hlsl_policy` are the unsettled rules about the values that shader programs compute. They are laid
out the same way. Their defaults are set in `brr_hlsl_policy_default` (`src/hlsl.c`), the emitter applies them, and
`tests/hlsl.c` draws with each field set both ways.

| Fact | Default | Evidence |
|---|---|---|
| 24-bit float depth | E8M16 with bias 127: the fp32 bits shifted right by 7. Depth values above 1 are stored. A clear stores the clear value's bits unchanged. Coded in `brr_depth_to_host` (`src/surface.c`) and `src/shaders/pack.frag.hlsl`; pinned by `tests/memory.c`. | The PS3 output of a depth-format test, posted on RPCS3 issue #19726. RPCS3 PR #19758 changed RPCS3 to match it. |
| Depth surfaces in guest memory | Each pixel is one big-endian word. Z16: a u16 of unorm16 depth. Z24S8: a u32 with unorm24 depth in bits 31-8 and stencil in bits 7-0. When bit 12 of CONTROL0 (0x03B0) is set, the depth is a float. Z16 then holds E4M12: no sign bit, a 4-bit exponent E, a 12-bit mantissa M and bias 16, worth 2^(E-16)(1 + M/4096), or M * 2^-27 when E is 0. Depth of 1 or more is stored as 0xFFFF, the largest value, just below 1. Z24S8 then holds E8M16 (the row above) in bits 31-8, and the stencil stays in bits 7-0. Coded in `src/surface.c` (`brr_zeta_format`, `brr_depth_to_host`) and `src/shaders/pack.frag.hlsl`; pinned by `tests/memory.c`. | The layouts, both float encodings and E4M12's saturation (depth 1 and 2 both stored as 0xFFFF): the PS3 output of the depth-format test on RPCS3 issue #19726. CONTROL0's bit: RPCS3's `rpcs3/Emu/RSX/rsx_decode.h`, read for the fact only. |
| Depth and stencil clear value | CLEAR_SURFACE writes ZSTENCIL_CLEAR_VALUE's bits as they are, in all four depth formats: the low 16 bits for Z16, and for Z24S8 bits 31-8 as depth and bits 7-0 as stencil. Depth and stencil are cleared together or alone, over the same area as a colour clear. Z16 has no stencil, so a stencil-only clear of Z16 does nothing. Coded in `zs_clear` (`src/brr.c`) and pinned by `tests/memory.c`. | The same PS3 output on RPCS3 issue #19726: a clear stores the clear value's bits raw in all four formats. |
| Swizzled render targets | `SURFACE_FORMAT` (`0x0208`) type 2 (bits 8-11). Size is `2^lw` x `2^lh` from bits 16-23 (`lw`) and 24-31 (`lh`), up to `8192x8192`; clears and draws clip to the scissor, surface clip and that size. Surface pitches are ignored: pixels are packed into one run of `width * height * bytes per pixel` bytes in 2D Morton order (interleaving the bits of pixel coordinates `(x, y)` from the lowest bit up, an `x` bit then a `y` bit, while both have bits left, then the longer axis's remaining bits in order). The depth (zeta) surface is swizzled whenever the colour surface is, at the same size with its own pixel size. Antialiased swizzled surfaces, those larger than `8192x8192` and those moved by `WINDOW_OFFSET` are skipped with a warning; formats wider than 4 bytes are skipped with a warning because the 4-byte swizzle unit below is not coded yet. Coded in `brr_swizzle_masks`, `brr_deposit` and `brr_extract` (`src/surface.c`) and `surface_swizzle`, `surface_target`, `bind_target`, `layout_row` and `written_bytes` (`src/brr.c`); pinned by `tests/memory.c`. | Mesa's nv30 driver: `nv30_state_validate.c` sets one type field for colour and zeta and writes the log2 sizes; `nv30_transfer.c` (`swizzle2d_ptr`) gives the Morton order; `nv30_miptree.c` never swizzles an antialiased miptree (surface). RPCS3 (read for facts only): `RSXGraphEngine.cpp` ("packed render", ignoring the surface pitch) and `TextureUtils.cpp` (`calculate_z_index`). No PS3 test recorded. |
| Swizzle unit for texels wider than 4 bytes | 4-byte words, not whole texels. ps3recomp swizzles whole texels, which is wrong. | RPCS3 PR #18627 made this change and fixed three games. |
| Tiled main memory | The tile address formula that matches the PS3 dump: RPCS3's formula and ps3recomp's `rsx_tile_address` both match it. A main-memory tile's offset and size must be multiples of 64 KB (`CELL_GCM_TILE_ALIGN_OFFSET` and `CELL_GCM_TILE_ALIGN_SIZE`), its pitch must be one `cellGcmSetTile` accepts (512 bytes to 64 KB: 1, 3, 5, 7 or 13 times a power of two times 256), and it must end at least one 64-row band below 4 GB so block numbers fit in 32 bits; any other main-memory tile is taken as unbound with a one-time warning. Local-memory tiles are ignored under ps3recomp's model (not a recorded hardware test). The bank comes from bits 4-5 of the tile word; the `tile` hook passes `cellGcmSetTile`'s stored `bank` argument, which the renderer masks to 0-3. Coded in `third_party/ps3recomp/rsx_tiling.h` (`rsx_tile_address`) and `take_tiles`, `tile_window`, `view_copy`, `surface_layout` and `nv0039_tiled` (`src/brr.c`); pinned by `tests/memory.c` and `tests/scenes.c`. | The formula: a PS3 dump of tiled main memory at pitch 8192, banks 0-3 (RPCS3 PR #19785). The bank bits: RPCS3 PR #20071, which fixed a game. The 64 KB alignment constants (`CELL_GCM_TILE_ALIGN_OFFSET` and `CELL_GCM_TILE_ALIGN_SIZE`): RPCS3's `rpcs3/Emu/RSX/gcm_enums.h`, read for the values only. |
| Colour surfaces in guest memory | Each pixel is one big-endian word: 16 bits for R5G6B5 and X1R5G5B5, 8 for B8, 32 for the other formats. The two float formats store one big-endian word per component (16-bit halves for W16Z16Y16X16, 32-bit floats for W32Z32Y32X32) in the order X, Y, Z, W. The X formats (X1R5G5B5, X8R8G8B8, X8B8G8R8) write their unused bits as 0 (Z variants) or 1 (O variants). G8B8: unknown (see "Open questions"). Coded in `src/surface.c`; `tests/memory.c` pins the 11 formats that have clears, and `tests/draw.c` a pixel that a draw writes in W16Z16Y16X16. No test covers W32Z32Y32X32 yet. | The byte swaps and channel order that RPCS3 applies to each surface format when it moves one to or from guest memory (`rpcs3/Emu/RSX/GL/GLRenderTargets.cpp`, `GLTexture.cpp`), and its comment "Prefix o = 1, z = 0". No PS3 test recorded. |
| Colour clear value | CLEAR_SURFACE writes COLOR_CLEAR_VALUE's bits as one pixel of the surface's format: the low 16 bits for a 16-bit format, the low 8 bits for B8, all 32 bits for the 32-bit formats. The two float formats: unknown (see "Open questions"). Coded in `brr_clear_value` (`src/surface.c`) and pinned by `tests/memory.c`. | Mesa's nv30 driver packs the clear colour in the surface's own format (`src/gallium/drivers/nouveau/nv30/nv30_clear.c`, `pack_rgba`). No PS3 test recorded. |
| Anti-aliasing sample positions | Unknown. Anti-aliased surfaces are drawn supersampled, one pixel per sample, instead of with host MSAA. For now the samples lie on a regular grid; the RSX's positions are to go in one table. | None recorded |
| Subchannel bindings | `SET_OBJECT` (method 0) binds a 32-bit object handle to one of the eight FIFO subchannels `(method >> 13) & 7`. Until a `SET_OBJECT` arrives, `libgcm`'s initial bindings apply: 0 `NV4097` (`0x31337000`), 1 `NV0039` (`0x31337303`), 2 unbound, 3 `NV3062` (`0x313371C3`), 4 `NV309E` (`0x31337A73`), 5 `NV308A` (`0x31337808`), 6 `NV3089` (`0x3137AF00`), 7 the driver object (`0xCAFEBABE`). Binding an unknown handle with `SET_OBJECT` prints a one-time warning on `stderr`, and later methods on that subchannel are ignored. Coded in `libgcm_objects`, `object_of` and `hook_method` (`src/brr.c`); pinned by `tests/memory.c`. | RPCS3's reset image (`rpcs3/Emu/RSX/rsx_methods.cpp`, read for facts only); PSL1GHT's `librsx` uses the same subchannels. No PS3 test recorded. |
| NV0039 (memory to memory) | `BUFFER_NOTIFY` (`0x0328`) copies `LINE_COUNT` (`0x0320`) lines of `LINE_LENGTH` (`0x031C`) bytes from `OFFSET_IN` (`0x030C`) to `OFFSET_OUT` (`0x0310`), lines signed `PITCH_IN` (`0x0314`) and `PITCH_OUT` (`0x0318`) bytes apart. `FORMAT` (`0x0324`) bits 0-7 set the source byte stride and bits 8-15 the destination byte stride (1-4: one byte read every in-stride bytes, one written every out-stride bytes). `DMA_IN` (`0x0184`) and `DMA_OUT` (`0x0188`) accept `0xFEED0000` (local) or `0xFEED0001` (main), reset to main in and local out. Overlapping source and destination copy as if the whole source were read first. Zero `LINE_LENGTH` or `LINE_COUNT` does nothing. Non-memory DMA handles, strides outside 1-4, over 64 MB copied (`LINE_LENGTH * LINE_COUNT`), a source or destination byte span over 64 MB, or spans outside the 4 GB offset range skip the copy with a one-time warning; unmapped guest memory skips it with a separate one-time warning. Coded in `nv0039_copy` and `brr_create` (`src/brr.c`); pinned by `tests/memory.c` and `tests/scenes.c`. | Method offsets, reset DMAs, signed pitches, byte strides and overlap buffering: RPCS3 (`rpcs3/Emu/RSX/NV47/HW/nv0039.cpp` and `rsx_methods.cpp`, read for facts only). Split limits (at most 2047 lines of at most `0x3FFFFF` bytes, pitches within `+-32768`): PSL1GHT's `rsxSetTransferData`. No PS3 test recorded. |
| Fragment program slots and offsets (`brr_policy`) | `fp_data_slot` = `TYPE2_ALU`: a 16-byte inline-constant slot follows each instruction that is not a flow op and has a source field of type 2 (constant). The decoder also tries the three other rules on every program: `TYPE2_ALU_NOFENCE` (not after `FENCT` or `FENCB` either), `READ` (only when a source the op reads is of type 2) and `TYPE2_ANY` (after flow ops too). `fp_branch_base` = `START`: the dword offsets of `IF`, `LOOP`, `REP` and `CAL` count from the program's first slot (`FIRST_OP`: from the first slot that is not a `NOP`). `fp_max_slots` = 8192: a program with no `END` within 8192 slots is refused. The field is clamped to 1-16384. Coded in `fp_takes_slot`, `fp_scan`, `fp_offset_to_slot` and `brr_fp_decode` (`src/fp_decode.c`); pinned by `tests/program_fp.c` and `tests/program_common.c`. | `fp_data_slot`: RPCS3's `ProgramStateCache.cpp`, its `FPToCFG.cpp`, whose `NOP` case is marked as verified on real hardware, and cgcomp's `compilerfp.cpp`. `fp_branch_base`: Mesa's `nvfx_fragprog.c` and cgcomp count from slot 0; RPCS3's start finder skips leading `NOP`s. `fp_max_slots`: Mesa's `nv30_screen.c` caps a fragment program at 4096 instructions, and each may carry a constant slot. RPCS3 read for facts only. No PS3 test recorded. |
| Fragment program fields (`brr_policy`) | `fp_cc_select` = 1: W1 bit 30 selects the condition register written (CC0 or CC1), and W1 bit 31 the one read. The absolute-value bits of sources 1 and 2 are W2 bit 18 and W3 bit 18. (0: W1 bits 30 and 31 are those absolute-value bits, and only CC0 exists.) `fp_src_prec` = 0: three 3-bit source precision fields, in W2 bits 19-21, 22-24 and 25-27 (1: one 2-bit field, in W2 bits 19-20). Coded in `fp_src`, `fp_dest` and `fp_pred` (`src/fp_decode.c`); pinned by `tests/program_fp.c` and `tests/program_common.c`. | `fp_cc_select`: current Mesa, cgcomp and RPCS3's `RSXFragmentProgram.h`; older Mesa put the absolute-value bits at W1 bits 30 and 31. `fp_src_prec`: RPCS3's `RSXFragmentProgram.h` has three fields; Mesa's `nvfx_shader.h` has one. RPCS3 read for facts only. No PS3 test recorded. |
| Fragment program behaviour (`brr_policy`) | `fp_mask0_all` = 0: a write mask of 0 writes nothing (1: it writes xyzw). `fp_lod_src1` = 1: the LOD of `TXL` and the bias of `TXB` come from source 1's x (0: from source 0's w). `fp_any_lane` = 1: flow ops and `KIL` pass when any lane of the condition swizzle passes (0: only the first lane counts). `fp_loop_signed` = 1: the `LOOP` increment, W2 bits 19-26, is signed (0: unsigned). Coded in `fp_dest`, `fp_reads`, `fp_tex_operands`, `fp_pred` and `fp_flow_fields` (`src/fp_decode.c`); pinned by `tests/program_fp.c` and `tests/program_common.c`. | `fp_mask0_all`: RPCS3's interpreter, and the vertex scalar case a real RSX settled (last row); RPCS3's decompiler and ps3recomp write xyzw. `fp_lod_src1`: RPCS3's `GLSLCommon.cpp` and ps3recomp; Mesa's `nvfx_fragprog.c` uses source 0's w. `fp_any_lane`: RPCS3's `FragmentProgramDecompiler.cpp`; ps3recomp tests the first lane. `fp_loop_signed`: RPCS3's `FragmentProgramDecompiler.cpp`; ps3recomp reads the increment as unsigned. RPCS3 read for facts only. No PS3 test recorded. |
| Vertex program conditions (`brr_policy`) | `vp_cc_rule` = `RPCS3`: a unit with no temp destination writes its result to the condition register in two cases. Either D0's output field is none (`0x1F`) and D0 bit 14 or bit 29 is set, or the output field names an output that the other unit owns. (`ENVY`: the unit writes it when D0 bit 14 is set and D0 bit 29 names the unit, 1 for vector and 0 for scalar.) `vp_test_scalar` = 1: the condition test that D0 bit 13 turns on also predicates the scalar unit's writes (0: the vector unit's only). `vp_fl_drops` = 0: a condition of `FL` with D0 bit 13 clear does not drop a slot's writes (1: it drops them). `vp_branch_test` = 1: flow ops test the condition even with D0 bit 13 clear (0: they are then unconditional). `vp_any_lane` = 1: flow ops pass when any lane of the condition swizzle passes (0: only the first lane counts). Coded in `vp_cc` and `vp_pred` (`src/vp_decode.c`); pinned by `tests/program_vp.c` and `tests/program_common.c`. | `vp_cc_rule`: RPCS3's `VertexProgramDecompiler.cpp`; envytools' `isa.rst` gives the `ENVY` rule. `vp_test_scalar`: RPCS3's decompiler and ps3recomp; RPCS3's interpreter does not predicate the scalar unit. `vp_fl_drops`: RPCS3's interpreter and ps3recomp; RPCS3's decompiler drops the writes. `vp_branch_test`: RPCS3's `GetCond`, and ps3recomp's translator, whose notes say every branch in the programs it translated has D0 bit 13 clear and a real condition. `vp_any_lane`: NVIDIA's NV_vertex_program2 spec and RPCS3; ps3recomp tests the first lane. RPCS3 read for facts only. No PS3 test recorded. |
| Vertex program branches (`brr_policy`) | `vp_target_bit9` = 1: on flow ops, D0 bit 23 is bit 9 of the branch target (0: targets have 9 bits). `vp_target_rel` = 0: targets are absolute slots of the 544-slot store (1: they count from `VP_START_FROM_ID`). `vp_end_branch` = 0: a slot with `END` ends the program even when its branch is taken (1: execution goes on at the target). Coded in `vp_target` and `vp_slot` (`src/vp_decode.c`); pinned by `tests/program_vp.c` and `tests/program_common.c`. | `vp_target_bit9`: RPCS3's `RSXVertexProgram.h`, and 544 slots need 10 bits; Mesa and cgcomp use 9. `vp_target_rel`: Mesa's `nv30_vertprog.c` and cgcomp patch in absolute slots, and RPCS3 reads them as absolute. `vp_end_branch`: RPCS3's interpreter; NV_vertex_program2 goes on at the target. RPCS3 read for facts only. No PS3 test recorded. |
| Vertex program writes (`brr_policy`) | `vp_snapshot` = 0: in a slot where both units have an op, the vector op runs first, and the scalar or flow op sees its writes (1: both read their sources before either writes). `vp_sca_mov_rep` = 1: scalar `MOV` copies the first lane of its source swizzle to all four lanes, as `RCP` does (0: it keeps the swizzle). `vp_vec_dual` = 1: a vector op with both a temp and an output destination writes both (0: the output only). `vp_vec_mask0_all` = 0: a vector write mask of 0 writes nothing (1: it writes xyzw). `vp_txl_lod_w` = 0: vertex `TXL` samples LOD 0 (1: the LOD is source 0's w). `vp_txl_out` = 0: `TXL` with no temp destination writes no output either (1: it writes the output). `vp_arl_d024` = 0: `ARL` writes the address register named by D0 bits 15-20 (1: the one named by D0 bit 24). Coded in `vp_slot`, `vp_alu` and `vp_dests` (`src/vp_decode.c`); pinned by `tests/program_vp.c` and `tests/program_common.c`. | `vp_snapshot`: RPCS3 and ps3recomp run the vector op first; envytools reads both before either writes. `vp_sca_mov_rep`: RPCS3's interpreter alone; RPCS3's decompiler and ps3recomp keep the swizzle. On a real RSX the scalar unit spreads `RCP`'s first lane (RPCS3 issue #19778), but no `MOV` result is known, so this default is weakly supported. `vp_vec_dual`: RPCS3's decompiler and interpreter; inferred only, because Mesa never encodes such an op. `vp_vec_mask0_all`: inferred from the scalar case a real RSX settled (RPCS3 issue #19778); RPCS3's `GetMask` writes xyzw. `vp_txl_lod_w`: RPCS3's `GLSLCommon.cpp` uses LOD 0; NV_vertex_program3 uses source 0's w. `vp_txl_out`: the only `TXL` run on a real RSX wrote no output (RPCS3 issue #19778); RPCS3 writes it. `vp_arl_d024`: Mesa's `nvfx_vertprog.c` and RPCS3; ps3recomp uses D0 bit 24. RPCS3 read for facts only. |
| Fragment program precision (`brr_hlsl_policy`) | `fp16_trunc` = 1: fp16 (16-bit float) drops the extra mantissa bits, and a magnitude of 65536 or more becomes infinity (0: fp16 only clamps to `+-65504`). `fp_fx_steps` = 1: the fixed-point formats fx12 and fx9 clamp, then round to steps of 1/1024 and 1/256 (0: they only clamp). `fp_sat_first` = 1: a source is saturated (clamped to 0-1) before its absolute value is taken (0: after). `fp_cc_clamped` = 1: the condition register takes the result after scale, saturate and precision (0: before them). Coded in `put_fragment`, `src_text` and `put_writes` (`src/hlsl.c`); pinned by `tests/hlsl.c`. | `fp16_trunc`: RPCS3's `FragmentProgramDecompiler.cpp` (`clamp16`); ps3recomp clamps to `+-65504`. `fp_fx_steps`: NVIDIA's NV_fragment_program spec, which gives fx12 a sign bit, 1 integer bit and 10 fraction bits, and takes a value out of range to the nearest one in range; RPCS3 and ps3recomp only clamp. No source is recorded for fx9's step. `fp_sat_first`: RPCS3's `FragmentProgramDecompiler.cpp`; ps3recomp takes the absolute value first. `fp_cc_clamped`: RPCS3's decompiler and interpreter test the saturated value; for a write to the condition register alone, the decompiler takes the value before saturate. RPCS3 read for facts only. No PS3 test recorded. |
| Fragment program registers, loops and `NRM` (`brr_hlsl_policy`) | `fp_alias` = 1: H(2k) and H(2k + 1) are the two halves of R(k), so a write to one changes the other (0: they are separate registers). `fp_loop_init` = 1: the loop index aL begins at the `LOOP`'s start value and grows by its increment each pass (0: aL counts the passes from 0). `fp_nrm_z` = 1: `NRM` (normalise) writes its z to w as well (0: w is 1.0). Coded in `put_alias`, `put_flow` and `put_fragment` (`src/hlsl.c`); pinned by `tests/hlsl.c`. | `fp_alias`: RPCS3's `RegisterDependencyPass.cpp`; its interpreter and ps3recomp keep two sets of registers. `fp_loop_init`: Mesa's `nvfx_shader.h` and cgcomp encode a start and a step; RPCS3 counts from 0 by 1. `fp_nrm_z`: RPCS3's decompiler and interpreter; ps3recomp writes 1.0. RPCS3 read for facts only. No PS3 test recorded. |
| Vertex program arithmetic (`brr_hlsl_policy`) | `vp_mul_zero` = 1: in `MUL`, `MAD`, `DST` and the dot products, 0 times anything is 0, even times infinity or NaN (0: the IEEE rule, which gives NaN). `vp_arl_trunc` = 0: `ARL`, which loads an address register, rounds down (1: it drops the fraction, so -1.5 becomes -1, not -2). Coded in `put_vertex` and `put_writes` (`src/hlsl.c`); pinned by `tests/hlsl.c`. | `vp_mul_zero`: NVIDIA's NV_vertex_program spec, and a game's user interface depends on it (ps3recomp's `rsx_vp_decompiler.c`); RPCS3 and NV_vertex_program2 follow IEEE. `vp_arl_trunc`: NV_vertex_program, NV_vertex_program2 and ps3recomp round down; RPCS3 drops the fraction. RPCS3 read for facts only. No PS3 test recorded. |
| Vertex program facts a real RSX settled | The scalar unit writes its temp and its output together. A scalar write mask of 0 writes nothing. `TXL` with a temp destination writes no output. The scalar temp field is 6 bits, and `0x3F` means no temp. Scalar ops read the first lane of their source swizzle. `EXP` and `LOG` write a different value to each lane. These are fixed rules in `src/vp_decode.c`, not `brr_policy` fields. Pinned by `tests/program_vp.c`, which decodes the seven real-RSX instruction words with the default policy and with each vertex field of `brr_policy` flipped, and by `tests/hlsl.c`, which draws with the same seven words and must get the bytes the console drew. | A 4479-case vertex instruction test run on a real RSX (RPCS3 issue #19778). Its cases use seven distinct instruction words. |

## Open questions

- Hardware facts that no recorded test covers yet:
  - whether 24-bit float depth rounds or truncates. A fragment program that exports z = 0.1 tells them apart: the
    stored value is 0x7B9999 if truncated, 0x7B999A if rounded;
  - tiled memory at pitches other than 8192, in local memory, and with compression;
  - what the RSX does with bytes it is writing under a tile that changes at that moment;
  - swizzled render targets when the surface clip is smaller than the `2^lw` x `2^lh` size in `SURFACE_FORMAT`:
    whether the hardware lays out pixels using the `2^lw` x `2^lh` size (this renderer's default) or the clip size
    (what RPCS3 takes as the size); Mesa's nv30 driver sets both to the same power of two, so no source settles it;
  - swizzled render targets with texels wider than 4 bytes;
  - the anti-aliasing sample positions;
  - how a G8B8 colour surface lies in guest memory;
  - what CLEAR_SURFACE writes to the two float colour formats (F_W16Z16Y16X16, F_W32Z32Y32X32), whose pixels are
    wider than COLOR_CLEAR_VALUE's 32 bits;
  - what the RSX does for an `NV0039` copy whose source and destination overlap in memory: whether it reads the whole
    source before writing (this renderer's default, as RPCS3 does) or streams lines so writes overwrite later reads;
  - whether the RSX masks oversized `NV0039` fields (such as line count, line length or pitches) in hardware, or
    whether the 2047-line and `0x3FFFFF`-byte limits are `libgcm`'s own split limits;
  - how `NV3089` (scaled image copies) applies its clip rectangle, where it samples within a source pixel, how it
    filters and how it converts between formats: `ps3recomp`'s walker and RPCS3 do these differently;
  - what a vertex array of type 0 is. Mesa's header (`nv30-40_3d.xml.h`) calls it `B8G8R8A8_UNORM`, RPCS3 reads bytes
    from 0 to 255, and ps3recomp takes it for no array. This renderer does not read such an array and says so once
    (`find_attributes` in `src/brr.c`);
  - what a vertex array with a frequency divider of 1 does when its bit in `FREQUENCY_DIVIDER_OPERATION` is set. This
    renderer gives every vertex of the draw element 0, as ps3recomp does, which found this in a game
    (`rsx_vertex_formats.h`); RPCS3 reads one element for each vertex (`element_of` in `src/brr.c`);
  - which diagonal splits a quad of a quad strip into two triangles. This renderer splits it from its first corner to
    its fourth (`brr_prim_list` in `src/vertex.c`). RPCS3 draws the strip as a triangle strip, which splits it from the
    second to the third. The two differ only where the values at the four corners do not lie in one plane;
  - what `WINDOW_OFFSET` counts on an antialiased surface. This renderer counts pixels in both directions; RPCS3 scales
    x to samples but not y, so with two rows of samples to a pixel its y counts rows of samples (`take_surface` in
    `src/brr.c`);
  - the unit of a depth offset on a Z16 surface. This renderer assumes 2^-16, the format's smallest step
    (`brr_draw_state_get` in `src/state.c`). No source settles it. "Where the draw state goes" in
    [building.md](building.md) has the unit for Z24S8 and the units that the host's drivers count in.
- Program facts no recorded test covers yet, each with the PS3 test that would settle it. There is one for each field
  of `brr_policy` and, in the last nine items, of `brr_hlsl_policy` (see "Hardware facts"). Each test draws with the
  program and reads the result back as a colour. Where two settings give nearly equal values, the program subtracts
  one of them and scales the difference up before it writes the colour:
  - `fp_data_slot`: an instruction with a type-2 source field it does not read, a flow op with one, and `FENCT` and
    `FENCB` with one, each followed by a slot that does something visible if it runs as an instruction;
  - `fp_branch_base`: a program that starts with `NOP` slots, then an `IF` whose offsets lead to different colours
    when counted from slot 0 or from the first instruction;
  - `fp_cc_select`: an instruction with W1 bit 30 or 31 set and a negative source, which shows whether the source's
    absolute value is taken or the other condition register is written or tested;
  - `fp_src_prec`: a source read with W2 bits 22-27 set, using values whose fp16 or fixed-point rounding differs from
    fp32;
  - `fp_mask0_all`: an instruction with write mask 0 into a register that a later instruction outputs;
  - `fp_lod_src1`: `TXL` and `TXB` with different values in source 0's w and source 1's x, on a texture with a
    different colour at each mip level;
  - `fp_any_lane`: an `IF` and a `KIL` whose condition passes in a later lane of the swizzle but not in the first;
  - `fp_loop_signed`: a `LOOP` with an increment of 255, which counts down if the increment is signed;
  - `fp_max_slots`: programs of growing length with `END` in the last slot, to find the longest one the RSX runs;
  - `vp_cc_rule`: vertex instructions with each combination of D0 bits 14 and 29, with and without a temp
    destination, followed by a write predicated on the condition register;
  - `vp_test_scalar`: a scalar op with D0 bit 13 set and a condition that fails;
  - `vp_fl_drops`: a slot with condition `FL` and D0 bit 13 clear;
  - `vp_branch_test`: a branch with D0 bit 13 clear and a condition that fails;
  - `vp_any_lane`: a branch whose condition passes in a later lane of the swizzle but not in the first;
  - `vp_target_bit9`: a branch to a slot at 512 or above, with D0 bit 23 set;
  - `vp_target_rel`: a program loaded at a non-zero `VP_START_FROM_ID`, with a branch whose target lands somewhere
    visible when counted either way;
  - `vp_snapshot`: a slot whose scalar op reads the temp its vector op writes;
  - `vp_end_branch`: a slot with `END` and a taken branch;
  - `vp_sca_mov_rep`: a scalar `MOV` with an identity swizzle from a source whose lanes differ;
  - `vp_vec_dual`: a vector op with both a temp and an output destination, followed by a read of the temp;
  - `vp_vec_mask0_all`: a vector op with write mask 0;
  - `vp_txl_lod_w`: a vertex `TXL` whose source 0 has a non-zero w, on a texture with a different value at each mip
    level;
  - `vp_txl_out`: a `TXL` with no temp destination and an output;
  - `vp_arl_d024`: an `ARL` whose D0 bits 15-20 and D0 bit 24 name different address registers, followed by an
    indexed constant read through each;
  - `fp_alias`: a write to R2 followed by reads of H4 and H5, and a write to H4 followed by a read of R2;
  - `fp16_trunc`: an fp16 result of 1 + 3/4096, which becomes 1 if the extra bits are dropped and 1 + 1/1024 if it is
    rounded to the nearest. Also fp16 results of 65520 and 70000, which show where infinity starts;
  - `fp_fx_steps`: fx12 and fx9 results of 0.3, which become 307/1024 and 77/256 if they are rounded to steps;
  - `fp_sat_first`: a source of -2 with both saturate and absolute value. It reads 0 if saturate comes first, and 1 if
    the absolute value does;
  - `fp_cc_clamped`: a saturated result of -1 that also sets the condition register, once with a destination register
    and once without. Each is followed by a write under the condition `LT`, which happens only if the condition
    register takes the value before saturate;
  - `fp_loop_init`: a `LOOP` with start 1 and increment 2 that adds up an input indexed by aL, with a different value
    in each texture coordinate;
  - `fp_nrm_z`: an `NRM` of (3, 0, 4), whose w is 0.8 if it equals z;
  - `vp_mul_zero`: a vertex `MUL` of 0 and infinity, then an `SGE` (set if greater or equal) of the product against
    0, which gives 1 for a product of 0 and 0 for NaN;
  - `vp_arl_trunc`: an `ARL` of -1.5, followed by an indexed constant read.

  A PSL1GHT test program can cover these. RPCS3 can run it to check the program itself. Only a run on a real PS3,
  once one is available, settles the facts.

## Credit and copied third-party code

Ideas taken from Project Pyrrhus's patches (MIT) are credited in the README, and a code comment names the patch
behind each reused idea. Any code copied from it goes in its own file with its MIT notice.

Tables copied from Mesa's nv30 driver (MIT) go in their own files, with the MIT notice and the Mesa commit they came
from. RPCS3 (GPL-2.0) is read for design and hardware facts only; none of its code is copied.

The shader program decoders take their field positions and opcodes, as facts, from Mesa's nv30 headers (`nvfx_shader.h`,
`nv40_vertprog.h`), envytools' `xf/isa.rst`, cgcomp, and RPCS3's `RSXFragmentProgram.h` and `RSXVertexProgram.h`. The
draw code (`src/state.c` and `src/vertex.c`) takes its register addresses and values, as facts, from Mesa's nv30 driver
and RPCS3. No Mesa, envytools, cgcomp or RPCS3 code is copied. In the tests, `tests/programs_cgcomp.h` holds instruction
words that PSL1GHT's cgcomp (MIT, commit `63bed9b`) assembled from assembly text written for this repository.
`tests/program_vp.c` and `tests/hlsl.c` hold the public real-RSX instruction words of RPCS3 issue #19778.

`rsx_dispatch.c`, `rsx_dispatch.h` and `rsx_tiling.h` are vendored from ps3recomp at `e85647a` (MIT) in
[third_party/ps3recomp/](../third_party/ps3recomp/) with its [LICENSE](../third_party/ps3recomp/LICENSE);
`rsx_tiling.h` also carries envytools' MIT notice for the tiling model its address formula is derived from. CMake
fetches [stb](https://github.com/nothings/stb) (`stb_image.h` and `stb_image_write.h`, public domain or MIT) only when
`BRR_BUILD_TESTS` is `ON`, for PNG reading and writing in `brr_replay` and `brr_scenes`.

On Windows, when `BRR_BUILD_TESTS` is `ON`, CMake also fetches the `v1.10.2611` release of Microsoft's
[DirectX Shader Compiler](https://github.com/microsoft/DirectXShaderCompiler) (DXC) for the tests that draw with
shader programs. The release holds three licence files: `LICENCE-MIT.txt` (MIT), `LICENSE-LLVM.txt` (the LLVM licence)
and `LICENSE-MS.txt` (Microsoft's own terms). They don't say which file of the release each one covers, so a port that
ships `dxcompiler.dll` should ship all three. No file from DXC is in this repository. `src/shader_compiler.c` declares
the three DXC interfaces it calls by hand, with the identifiers and the order of the methods taken from DXC's
`dxcapi.h`.
