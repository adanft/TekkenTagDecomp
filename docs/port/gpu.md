# PC port: the GPU device layer

The GS emulation on the GPU (`port/src/gs_hw.c`) never calls a graphics API. It drives a **device**
(`port/src/gpu.h`): one table of functions per API, chosen when the window opens (`video.renderer`). Adding an API
means adding a device; the emulation does not change.

| File | What it is |
|---|---|
| `port/src/gpu.h` | The contract: resources, state, draws, copies, read backs, timers, the window's picture |
| `port/src/gpu_gl.c` | The OpenGL 3.3 device |
| `port/src/gs_hw.c` | The GS on a device: batching, targets, texture cache, CLUT, hazards, the display |
| `port/src/shaders/` | The GS programs' GLSL, shared by every API |
| `port/tools/shaders.py` | Writes `build/gen/gs_shaders_inl.h` from them at build time |

## The contract

The emulation drives a device the way it drove GL. Everything is an integer; the only floats are inside the shaders.
Every call runs on the window thread, which owns the API's context.

- **Resources** are small integers (`GpuTex`, `GpuBuf`, 0 = none). Textures have one of five formats (`RGBA8UI` for
  GS memory's mirror and the texture cache, `R16UI` for page tables and CLUT buffers, `RGBA16F` colour targets,
  `DEPTH32F` depth targets, `RGBA8` the display picture and texture pack replacements). Buffers are rings written
  unsynchronised (`bufMap(at, bytes, fresh)`): the GPU still reads earlier parts, never the one being written, and
  `fresh` (the ring wrapped) gives the buffer new storage while the old stays alive for the GPU.
- **Bindings** go to fixed slots (`U_VRAM`, `U_TAB`, ... in the generated header). A binding stays until it is changed.
- **Targets**: `target(colour, depth)` (either may be 0). The device keeps what it needs per pair (GL framebuffers).
- **Programs** come from the generator. Each has a parameter block. The emulation keeps one struct per program
  (`HwDrawP`, `HwResolveP`, ...) and changes its fields in place. Before each draw the device gets the block and
  sends what changed. The GL device sets the changed members as uniforms; a Vulkan device copies the block into a
  ring at binding 0.
- **State** (`GpuState`): blend on or off, its equation and factors (including `SRC1_ALPHA` for dual-source
  blending), the colour mask, the depth test, its function and depth writes, the logic op. The emulation changes a
  shadow copy; the device applies it at each draw. The GL device sends only what differs from what GL holds; a
  Vulkan device looks up a pipeline.
- **Draws**: `draw(topology, first, count)`, from the vertex ring (`GpuVtx`, integer attributes) or, for rectangle
  passes, from the vertex index alone.
- **Copies and read backs**: `copy` is a same-size rectangle between colour textures of one format. `read` waits for
  the GPU and returns the texels packed. GS memory read back into the game must be bit-exact.
- **Timers**: pools of queries for spans of GPU time and timestamps, read without waiting (`TTT_GL_TIMER`).
- **The window**: `present(src, ...)` clears the window and puts the picture in its rectangle (top-left origin). The
  platform then draws the overlay and swaps.

## Coordinates

Offscreen, the APIs agree: normalised `y = -1` maps to a texture's first row, and `gl_FragCoord.y` is the row index.
So the shaders and the emulation are the same for every API. Only presenting differs: GL's window counts rows from
the bottom, and the GL device turns the rectangle over. Depth: GL maps `z` from -1..1 to 0..1 in fixed function;
the Vulkan shaders do the same in the vertex shader (`GPU_VERTEX_FIXUP`, which also writes the point size Vulkan
needs).

## Shaders and their parameters

`port/tools/shaders.py` is the single place that knows each program: its vertex shader, its fragment shader's parts
(`lib.glsl` and `clut.glsl` are shared), its defines (the draw variants `CACHED`, `SNAP`, `SINGLE`) and its
parameters. From that it writes, per program:

- the OpenGL 3.3 sources, with the parameters as plain uniforms (samplers bound to their slot by name);
- the Vulkan 1.1 SPIR-V, with the parameters as one `std140` block at binding 0 and samplers at binding 1 + slot;
- the C struct of the parameters at their `std140` offsets, and the members' table the GL device reads.

Every source is compiled for both APIs with `glslangValidator`, so a shader that breaks one API stops the build.
The shader files use `SLOT(U_X)` on samplers, `LOC(n)` on varyings and `VERTEX_ID`, which the generator defines
per API.

## Checks

A device must give the pictures the GL device gives. The ways to compare are:

- the state hashes, which do not depend on the renderer;
- `TTT_DUMP` pictures at the same VBlanks;
- `port/tools/aspect_audit.py` and `odd/issue11/vs.py`;
- `tests/test_port_gl.py`, `test_port_gpu.py` and `test_gs_snapshot.py`.

When the GL back end moved onto this layer, a fight at 4:3 1x and one at 16:9 2x without the flicker filter gave
byte-identical pictures to the GL code before it (102 and 73 pictures), and the window thread took the same time.
