# PC port: the GPU device layer

The GS emulation on the GPU (`port/src/gs_hw.c`) never calls a graphics API. It drives a **device**
(`port/src/gpu.h`): one table of functions per API, chosen when the window opens (`video.renderer`). Adding an API
means adding a device; the emulation does not change.

| File | What it is |
|---|---|
| `port/src/gpu.h` | The contract: resources, state, draws, copies, read backs, timers, the window's picture |
| `port/src/gpu_gl.c` | The OpenGL 3.3 device |
| `port/src/gpu_vk.c` | The Vulkan 1.1 device (`video.renderer = vk`) |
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
  passes, from the vertex index alone. A triangle whose rounded-out bounds miss the scissor after the aspect
  adjustment sends no vertices. It still counts toward the flush limit and can separate two alpha-tested batches:
  joining them could draw the passing pixels of the second before the failing pixels of the first.
- **Copies and read backs**: `copy` is a same-size rectangle between colour textures of one format. `read` waits for
  the GPU and returns the texels packed. GS memory read back into the game must be bit-exact.
- **Timers**: pools of queries for spans of GPU time and timestamps, read without waiting (`TTT_GL_TIMER`).
- **Limits** (`limit()`): the largest texture and texel buffer, whether timers exist, the window's y direction, and
  `GPU_UPLOAD_ENDS_PASS`: whether an upload between draws ends the device's run of draws into a target (Vulkan: a copy
  command cannot be inside a render pass; GL: no). On such a device the emulation writes the CLUT rows it makes on
  the CPU into a mapped texel buffer (`U_PALBUF`, `pal.glsl`) instead of uploading them into the CLUT texture: the
  uploads at each flush ended about 18 render passes a picture (35 to 47 % of them on an Intel UHD 620). The rows the
  GPU makes stay in the texture; the row number the shaders get says which (`| 0x8000`: the texture).
- **The window**: `present(src, ...)` clears the window and puts the picture in its rectangle (top-left origin). The
  platform then draws the overlay and swaps.

## The Vulkan device

`video.renderer = vk` (or `TTT_RENDERER=vk`) opens a Vulkan window. If Vulkan is missing, the game falls back to
OpenGL and prints the reason (`ttt: window: Vulkan back end: ...: OpenGL`). The device needs Vulkan 1.1 with
dual-source blending and logic ops. It prefers a discrete GPU; `TTT_GPU=system` takes the first device the Vulkan
loader lists instead (the system's choice, as for OpenGL), `TTT_VK_DEVICE=<n>` picks one by its index, and
`TTT_VK_VALIDATE=1` turns on the Khronos validation layer when it is installed. Vulkan is loaded through SDL 3; the
program never links against the Vulkan loader.

- **Commands** go into one command buffer per frame slot, with three in flight. A picture is two submissions: its GS
  work, submitted when the window's swapchain image is acquired, then the window's commands (the blit, the overlay),
  the only ones that wait for that image. So the GPU runs a picture's targets without waiting for the display, and
  the window thread does not block in the swap. A slot is also submitted at a read back (which waits for it) and when
  its parameter ring or descriptor pool fills. The submissions and presents themselves happen on a thread of their
  own, in order: `vkQueueSubmit` took about 5 ms a call on Intel's Windows driver (6 s of a fight), time in which the
  window thread carried out no GS command, and GL's drivers submit on a thread of their own too. On an Intel UHD 770
  that took the fight from 1465-1476 game frames of 1504 to 1497-1501 (GL: 1503). `TTT_VK_THREAD=0` submits on the
  window thread. Before a read back or slot reuse, the window thread waits for the submission thread to reach
  that slot's serial, then waits for the GPU fence. Waiting on a reset fence before its submission returned
  `VK_TIMEOUT` on AMD under Windows even with an infinite timeout. A failed submit or wait now reports the
  operation and its `VkResult` instead of treating the work as complete. The command buffer's bindings (pipeline,
  descriptor set, vertex buffer, viewport, scissor, depth state) are recorded only when they change.
- **Targets** are render passes. One begins at the first draw or clear and ends when the images are needed outside
  it. Images track their layout; a layout change waits only for the stages and accesses of the old layout and holds
  back only those of the new one, and each render pass depends on the attachment writes of earlier passes.
