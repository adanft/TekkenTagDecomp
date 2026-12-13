# PC port: video options

T37. Options of the OpenGL back end (`port/src/gs_hw.c`): internal resolution, widescreen, the game's flicker filter,
smooth scaling and low input lag. The software renderer stays the 1x 4:3 reference and ignores them. All of them are
presentation only: nothing the game reads changes (the state hash is the same with every combination).

Code: `port/src/gs_hw.c` (everything, and the frame-pacing report of T38: [Frame pacing](#frame-pacing)), `port/src/plat_settings.c` (the keys), `port/src/overlay.cpp` (the Video page),
`port/src/plat_window.c` (the window's width for the aspect). Tests: `tests/test_port_gl.py` (class `Video`),
`TTT_SELFTEST=gl` and `TTT_SELFTEST=settings`.

| Key | Values | Default | Variable | What |
|---|---|---|---|---|
| `video.resolution` | 1-8 | 1 | `TTT_RESOLUTION` | Each GS pixel of a target drawn as N x N pixels. |
| `video.aspect` | `4:3` / `16:9` / `21:9` | `4:3` | `TTT_ASPECT` | A wider camera for that shape (the game's state changes: netplay sides use the same); the HUD and menus keep their shape. |
| `video.deflicker` | 0 / 1 | 1 | `TTT_DEFLICKER` | 0: the game's frame is shown at its full 448 lines, without the game's vertical blur. |
| `video.smooth` | 0 / 1 | 1 | `TTT_SMOOTH` | The picture scaled into the window bilinear (1) or nearest (0, sharp pixels). |
| `video.stretch` | 0 / 1 | 0 | `TTT_STRETCH` | 1: the picture stretched over the whole window, its shape not kept; 0: letterboxed, black bars where the window's shape differs (issue 8). The software renderer honours it too. |
| `video.low_latency` | 0 / 1 | 0 | `TTT_LOW_LATENCY` | A frame is presented as soon as the game has finished it, and the driver queues no frame. |

All of them apply at once (at the next picture). A new resolution or aspect writes every target back into GS memory
and makes it again at the new size, so the picture just after the change is drawn from 1x content once.

## GPU selection at startup

Just run `ttt`: the OpenGL window requests a dedicated GPU by default, without forcing X11 over Wayland. The line
`ttt: gl: <version>, <renderer>` identifies the GPU actually used, not just the requested preference.

- **Linux:** PCI NVIDIA devices using the proprietary driver request PRIME render offload (EGL/Wayland and GLX/X11).
  AMD devices using `amdgpu` are checked with the kernel's device-info query: an APU is not considered discrete.
  A discrete Radeon is selected by PCI address through Mesa's `DRI_PRIME`, never by assuming GPU 1 is discrete.
  Unrecognized drivers, unavailable render nodes or no detected dedicated GPU leave the system choice unchanged.
  Intel discrete GPUs and the older `radeon` / `nouveau` drivers are not automatically classified by this policy.
- **Windows:** the executable exports the NVIDIA Optimus and AMD PowerXpress high-performance preferences. Windows
  Graphics settings and driver application profiles can override them. This is a driver request, not a guarantee on
  every hybrid system; it does not change system settings or require either vendor's GPU to be present.

On Linux, `TTT_GPU=system ./ttt` disables the automatic request; with Vulkan (any system) it makes the device take the
first GPU the Vulkan loader lists instead of preferring a discrete one ([gpu.md](gpu.md)). Explicit launch-time GPU
choices (`DRI_PRIME`, NVIDIA offload, EGL vendor overrides, etc.) are preserved. A global
`__GLX_VENDOR_LIBRARY_NAME=nvidia` alone does not select the NVIDIA GPU on native Wayland, so automatic offload is still
allowed in that case. Dummy/offscreen test drivers, software-renderer runs and headless runs do not request a dedicated
GPU.

If automatic offload prevents SDL or OpenGL from opening, the window removes only the environment variables it added,
releases any partial context and CPU allocations, reinitializes SDL and retries with the system GPU before the
existing software-renderer fallback. Destroying the failed context also releases its GL objects. An unsupported or
broken driver can still prevent hardware rendering. Windows GPU requests are handled by the OS/driver at process
startup rather than this environment-based retry.

Tests: `python3 -m unittest discover -s tests -p 'test_port_gpu.py'` checks NVIDIA and AMD detection, APU rejection,
manual overrides and environment restoration on synthetic devices without a GPU. Isolated C harnesses also exercise
context-creation/current failures, every CPU allocation failure, a late GL setup error, and successful retry/release.
Actual Windows and AMD rendering still requires testing on those systems. With a working desktop and game data,
`TTT_GPU_TESTS=1` also enables a live SDL test that rejects the offloaded context and verifies the retry opens the
OpenGL backend with the system choice and reports its actual renderer. This is not proof of hardware acceleration:
OpenGL may use Mesa llvmpipe/softpipe. Check the `ttt: gl: <version>, <renderer>` line for the driver actually used;
a skipped live test provides no hardware evidence.

## What the game does

Found with a trace of the primitives of one fight VBlank (scripted fight, VBlank 1250):

- **The frame and the display buffer.** The game draws its frame at 640 x 448 (24 bits, block 0, with depth), with the
  HUD drawn last into the same buffer. At the start of the next frame it copies that frame into a second buffer of
  640 x 224 (block 0x1180) with UV sprites in strips of 64 x 8 pixels, two passes per strip: one bilinear sprite that
  takes two lines into one, then the same half a line lower at half alpha. The display (`SMODE2` frame mode, both read
  circuits on 0x1180, `PMODE` blend 0x7F) shows those 224 lines doubled. That is the game's flicker filter: the
  picture has half its vertical resolution and a vertical blur.
- **The copy's sprites** run from x 0 to x 63.5 (12.4: 0 .. 1016) with U 0.5 .. 64: the GS covers pixels 0..63, but a
  finer scale has a gap of half a pixel between strips.
- **Render to texture.** Shadows: a 256 x 256 16-bit target (block 0x3940) is cleared, the fighter's silhouette drawn
  into it, and it is projected on the floor (perspective, bilinear). The frame buffer's top byte holds 4 / 8-bit fonts
  (PSMT8H / 4HL / 4HH textures), and a CLUT load reads the frame once per VBlank (T30 batch 4).
- **Projection.** `Cam_SetDistance` (`src/stage.c`) builds the two view-screen matrices (`sceVu0ViewScreenMatrix`,
  centre 2048, 2048) and scales x and y by 1.25; they are in EE RAM and are hashed. The VU1 programs clip against the
  GS's coordinate range (a guard band of +-2048 around the centre, `docs/systems/vu1/README.md`), not the 640 x 448
  screen: triangles beyond the screen's sides reach the GS (seen down to x = -172 in the trace). The EE culls stage
  floor cells against the 640 x 448 screen (`func_003408B0`) and objects with `sceVu0ClipAll`.
- **Effects.** No full-screen blur or glow pass in the fight besides the flicker filter's copy; the stage lighting is
  blending (Cd * As), not a texture read of the frame. The flicker filter is the only effect worth a switch.

## Internal resolution

A target's texture is (width + 2 margins) x rows GS pixels, N GL pixels each (it was 1024 rows high at 1x before;
now as many rows as the target has: a target that grows is written back and made again).

- **Rasterising.** The GS's pixel (x, y) is the first of its N x N pixels: GL pixel i samples the GS position i / N
  (the vertex shader adds 0.5 / N, not 0.5). So the first sample of each GS pixel is where the GS samples it, the
  others lie inside the pixel, and a UV sprite never samples the texel before its first one: no seams at the edges of
  sprites and glyphs. The scissor is tested on the GS pixel (`gl_FragCoord / N`).
- **Sprite edges.** At N > 1 a sprite's edges move up to whole pixels (`align_axis`), UV moving at the same rate: it
  covers the GS pixels it covers at 1x, no part of a pixel more or less. The game's copy strips (x .. x + 63.5) then
  meet without the half-pixel gap.
- **GS memory semantics.** GS memory (the 4 MB mirror) stays 1x and authoritative. A resolve (a target written back,
  T30) reads each GS pixel's first sample, the value the GS would have drawn; the loads of new targets read the mirror
  (each GS pixel N x N times). Everything read back to the CPU, every CLUT load, every reinterpretation (an 8-bit or
  4-bit texture over a frame buffer, the fonts in the top byte, a 16-bit texture over a 32-bit buffer) reads GS memory
  as at 1x. A state save (F07, [determinism.md](determinism.md)) writes every target back, reads GS memory back and
  drops the targets and their snapshots: the frames after a save start again from GS memory at 1x, as after a load.
- **Snapshots: the game sampling its own frames.** A texture that is a colour target in a format that reads the same
  values (32 or 24 bits over a 32-bit target, 16 over 16; same block and width) is sampled from that target's
  snapshot at full resolution instead of from GS memory: the flicker filter's copy, the shadow target. The snapshot is
  the target copied (rows drawn since the last copy) when a texture reads it, before the draws that read it run, so
  it holds what GS memory would hold at that point. Sampling follows the GS's rules at the finer step: the texel
  `(u * N) >> 4` (nearest) or the four around it (bilinear, 4-bit fractions), wrap modes on the GS texel, and the GS's
  storage (16 bits: 5 bits per channel and the alpha bit) and TEXA.
- **A primitive sampling the target it draws into** (issue 12: Yoshimitsu's sword trail, about 146 STQ triangles a
  frame that sample the frame, each reading rows the one before drew) samples that target's snapshot at 1x 4:3 too,
  when its texels lie inside the target (bounded by its vertices' UV, or S / Q and T / Q of an STQ triangle; beyond the
  target GS memory goes on into other pages): the snapshot copies only the rectangle drawn since the last copy, where
  GS memory needed a resolve of the page rows before each triangle (about 290 per trail VBlank). At 1x the snapshot
  holds the values GS memory would and is sampled the same way: the pictures are the same. Strip connectors with
  two identical screen positions cover no pixels at any scale, so they leave the pending copy for the next real
  triangle. With OpenGL 4.3 (or `ARB_copy_image`) the copy is `glCopyImageSubData`, which binds no
  framebuffer: the blit it replaces switched the drawing framebuffer to the snapshot and back for each triangle, which
  cost the trail fight about 11 % of full speed at 1x on an Intel UHD 620 under Windows (issue 24, `TTT_GL_COPYIMAGE=0`
  goes back to the blit). A texture barrier with the triangles sampling the target itself is not exact here (a trail
  triangle's texels lie among its own pixels, which the GPU draws in no fixed order) and was no faster. Counted in the
  `ttt: gl: snapshots:` report line (`at 1x N primitives sampled the target they draw into`).
- **Uploads into pages the GPU drew** (issue 11: Nina's and Xiaoyu's stages upload textures and CLUTs every frame
  into pages of a target drawn the same frame) read nothing back. Before, such an upload read those pages back first
  (`glReadPixels`, a wait for the GPU each); then only for pages the upload does not write whole. Now the upload
  writes the CPU copy and the back end keeps, per GS memory word of such a page, the bits it wrote (`Gs_UploadBits`:
  exec_upload's own pixels, so 4-bit rows ending inside a block, a CLUT at a block offset and the fields inside a
  32-bit pixel are exact to the nibble). The next push sends the mirror only those bits (two passes with logic
  operations: AND with their complement, OR with the CPU copy's bits), so the mirror holds the GPU's bytes and the
  upload's. The page stays GPU-newer: a later read back of it pushes first and brings the whole page back; a resolve
  over it clears the bits it overwrote; a CLUT load whose bits all came from such uploads (`Gs_ClutKnown`) still runs
  on the CPU copy, as it did after the read back. In the fight on stages 3, 9 and 18 this takes uploads' read backs
  from 1945 - 5462 per 1500 VBlanks to 0, pictures the same byte for byte. Counted in the `ttt: gl: resolves by`
  report line (`uploads without read back N (M bit pushes)`).
  Such a page stays GPU-newer until a read back, so a page drawn once keeps every later upload and CLUT load on this
  path: in the Heihachi-stage trail fight, 44258 uploads where the read backs were 187. Its costs there were on the
  CPU, not the GPU: `Gs_ClutKnown` ran for every CLUT load (the game sends TEX0 with CLD 1 before every batch), 7% of
  the frame on an Intel iGPU, and each resolve of the 24-bit frame cleared the same pages' bits again. The answer is
  now kept per CLUT load while its pages are unchanged (`clut_known`, stamped with `sPageGen`), and `sBitsAny` holds
  the bytes a page's bits may be in, so a resolve clears only bytes that still have some. VBlanks 900-1500 on the
  Intel iGPU, three interleaved runs each: trail fight 6.3 - 7.0 s (T1+T2 7.0 - 7.1, before both 7.0, T3 alone
  6.7 - 7.7); Xiaoyu 5.2 - 6.1 s (T3 alone 5.9 - 6.7, T1+T2 7.5 - 7.8); Nina A 5.7 - 6.6 s (6.0 - 7.0, 7.1 - 7.3).
  On an RTX 4060, against T3 alone: trail 6.3 - 6.7 s (6.7 - 7.3), Xiaoyu 5.4 - 6.0 (6.2 - 6.7), Nina A 5.3 - 6.2
  (6.4 - 6.9). The pictures are the same byte for byte.
- **The display** of a scaled target reads the target (or a snapshot, below) at full resolution; other buffers read GS
  memory.
- **Not scaled.** Lines and points stay one GL pixel wide. At 1x 4:3 with the flicker filter none of this is used
  (but for primitives sampling the target they draw into, above, with the same values): the pictures are the T30 ones
  byte for byte.

## Widescreen

`16:9` and `21:9` widen the game's camera instead of drawing beyond its picture (issue 20; the way of PCSX2's widescreen
patch for this game, done in the source). The game's two view-screen matrices get their horizontal scale multiplied
by 640 x 9 / (448 x 16) or by 640 x 9 / (448 x 21) (`src/stage.c` `Cam_SetDistance`, `Port_CamScaleQ16` in
`plat_window.c`, `Hw_AspectSqueezeQ16`): the same 640 x 448 picture shows more at the sides, and the window shows it
stretched to the aspect (a square-pixel picture would be 796 or 1046 wide). The game's own culling, its full-screen
effects and its clears follow the picture, so its sides are drawn as the middle (no missing floor at the corners, no
effect stopping at the 4:3 edge).

- **The 2D.** What the processor draws (PATH2 / PATH3: the HUD, menus, text, effects placed on screen) comes back to
  its shape, squeezed toward the middle by the same scale (`gs_hw.c` `prim`; `Cmd.path` tells the GIF path). VU1's 3D
  (PATH1) is not touched, nor what the processor draws as 3D, with STQ coordinates (PRIM's FST bit clear), textured or
  not: its own 3D, the arcade select's fighters and the loading collage's faces, the sprites it places in the world,
  and the flat triangles of the sword's glow laid at the projected blade (issue 26: squeezed, the glow stood off the
  blade toward the middle). The 2D is drawn with UV coordinates (FST set), textured or not. Two kinds of screens:
  - a 3D scene (VU1 drew in this or the last window picture: the fights, the stage intros) fills the whole width: what
    is of the picture itself is not squeezed, a copy of a target (the game's copies of its frame in strips, the
    flicker filter, the frame effects; the mode reads targets through their snapshots to tell them apart), an
    untextured strip over the picture's height (clears and fades, drawn in 64-pixel strips) and any primitive
    reaching a side (full-screen shapes, a stage's sky);
  - a 2D screen (no VU1: the title, the menus, the selects, the loading, theater and option screens) shows as at
    4:3: what reaches a side (pictures over the whole width, the menus' bars) goes to the middle too, and the display
    blacks out the picture's sides (also cutting what the processor's 3D draws beyond them, as the 4:3 edge did).
- **The game's screen sizes and distances.** Where the game itself works in screen pixels, the port (`#ifdef PORT`)
  keeps 4:3's measure: a world sprite's size (a lamp's glow, smoke, a hit's flash, the lens flare: square in screen
  pixels, `src/dma_gif.c` `func_003459D0`) narrows by the camera's scale; the temple stage's lightning is near the
  middle (it lights the fighters and thunders, `src/effects_draw.c`) and the lens flare fades and lays out its
  elements (`src/effects.c` `func_003A1C78`) by the distance from the middle as at 4:3. Whether a world sprite is off
  the screen is the game's state (one off long enough is freed; the temple's smoke calls `rand()` every frame while
  alive, the CPU opponent's stream): it is decided where the 4:3 camera puts it, and what the wider picture shows is
  drawn. The `rand()` calls of every tour are the same at 4:3, 16:9 and 21:9.
- **Checked over the whole game.** `port/tools/aspect_audit.py` plays scripted tours (the intro, then one from each
  main menu entry, wandering on through the selects, fights with tags and a pause, results, the theater, gallery and
  options) at 4:3, 16:9 and 21:9 and compares every picture's middle, stretched back, with the 4:3 one (blocks of
  8 x 8 pixels differing by more than 40 of 255; `--video` writes each tour at the shape a full screen shows).
- **State.** The camera is in the game's state (its matrices): the scripted fight's hash differs between 4:3, 16:9 and
  21:9 (and does not change with the internal resolution or the flicker filter, `tests/test_port_gl.py`), while the
  game's course (modes, `rand()`) stays the same. The software renderer and runs
  without the GL back end keep 4:3. Netplay compares the aspect at the handshake (the two sides must use the same) and
  keeps it for the session (the overlay's choice is disabled meanwhile, [netplay.md](netplay.md)).
- **Pictures.** `TTT_DUMP` writes the 640 x 448 picture as drawn (anamorphic at 16:9 / 21:9).
- **Not perfect.** The wider view shows what the game never showed at 4:3: characters and effects just outside the
  4:3 view (Unknown's spirit's translucent quad has an edge there at 21:9).

## The flicker filter (`video.deflicker 0`)

When the display buffer was last drawn by a copy that takes two lines into one from a target's snapshot (the game's
filter above), and the display reads it with lines doubled, the picture shows that snapshot instead, one line per
line: the frame as drawn, 448 lines, without the blur. It is the same frame at the same VBlank (the snapshot the copy
read). Other screens show as before.

## Field placement (the picture shaking up and down)

Both renderers, all options. Reported as the whole picture trembling up and down in normal play and standing still
with the F1 overlay open (the game paused, one picture shown again).

- **Cause.** The display registers never change (`TTT_DISP_TRACE=1` over the scripted fight: `SMODE2` 3, interlaced
  frame mode; `DISPFB1` / `DISPFB2` 0x948C, the 640 x 224 buffer at 0x1180; `DISPLAY` 0x1BF9FF0183227C, DY 50 and 448
  raster lines; only `CSR.FIELD` toggles). The game's flicker filter changes with the field instead: its copy (above)
  samples the frame at V = 2 Y and 2 Y - 1 (the half-alpha pass, from the strip's second line) in one field, at
  V = 2 Y + 1 and 2 Y in the other (traced: VBlank 191 `uv 8,0` then `8,16` at `xy 0,16`; VBlank 192 `uv 8,16` then
  `8,0`, both at `xy 0,0`). The second field's picture is made of the frame's odd lines: its content sits one frame
  line higher in the buffer, and a TV shows that field half a field line (one frame line) lower, so on a TV both
  fields land in place. The port showed both fields' 224 lines doubled at the same place: the picture moved about one
  raster line (of 448) up and down at every VBlank, 30 times a second; in a fight the motion hides it, paused there is
  one picture.
- **Fix.** `Gs_FieldSprite` (`gs_core.c`) watches the UV sprites that take two lines into one (TME, FST, V span twice
  the Y span within one texel, a texture other than the target) and keeps the largest V - 2 Y of the copy (0 in the
  first field, one texel in the second); the front end puts it into each VBlank's `DispRegs` (`fieldFbp`, `fieldOdd`),
  in order with the drawing. A circuit that shows that buffer in interlaced frame mode is then shown one raster line
  lower in the odd field (its DISPLAY.DY + 1: the line above is the background, the buffer's last line falls off the
  bottom), as a TV does. The GL back end does the same in its display pass; its early presents (low latency) use its
  own copy of the tracking, in order with the commands it carries out, since the front end runs ahead. Without the
  filter (`video.deflicker 0`) the frame itself is shown, the same in both fields: nothing to place. The game's state
  is untouched (presentation only).
- **Measured** (`tests/test_port_gs.py`, `FieldPlacement`: the vertical shift between consecutive VBlank pictures,
  rows of 448, row means matched at 1/8 row; main menu VBlanks 290-330 and fight VBlanks 1100-1160):

  | | before | after |
  |---|---|---|
  | software, menu | +-0.75 .. 1.25, alternating | +-0.125 .. 0.25 |
  | GL, menu | +-0.75 .. 1.25 | +-0.125 .. 0.25 |
  | GL, fight | +-0.625 .. 1.25 | +-0.125 .. 0.375 |
  | GL, `video.deflicker 0` | (not measured: the same path) | 0 |

  What remains is the filter's own difference between the fields (the two blends do not weigh the lines the same),
  as on a TV.

## Smooth scaling

The picture is scaled into the window with `GL_LINEAR` (default) or `GL_NEAREST` (sharp pixels at whole window
scales).

## Low input lag

- **A double present fixed (all modes).** Since T36 each VBlank's picture was presented twice (the picture's blit
  presented, then `show` presented again): with vsync two refresh waits per game frame, so the window thread could show
  only 30 pictures a second, fell behind and skipped. The scripted fight's headless run reported 1974 presents for 1460
  pictures; now one each.
- **Early present.** With `video.low_latency 1` a frame goes to the screen when the game has finished it: when the
  game's copy into the display buffer is complete (its last cell: two passes over the buffer's last pixel), or at its
  first sprite without the flicker filter (the frame is the snapshot then). The display registers are the last
  VBlank's. The next VBlank's picture is then not presented again (it is that picture). Without the copy (other
  screens) pictures are presented at the VBlanks as before.
- **No queued frames.** After each swap `glFinish` waits for the GPU (the driver cannot queue frames ahead).
- **Measured** (the report's `ttt: gl: video ...` line: from the queueing of the VBlank after which the shown frame was
  complete, to the present returning; scripted fight from window picture 600 on, real time `TTT_HEADLESS=0`, hidden
  window with SDL's offscreen driver, so the swap does not wait for a display):

  | | frames presented at the VBlank | frames presented early |
  |---|---|---|
  | standard | mean 17.6 ms, max 23.6 ms | - |
  | low latency, flicker filter on | 18.6 ms (VBlanks the game did not finish a frame for) | mean 11.4 ms, max 19.0 ms |
  | low latency, flicker filter off | 18.4 ms | mean 9.0 ms, max 18.2 ms |

  The game's own part, from the pad latched at a VBlank to the first VBlank picture that differs (a punch at VBlank
  1300 against the same fight without it, GL dumps every VBlank): 4 VBlanks, the same with every option. Low latency
  presents that frame about half a VBlank sooner in this setup (the game issues its copy some milliseconds after the
  VBlank). With vsync on a real display the early present should catch the refresh before the next VBlank's; that, and
  the frames `glFinish` keeps the driver from queueing, could not be measured here (no display).

## Frame pacing

How evenly the window's pictures follow each other in real time with OpenGL and Vulkan.

- **Catching up.** When a newer picture is queued, the window thread can omit the final blit, not the GS drawing.
  Waiting 25 ms between blits in this case used to hide every other picture at 17-20 ms per picture. At normal
  speed, if the current picture has spent less than two VBlanks in the GS command queue, the window thread
  presents it once three quarters of a VBlank (about 12.5 ms) have elapsed since the last swap. That leaves time
  for the display pass and swap. If swaps themselves take about 0.52 ms or more (1/32 of a VBlank, smoothed
  with a weight of 1/16 for each new sample), extra swaps can grow the queue, so the 25 ms threshold still
  applies. Older pictures, the headless clock (including netplay), other speeds, low latency and frame skip
  also keep the 25 ms threshold. Neither threshold makes the window thread sleep or delays a picture when
  there is no newer one. An incomplete picture from optional frame skip is never presented.

- **The report.** With a window, the `TTT_FRAMES` report's `ttt: gl: pacing` lines (`gs_hw.c`, window thread only;
  nothing on the game's thread but the frame count stored at each VBlank in `gGsFrameAtVb`, `gs_core.c`): from the
  picture of VBlank `TTT_PACE_FROM` (default 600) on, the intervals between presents (swap returned; with low latency
  after `glFinish`) and between the VBlank pictures' queueing on the game's side, each as mean, p50, p95, p99, max and
  the count over 1.5 VBlanks (25 ms; histogram of 20 us bins); then the VBlank pictures, those for which the game had
  finished no new frame since the last (the same game frame shown twice), the pictures not shown because a newer one
  was queued (the back end catches up), and the time in the swap.
- **Measured.** Scripted fight round 1 (`tests/test_port_input.py` replay, VBlanks 1101-1451, 350 intervals),
  `TTT_HEADLESS=0`, hidden window, 1x, flicker filter on; ms:

  | | presents: mean / p50 / p95 / p99 / max | > 1.5 VBl | same frame twice | not shown |
  |---|---|---|---|---|
  | before, vsync off (offscreen) | 16.73 / 16.73 / 16.85 / 17.43 / 21.03 | 0 | 0 | 0 |
  | before, low latency | 16.73 / 16.73 / 18.47 / 19.97 / 21.71 | 0 | 0 | 0 |
  | after, vsync off (offscreen) | 16.68 / 16.69 / 16.81 / 16.99 / 17.67 | 0 | 0-1 | 0 |
  | after, low latency | 16.68 / 16.67 / 18.17 / 19.01 / 20.00 | 0 | 0 | 0 |
  | after, vsync on, X11 hidden window | 17.35 / 17.01 / 17.79 / 35.93 / 97.72 | 5 | 4 | 12 |

  The game's side (VBlank pictures queued) after the fix: p50 16.69, p95 16.75, p99 16.8-17.1 ms.
- **The clock was 0.3 % slow (fixed).** Every interval's median was 16.73 ms, not 16.683: `Port_HwPoll` turned host
  time into bus cycles with `BUSCLK / 1000000` = 147 (147.456 MHz truncated), so the real-time clock ran at 59.76
  VBlanks a second. On a 60 Hz display with vsync that is one repeated picture every 4 s instead of every 17 s, and
  the sound fell behind. Now exact (`ns_to_cycles` / `cycles_to_ns` in `plat_hw.c`, out of line, real time only;
  headless hashes unchanged).
- **Outliers of about 100 ms: the CPU quota.** Runs under `scripts/cool.sh` (a systemd slice whose `cpu.max` the
  thermal governor lowers) show 0-15 intervals of 90-115 ms, on both the game's side and the presents, exactly in the
  runs whose slice reported throttled periods (`nr_throttled` in its `cpu.stat`); runs with no throttled period have
  none (max 17.7 ms). The quota pauses every thread to the end of its 100 ms period; the clock then drops the lost
  VBlanks (at most one per poll), so the game skips a few frames. Not a port issue.
- **Low latency** spreads the presents (p95 18.2 ms): a frame is presented when the game finishes copying it, which
  varies with the frame's work, instead of at the VBlank. The trade of that option.
- **Vsync.** SDL's offscreen driver ignores the swap interval (swap 0.01 ms). An X11 window (XWayland) that is hidden
  is throttled by the server to about 58.5 Hz (swap about 12 ms), so the game (59.94) outruns it: the back end shows
  only the newest queued picture (12 not shown in 350) and the presents stay even. The pacing on a real display could
  not be measured here (no window may be shown); at a refresh that is a multiple of 59.94 Hz within 0.1 % (60, 120 Hz)
  each game frame covers the same number of refreshes, with one slip every 17 s (59.94 against 60).
- **Test.** `tests/test_port_window.py` (`Pacing`, about 25 s, skipped without SDL3 or GL 3.3): the presents' median
  within 0.03 ms of 16.683 (catches the old clock), p95 under 25 ms and at most a tenth of the intervals over 1.5
  VBlanks (room for the quota's stalls).

### In-between frames (not done)

Showing the 59.94 Hz game on a 75, 144 or other display without judder (each game frame shown for one refresh, then
two) means pictures between two game frames. Evaluated, not implemented: no way is both cheap and outside the game's
state.

- **Re-render at an interpolated time.** The game builds its GS packets in EE RAM (VU0 skinning, VU1 transforms);
  drawing an in-between frame means running that code on interpolated positions: it writes hashed memory. Excluded.
- **Interpolate the GS's geometry.** The back end only sees screen-space primitives (about 5400 draw calls a fight
  VBlank) with no object identity; VU1 clipping and the EE's culling change the primitive counts from frame to frame,
  so primitives of two frames cannot be matched reliably (a mismatch draws torn geometry). It would also hold one
  game frame back (+16.7 ms latency) and double the window thread's drawing, which is already about half busy at 60.
- **Interpolate the picture** (motion estimation between two presented pictures, block matching in a fragment shader
  at 640 x 448, warping both halfway): isolated (window thread, the state is untouched) and about 1-2 ms of GPU per
  in-between picture, but +1 game frame of latency (the opposite of `video.low_latency`), visible artifacts where
  limbs cross, on the HUD's text and at the flicker filter's half-height lines, and a present clock of its own at the
  display's refresh. About 500 lines (picture history, the shader, a refresh-timed present loop, options). Left for
  later if wanted.
- **Cheaper alternatives.** A variable-refresh display (FreeSync / G-Sync) shows each frame when it is presented: the
  even 16.68 ms presents above become even refreshes with no port work. Matching the game's clock to a 60 / 120 Hz
  display's measured refresh (at most 0.1 % faster, as emulators' "sync to refresh" does; the state is the same,
  only real time changes) would remove the slip every 17 s; it couples the poll path's clock to the window thread and
  needs a real display to tune, so it is not done.

## Speed

Scripted fight, VBlanks 1101-1451 (`TTT_TIME_FROM=1101`, hidden window, `TTT_VSYNC=0`, headless clock; RTX 4060;
varies by 10-20 % with the thermal governor):

| | VBlanks/s |
|---|---|
| T36 (before) | 65 |
| 1x 4:3 | 84 (the double present gone) |
| 2x | 68 |
| 4x | 60 |
| 16:9 1x | 70 |
| flicker filter off 1x | 66 |
| 8x | 29 |
| 8x 21:9, filter off | 22 |

## Texture packs

Dumping the game's textures and drawing replacements (PCSX2's folders and names) is in [textures.md](textures.md)
(T39, OpenGL only).

## Open

- Fixed in T38 b0 ([README, Speed](README.md#speed)): the exit-time crash at 8x (the program exited while the window
  thread was still releasing the GL driver) and the real-time frame drops (about 400 game frames in 1451 VBlanks: the
  polls inside a frame slept). The latency figures above were measured in that slow real-time setup; with the fix,
  over the whole 1451-VBlank replay (1x, flicker filter on): standard mean 17.3 ms; low latency 1403 early presents,
  early mean 1.7 ms, max 20.2 ms. Not re-measured from picture 600 on as in the table.
- Lines and points are not widened at higher resolutions; textures that are part of a target but at another block
  (a sub-rectangle) read GS memory at 1x.
