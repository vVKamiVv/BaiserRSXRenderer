# Changelog

## Unreleased

### Added

- **Shader disk cache.** Set `BRR_SHADER_CACHE` or `brr_desc.shader_cache_dir` to reuse compiled shaders and
  deterministic emitter refusals across runs. Draws with cached shaders can run without DXC.
- The repository: licence, README and plan.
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
  - colour clears write `COLOR_CLEAR_VALUE` as one pixel of the surface's own format. Clears of G8B8 and of the two
    float formats are skipped with a one-time warning;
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
  - a display buffer is shown straight from a linear A8R8G8B8 or X8R8G8B8 target that has its offset and pitch and
    covers it. Otherwise the targets over it are written back and the display buffer is read from guest memory;
  - `brr.h`: `brr_guest_fn` now returns `uint8_t*` instead of `const uint8_t*`, because the renderer writes targets
    back through it. `brr_desc` has two optional callbacks, `watch` and `clean_since`, for a page-write watch;
    `src/ps3recomp_glue.c` fills them when ps3recomp's watch is on;
  - `brr_replay` takes each flip at its record in the capture, instead of at the next hook that takes queued flips;
  - tests: the `memory` test (`brr_memory_test`) and the golden scene `flip_then_write`.
- Depth and stencil targets (second part of step 2 of the plan):
  - the RSX's depth and stencil surface (the zeta surface) now has a render target, a depth target. Its location,
    offset, pitch and format come from `DMA_ZETA`, `SURFACE_ZETA_OFFSET`, `SURFACE_PITCH_Z` and the depth field of
    `SURFACE_FORMAT`; bit 12 of `CONTROL0` makes its depth a float. Depth targets follow the colour targets' memory
    rules: they are loaded from guest memory, checked for writes by something else, and updated by walker writes.
    They are written back before walker reads and at labels (in main memory, or local and at most 4096 pixels), and
    written back and dropped when another surface uses their memory;
  - texture formats: `Z16` is held as `D16_UNORM`, and `Z16` with float depth (E4M12) as `D32_FLOAT`. `Z24S8` is
    held as `D24_UNORM_S8_UINT`, or as `D32_FLOAT_S8_UINT` where the GPU lacks `D24_UNORM_S8_UINT`. `Z24S8` with
    float depth (E8M16) is held as `D32_FLOAT_S8_UINT` in a remapped form, so all 2^24 depth values come back exact,
    including infinity and values above 1;
  - `CLEAR_SURFACE`'s depth and stencil bits clear the zeta surface, together or alone, over the same area as a
    colour clear. The clear writes the bits of `ZSTENCIL_CLEAR_VALUE` as they are. A clear of only some colour
    channels is still skipped, but its depth and stencil part now runs;
  - the renderer's first shaders (HLSL in `src/shaders`) move depth and stencil between depth targets and guest
    memory. SDL3's own copies don't work for depth textures: on Vulkan it copies depth and stencil together, which
    Vulkan forbids, and on Direct3D 12 it can copy depth only as whole textures. `tools/build_shaders.py` compiles
    the shaders to DXIL and SPIR-V and writes them into `src/shaders/shaders.h`. The header is committed, so a build
    needs no shader compiler. On a GPU that accepts neither format, such as Metal, depth and stencil clears are
    skipped with a message on `stderr`;
  - a depth target that grows is written back and dropped. The renderer then makes it again from guest memory, at
    the larger width and the larger height of the old and new sizes;
  - when the open command buffer holds more than 256 MB of released textures and transfer buffers (from loads,
    depth write-back, and targets dropped or grown), the renderer submits it, so a long run of them can't use up GPU
    memory;
  - tests, in the `memory` test: each depth format's guest-memory layout after clears, 65536 `Z24S8` depth values,
    every `Z16` depth value and every stencil value through the GPU and back, a depth target that grows, depth
    memory reused as a colour surface, and game and walker writes into depth memory.