- **Pipelines** combine a program, the fixed-function state and the render pass class. The device makes one at its
  first use and keeps it. Its key holds only the state the pipeline uses (no blend factors without blending, no
  depth state without a depth test, no logic op on a target that is not RGBA8UI), and with
  `VK_EXT_extended_dynamic_state` the depth test, write and compare op are set per draw instead (`TTT_VK_EDS=0`
  turns that off). Fewer pipelines matter: each is a full shader compile on some drivers, about 0.1 to 0.4 s on an
  Intel UHD on Windows. On first launch, without a usable file, the device prepares the common menu and fight
  states supplied by `Hw_Init` before drawing. These are portable draw descriptions, not compiled driver data.
  The normal key builder folds states that differ only in dynamic depth settings. This moves compilation time
  to startup; other combinations can still compile on first use. The device writes `vulkan-pipelines.bin`
  in the data folder 3 s after the last new pipeline (closing the window
  ends the program at once, without the device's shutdown), and again at a clean exit: the driver's pipeline cache
  and the keys of every pipeline it made. The next run makes them all before the first picture.
  `TTT_VK_CACHE=0` disables both the file and the startup hints for an on-demand comparison.
- **Parameters** go into a uniform ring per slot, bound with a dynamic offset. The samplers and the state records'
  texel buffer form one descriptor set, written again only when a binding changes. A slot that holds the target
  being drawn reads a stand-in instead.
- **Rings** the emulation writes unsynchronised (vertices, state records) are host-visible buffers, two per ring.
  When a ring wraps, it moves to the other buffer once the GPU is done with it. The device caps Vulkan's
  unsigned `maxTexelBufferElements` at `INT32_MAX` for the signed `GpuOps.limit` interface. Otherwise a device
  reporting `UINT32_MAX` gets the smallest state ring, which wraps on every flush, and loses buffered CLUT uploads.
- **The window**: the picture is blitted into the swapchain image, which is queued at the swap. V-sync off picks
  the immediate mode, else mailbox; adaptive v-sync (`video.vsync_adaptive`, the default) picks FIFO relaxed, as
  GL's swap interval -1; plain v-sync FIFO. Without the mode the surface lacks, it is plain FIFO (an Intel UHD on
  Windows has only FIFO and immediate). The settings overlay changes it live: the swapchain is made again before the
  next picture. The `ttt: vk:` line lists the surface's present modes.

- **The settings overlay (F1)** draws through the device (`port/src/overlay_gpu.cpp`). It uses one program
  (`shaders/ui.*`, `HWP_UI`), ImGui's textures as RGBA8 device textures, and a vertex layout of its own
  (`GpuUiVtx`). The window is the target (`target(0, 0)`), and its rectangles count from the top left on every
  device: one overlay renderer for OpenGL and Vulkan alike (none of ImGui's backends is built).

- **Timers** (`TTT_GL_TIMER=1` / `2`) are pairs of timestamps per query. A query whose result was read is reset at
  the start of the next command buffer, outside any render pass; resetting inside the drawing would end the render
  pass at every span and measure that. Ticks become ns through the device's timestamp period, read from its float
  bits. On an RTX 4060 a fight measured 1.96 ms of GPU time per picture on Vulkan against 1.93 ms on GL.
- **Slots**: a program's slot mask (`GpuProgram.slots`, from the samplers its shaders declare) says which slots it
  reads; the others get a stand-in, so a stale binding never costs a layout change. The exit report counts render
  passes, layout changes, submissions and descriptor sets (`ttt: vk: ...`): a fight has about 70 render passes per
  picture, half ended by texture uploads (copies happen outside render passes), half by target changes. An upload
  leaves its image ready for more uploads; the next use changes the layout. It also says how long the window thread
  waited: for a frame slot (the GPU behind), a read back, a swapchain image and in presents.

Not on Vulkan yet: `TTT_GS_TEXCHECK`'s samples query.

`TTT_WINDOW_DUMP=<dir>` writes the window's picture as shown (the game and the overlay) every
`TTT_WINDOW_DUMP_EVERY` swaps (default 60), as `<dir>/window_<swap>.png`. It reads it from the device before the
swap (`readWindow`), so the windows of the APIs can be compared. A swap shows whatever game frame the timing gave
it: compare game pictures with `TTT_DUMP` and use window dumps for what only the window has.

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
- `tests/test_port_gl.py`, `test_port_gpu.py` and `test_gs_snapshot.py`;
- `tests/test_port_vk_submit.py`, with a simulated slow queue: read backs and slot reuse both wait for
  submission before the fence, and failed submits and waits stop the run;
- `tests/test_port_vk.py`, on a machine with a display and a Vulkan device: the scripted fight's pictures and
  state are those of GL, the overlay draws through the Vulkan device, and the validation layer (when installed,
  `TTT_VK_VALIDATE=1`) reports nothing. Without a GPU, `test_port_gpu.py` checks the window's fall back from a
  Vulkan device that fails to OpenGL.

When the GL back end moved onto this layer, the GL code before it gave byte-identical pictures (102 and 73) in two
fights: one at 4:3 1x, one at 16:9 2x without the flicker filter. The window thread took the same time. The Vulkan
device gives the same bytes as GL in both fights, on an NVIDIA RTX 4060.

Pictures compare only between runs in which the game made the same frames. In real time the game may drop a frame
when the window thread falls behind, with GL as with Vulkan. Each run's `ttt: real time: <n> vblanks, <m> frames`
line says how many it made: compare runs with the same `m`.