- Swizzled render targets (third part of step 2 of the plan):
  - swizzled colour and depth (zeta) render targets (`SURFACE_FORMAT` `0x0208` type 2, bits 8-11): unlike a linear
    surface stored row by row with a pitch, a swizzled surface ignores surface pitches and packs its pixels into one
    block of `width * height * bytes per pixel` bytes in 2D Morton order (each pixel's index interleaves the bits of
    its `(x, y)` coordinates from the lowest bit up, an `x` bit then a `y` bit, while both have bits left, then puts
    the longer axis's remaining bits in order). Its size is `2^lw` x `2^lh` from bits 16-23 (`lw`) and 24-31 (`lh`)
    of `SURFACE_FORMAT`, and clears clip to the intersection of the scissor, surface clip and that size. The depth
    (zeta) surface is swizzled whenever the colour surface is, at the same `2^lw` x `2^lh` size with its own pixel
    size;
  - each swizzled target keeps a host copy of its guest memory with its rows in linear order. Loading the target,
    checking it for external writes (when the page-write watch is off or reports writes) and handling a walker CPU
    write read the swizzled block from guest memory and deswizzle rows into that copy, so row hashing and drawn-span
    tracking work as for linear targets. Write-back deswizzles the rows covering the drawn area into the copy, writes
    each drawn row's drawn pixels into it, and scatters only those drawn pixels back to their Morton-order places in
    guest memory;
  - for a walker CPU write into a swizzled target, each contiguous byte range overlapping the target splits into
    aligned runs of `2^k` pixels (starting at a multiple of `2^k`, at most two runs of each size per contiguous
    range). Because varying only the low `k` index bits covers a full rectangle in Morton order, each run is a
    rectangle on the surface. The renderer reads the swizzled block once per write, at the first rectangle that lands
    in the target, so a capture records it once and a strided write whose row runs all miss the target reads nothing;
  - a swizzled target never grows because its Morton layout depends on its width and height: a clear at the same
    offset with another swizzled size, or switching between linear and swizzled, writes the old target back and drops
    it. A flip of a display buffer over a swizzled target writes the target back and reads guest memory row by row, as
    display buffers have a linear pitch and no swizzle mode;
  - clears of antialiased swizzled surfaces and swizzled surfaces larger than `8192x8192` skip the whole clear
    (colour, depth and stencil) with one shared one-time warning on `stderr`. Swizzled surfaces of formats wider than
    4 bytes (`F_W16Z16Y16X16` and `F_W32Z32Y32X32`, which also have no clears yet) are not drawn and have their own
    one-time warning;
  - tests, in the `memory` test: clears of swizzled `A8R8G8B8`, `R5G6B5` and `B8` surfaces (`16x4`, `4x16` and `8x8`
    in local memory, plus `1x8`, `8x1` and `1x1` in local memory and `128x32` in main memory for `A8R8G8B8`), with two
    clears per row where wide enough so loaded pixels between them go back unchanged and bytes past the surface end
    stay untouched; swizzled `Z16` and `Z24S8` clears (including a `Z24S8` stencil-only clear that sends loaded depth
    back); a walker CPU write over a contiguous pixel run that is not a rectangle on the surface; one memory range
    reused in turn as swizzled `32x4`, swizzled `32x8`, swizzled `32x4`, linear `32x4` (at 128-byte pitch, matching
    the packed row size) and swizzled `32x4` again; a flip over a swizzled target; and a game write to a pixel in a
    swizzled target later bracketed by two clears of that row, found by row hashing and with a page-write watch.
- NV0039 memory-to-memory copies and FIFO subchannel bindings (fourth part of step 2 of the plan):
  - FIFO subchannel bindings: the RSX FIFO has eight numbered subchannels (0-7), and each method encodes a 3-bit
    subchannel number selecting which RSX engine receives it. `hook_method` tracks `SET_OBJECT` (method 0), which
    binds a 32-bit object handle (an RSX engine identifier) to a subchannel, and routes later methods on that
    subchannel to the bound engine. Until a `SET_OBJECT` arrives, the default bindings from `libgcm` (the PS3's
    low-level RSX graphics library) apply: subchannel 0 is the 3D engine (`NV4097`, handle `0x31337000`), 1 is
    `NV0039` (`0x31337303`), 2 is unbound, 3-6 are the 2D engines (`NV3062` `0x313371C3`, `NV309E` `0x31337A73`,
    `NV308A` `0x31337808`, `NV3089` `0x3137AF00`), and 7 is the driver object (`0xCAFEBABE`, handled by the walker).
    Binding an unknown object handle with `SET_OBJECT` prints a one-time warning on `stderr`, and methods on that
    subchannel are ignored. Previously the renderer sent subchannels 0 and 1 to the 3D engine; it now follows
    `SET_OBJECT` if a game binds `NV4097` to subchannel 1, and treats methods on subchannel 1 as `NV0039` otherwise;
  - `NV0039` memory-to-memory copies: because `ps3recomp`'s FIFO walker only logs `NV0039` methods, the renderer runs
    `NV0039` copies on the CPU. Writing `BUFFER_NOTIFY` (`0x0328`) copies `LINE_COUNT` lines of `LINE_LENGTH` bytes
    from `OFFSET_IN` to `OFFSET_OUT`, stepping between lines by signed `PITCH_IN` and `PITCH_OUT` bytes. `FORMAT` bits
    0-7 and 8-15 set the source and destination byte strides (1-4: one byte read every in-stride bytes, one written
    every out-stride bytes). `DMA_IN` and `DMA_OUT` select the memory location with `0xFEED0000` (local) or
    `0xFEED0001` (main), defaulting at start-up to main in and local out. Before copying, the renderer writes back
    render targets overlapping the source or destination (including destination targets, because a copy can overwrite
    part of a pixel or skip bytes); afterwards, targets overlapping the destination upload the copied bytes. When
    source and destination overlap (checked on host pointers), the renderer reads the whole source into a temporary
    buffer before writing. A `LINE_LENGTH` or `LINE_COUNT` of 0 does nothing. Invalid parameters (non-memory DMA
    handle, stride outside 1-4, over 64 MB copied (`LINE_LENGTH * LINE_COUNT`), a source or destination byte span over
    64 MB, or a span outside the 4 GB offset range) skip the copy with a one-time warning; unmapped guest memory skips
    it with a separate one-time warning. `NV3062`, `NV309E`, `NV308A` and `NV3089` remain walker CPU copies;
  - captures and replay: during a `.brrc` capture, an `NV0039` copy records its source and destination spans after
    render-target write-back and before writing guest memory. It records nothing it writes, because `brr_replay`
    performs the copy again during replay. `brr_replay` now keeps guest memory as one array per location (local and
    main) up to the furthest recorded byte (unrecorded bytes below it read as 0), so recorded bytes and the renderer's
    own writes share one buffer. `brr_replay` rejects records for unknown locations or past RSX memory (256 MB local,
    512 MB of IO space for main memory);
  - tests: the `memory` test adds `NV0039` copies between and within local and main memory (negative pitches, byte
    strides 1-4, overlapping source and destination, destination pitch 0, overlapping destination lines, and default
    DMA locations), checked against an independent model over both memories. It also tests refused copies, subchannel
    rebinding and unknown handles, copies out of and into render targets (plain, every other byte, negative
    destination pitch, and overlapping destination lines, checking that a flip shows copied pixels straight from the
    GPU target while the page-write watch reports no writes), and `NV0039` capture records. Two new CTest cases check
    replay: golden scene `m2mf_display` and `capture_far_record` (rejecting a capture record past RSX local memory).
- Tiled main memory (fifth part of step 2 of the plan):
  - binding a **tile** over main memory (`cellGcmSetTile`, up to 15 tiles, indices `0-14`) changes where the RSX stores
    each byte in that range, rearranging it into 256-byte x 64-row blocks (64-row **bands**) interleaved across four
    memory **banks** (`0-3`) while the CPU and SPUs see raw bytes in place. Under `ps3recomp`'s model, tiles over RSX
    local memory change nothing the CPU or SPUs see, so local tiles are ignored. Address translation uses `ps3recomp`'s
    `rsx_tile_address` formula (MIT, derived from envytools' model, MIT), vendored unchanged as
    `third_party/ps3recomp/rsx_tiling.h` from `ps3recomp` `e85647a`;
  - `rsx_raw_hooks` and `patches/ps3recomp/0001-raw-hooks.patch`: appended a `tile` hook (`index`, `location`,
    `offset`, `size`, `pitch`, `bank`; `size` or `pitch` 0 means unbound; `RSX_RAW_HOOKS_ABI` stays `1`, with `size`
    indicating available fields). Guest PPU threads call `tile` from `gcm_tile_publish` under the lock that orders
    display-buffer updates, and `rsx_raw_hooks_set` replays bound tiles;
  - tile queueing and validation: the renderer queues the latest arguments per tile index and applies them on the
    render thread at its next call (`method`, `sync`, `guest_read`, `guest_wrote`, `idle`, `brr_present` or
    `brr_read_frame`). Local tiles and tiles with `size` or `pitch` 0 unbind the slot; any other main-memory tile is
    taken as unbound with a one-time warning unless its offset and size are multiples of 64 KB, its pitch is valid for
    `cellGcmSetTile` (512 bytes to 64 KB: 1, 3, 5, 7 or 13 times a power of two times 256) and it ends at least one
    64-row band below 4 GB. When a tile changes, targets overlapping its old or new range are written back through the
    old tiles and dropped. If a walker CPU write (`guest_wrote`) arrives while a tile change is queued and a flushed
    target could overwrite it, the renderer preserves the walker's bytes through the new tiles across the flush and
    records that range for replay;
  - tiled render targets and `NV0039` copies: a target touching a tile keeps a host copy of its rows in RSX-view order,
    translating to and from guest memory in aligned 32-byte runs. Mapping checks, the page-write watch, guest-memory
    reads and capture records use the target's **window** (its linear span widened over each touched tile to whole
    64-row bands rounded out to 64 KB and clamped to the tile). Targets over a tile whose rows overlap, whose range or
    window exceeds 4 GB, or whose window is unmapped are skipped with a one-time warning; swizzled surfaces over a tile
    are skipped with a separate one-time warning. Flips show a matching tiled target straight from its GPU texture.
    `NV0039` copies touching a tile read all source lines first and update each destination line through the tile, with
    mapping checks and capture records covering each side's window;
  - captures and replay: `BRR_REC_TILE` (`11`, carrying the hook's six words) is recorded where the render thread takes
    the tile (`BRR_CAPTURE_VERSION` stays `1`). `brr_replay` applies each `BRR_REC_TILE` at its record;
  - tests: the `memory` test covers tiled write-back (four pitches across banks `0-3`), loads, walker writes across a
    band boundary, binding and unbinding tiles under targets and during walker writes, in-place format changes, refused
    tiles, tiled `NV0039` copies and tiled captures, verified against `rsx_tile_address`. Two new golden replay scenes
    (`tiled_target`, `tile_after_draw`) test tiled loading and tile changes after a draw.
- Shader programs: decoders, intermediate form and disassembler (first part of step 3 of the plan). The decoders are
  internal (`src/`), and the public header `include/brr/brr.h` is unchanged:
  - the vertex program decoder (`src/vp_decode.c`) reads the RSX's 544-slot transform program store from the slot in
    `VP_START_FROM_ID`, and decodes only the slots the program can reach through jumps, calls and `END`;
  - the fragment program decoder (`src/fp_decode.c`) reads the program from guest memory at `SHADER_PROGRAM`, slot by
    slot, up to the instruction with `END` and its inline-constant slot, if any. It refuses a program with no `END`
    within 8192 slots;
  - both decode into one intermediate form (`src/program.h`). Each instruction has an explicit operation, operands in
    a fixed order, its own precision, saturate and scale, a predicate, and for texture operations a kind (plain,
    projected, bias, LOD, gradient, bump environment) and a unit. Properly nested fragment `IF`/`ELSE`, `LOOP` and
    `REP` blocks become block markers; other fragment programs are flagged `UNSTRUCTURED`. Each program keeps the raw
    words of every decoded slot and lists the inputs, outputs, registers, texture units and constants it uses;
  - `brr_policy`: one field for each hardware rule that the sources disagree on or leave open, with its default and
    evidence in `brr_policy_default` (`src/program.c`). Each decoded program has an ambiguity bit per field, set when
    the field's other setting would decode the program differently. A fragment program also records which other
    instruction-boundary rules would split it into slots differently (see "Hardware facts" in
    [docs/plan.md](docs/plan.md));
  - program identity: a 64-bit FNV-1a hash of a canonical stream of the program, kept for an exact compare. A vertex
    program is counted from its lowest reached slot, so the same program loaded at another slot gets the same id.
    Fragment inline constants are left out, because games patch them;
  - a disassembler (`brr_prog_text`, `src/program_text.c`) with two forms: an assembler-like text, and a
    field-by-field form that keeps every bit. Both are bounded like `snprintf`;
  - programs are untrusted input: the decoders never read past the bytes given, bound every loop and allocation, and
    check every branch and block target. A game that writes its program during a decode cannot make them read or
    write out of bounds;
  - the `BRR_SHADER_DUMP` environment variable (off by default; `1` turns it on) prints each new program's text to
    `stderr` at its first draw, live or in `brr_replay` (see "Shader programs" in [docs/building.md](docs/building.md));
  - tests: the `programs` test (`brr_program_test`, no GPU) and five replay tests of the dump (`ucode_dump`,
    `ucode_far`, `ucode_noend`, `ucode_start`, `ucode_target`).
- Shader programs: HLSL emitter and DXC helper (second part of step 3 of the plan). Both are internal (`src/`), and
  the public header `include/brr/brr.h` is unchanged (see "From a program to a host shader" in
  [docs/building.md](docs/building.md)):
  - the emitter, `brr_hlsl_emit` (`src/hlsl.c`), writes a decoded program as HLSL 2021 text (HLSL is Direct3D's shader
    language). The text holds the resource numbers that SDL3 sets for both graphics APIs, so one text compiles to
    DXIL, the form Direct3D 12 takes, and to SPIR-V, the form Vulkan takes;
  - the text also depends on a key, `brr_hlsl_key`: the draw state that changes the shader, such as the number of
    colour targets, each texture unit's dimension and the fog mode;
  - constants stay in uniform buffers (blocks of values that the CPU sets for each draw), 256 to a buffer. A constant
    that the game patches therefore needs no new shader;
  - any emitted vertex shader goes with any emitted fragment shader, and the same instructions give the same position in
    every shader;
  - every emitted program ends: its jumps and loops stop once one vertex or pixel has run 65536 instructions
    (`BRR_HLSL_MAX_STEPS`);
  - `brr_hlsl_policy`: nine fields for the unsettled hardware rules about values, such as how a 16-bit float is
    rounded. They are separate from `brr_policy`, which holds the unsettled rules that decoding depends on. Each
    default and its evidence are in `brr_hlsl_policy_default` (`src/hlsl.c`; see "Hardware facts" in
    [docs/plan.md](docs/plan.md));
  - the emitter refuses programs flagged `INDIRECT`, `UNKNOWN`, `INVALID` or `UNSTRUCTURED`, programs of more than
    1632 instructions (`BRR_HLSL_MAX_INS`), and fragment programs with more than 768 inline constants;
  - the DXC helper (`src/dxc.c`, `src/dxc_pipe.h` and `brr_shader_compiler` in `src/shader_compiler.c`) runs DXC,
    Microsoft's DirectX Shader Compiler, in a separate process so compiles have a time limit (`BRR_DXC_LIMIT_MS`, 30 s)
    and a DXC crash does not end the game. `brr_dxc_open(limit_ms)` takes the per-compile limit and starts one helper;
    each thread needs its own. On failure (DXC error, timeout, crash or invalid reply), `brr_dxc_compile` returns
    `NULL` with the reason in `SDL_GetError`; after a timeout, crash or invalid reply, the next compile starts a new
    helper. The helper exits when the game ends, and inputs or outputs over 64 MiB are refused (see "From a program to
    a host shader" in [docs/building.md](docs/building.md));
  - known limits: helper memory and graphics-driver compile time are not bounded, a compile cannot be cancelled early,
    the helper is not a sandbox, and heavy conditional SPIR-V shaders can exceed the 30 s limit. Only Windows has been
    tested with the real DXC library; Linux was tested with a stand-in library and macOS has not been tried (see "Known
    limits of shader programs" in [docs/building.md](docs/building.md) and "DXC." in [docs/plan.md](docs/plan.md));
  - CMake always builds `brr_shader_compiler`, even with `BRR_BUILD_TESTS=OFF`. A port shipping the renderer must ship
    both `brr_shader_compiler` (`.exe` on Windows) and `dxcompiler.dll` (`libdxcompiler.so` off Windows) beside its
    executable; both are loaded from that folder and nowhere else. On Windows with tests enabled, CMake downloads DXC
    `v1.10.2611` (pinned by URL and SHA-256) and copies `dxcompiler.dll` beside `brr_shader_compiler`;
  - tests: the `hlsl` test (`brr_hlsl_test`, Windows only, needs a GPU) draws programs through the emitter, DXC and
    SDL3 and compares pixels with values worked out by hand, or measured on a real RSX (RPCS3 issue #19778). It also
    checks each `brr_hlsl_policy` field set both ways, the limits and refusals, compiles random programs to DXIL and
    SPIR-V, and tests the helper (time limit, DXC crash, DXC error text, recovery after each, open-file handle
    inheritance, a crash while other concurrently started processes remain alive, and the helper exiting when the
    running program ends mid-compile).
- Drawing (third part of step 3 of the plan). The renderer draws with the game's own vertex and fragment programs,
  through the decoders, the emitter and the DXC helper of the two entries above. The public header `include/brr/brr.h`
  is unchanged. "Drawing" in [docs/building.md](docs/building.md) has the details, the limits and the messages:
  - a draw happens at the end of its `VERTEX_BEGIN_END`, or earlier when a method changes the vertex base offset, the
    base index, an array's offset or a vertex program constant between two of its batches;
  - vertices come from arrays, indexed arrays, inline arrays or immediate vertices, with base offset, base index,
    frequency dividers and the restart index. The CPU converts them to 32-bit floats, and turns every primitive into a
    list of points, lines or triangles (`src/vertex.c`);
  - the bytes of vertices, indices and fragment programs are read as the RSX sees them, through tiles and with what the
    GPU drew there. While a capture is being recorded, every draw writes them into it;
  - the draw registers become SDL3's state (`src/state.c`): viewport, clip and depth range, depth and stencil tests,
    blending, colour masks, culling and depth offset. Draws go to up to four colour targets and a depth target, which
    follow the same memory rules as for clears. Draws to the two wide float formats work, although clears of them are
    still skipped;
  - `WINDOW_OFFSET` moves where the surfaces of clears and draws start in memory (swizzled surfaces that it moves are
    skipped);
  - shaders and pipelines are made at their first use and kept in memory (`src/pipeline.c`): up to 4096 pipelines and
    128 MiB of programs. The game waits while a new program is compiled. When a shader can't be made, the draws that
    need it are skipped, with one message for each program and key. Without `brr_shader_compiler` and `dxcompiler.dll`,
    only draws that need a new shader are skipped. Clears and flips still work.
  - the renderer waits for the GPU when draws and loads have submitted much more than it has finished, so they can't use
    up GPU memory;
  - known limits: textures read as white. Draws to `B8`, `G8B8` and 24-bit float depth surfaces are skipped, and so is
    every draw on a GPU that accepts neither DXIL nor SPIR-V, such as Metal. Alpha test, point size, user clip planes,
    logic ops and other draw state have no effect yet. "Not implemented yet" in [docs/building.md](docs/building.md) has
    the full list;
  - drawing is slow without ps3recomp's page-write watch (`PS3RECOMP_VM_WRITE_WATCH=1`), because every draw then reads
    and hashes the memory of each of its targets;
  - tests: `draw` (`brr_draw_test`, Windows only, needs a GPU) draws through the hooks and compares pictures with ones
    worked out in the test. `draw_state` (`brr_draw_state_test`, no GPU) checks vertex formats, primitives and draw
    registers. The golden scene `draw` (Windows only) replays a capture with two draws.

### Fixed

- Captures: guest memory that a port commits only when it is touched is now recorded whole. Before, a file write
  straight from such memory could fail on Windows and leave a broken capture without a message. A failed write now
  stops the recording with a message. The `memory` test checks a capture of such memory.
