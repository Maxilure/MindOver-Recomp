# 14. Water and particles drawn natively

2026-09-26. The native renderer still left out two
things seen everywhere in the game: **water** (the waterfalls of the
waterfall area, name TBD; Wumpa Island's river and sea) and **particles** (glows, splashes,
sparks). The log said `not drawn natively yet: material class
xnWaterSpecularShader` and `... xnParticleShader`. Both are drawn now. On
the same frame from both renderers, the water's pixels differ from the
emulated picture by 0.55 / 255 on average and the particles' by 1.2 / 255,
with no colour shift above 0.3 / 255.

Both materials have something in common that nothing before them had:
they read pictures the game makes **in the middle of the frame**, the
scene's depth (both) and the scene's colour so far (water). The render
targets already stood in for those resolves (findings/10 and 12), so the
new work was mostly reading the shaders.

## 1. Particles: `xnParticleShader`

**How they're drawn.** Plain immediate triangles (`BeginPrims`, format
`0x2021`: position, colour, one UV), a few hundred vertices per batch. The
draw setup (vtable `0x82018B54`, slot 14, `0x82448158`):

* its texture (`+92`) on sampler 0; for an 8-bit palettized one the palette
  on sampler 8 and the texture size in PS c112, like the simple material;
* on sampler 1, the **scene's depth**: the context's `0x824310A0` resolves
  the depth/stencil surface into a texture the first time anyone asks in a
  frame (a resolve with flags `0x14`, strip by strip while tiling) and
  hands out the same texture afterwards (a "done this frame" byte at
  context `+1196`). It's sampled with point filtering;
* shaders from its own table at `0x825971F8`: `particleshadervp`,
  `particleshaderfp`, `palparticleshaderfp`;
* constants: PS c2.x the fade (the context's global fade × the material's
  `+88`), PS c4 "Falloff" (four floats from the game's data at
  `0x824F049C`, `.x` = 1.5), PS c20.x = ±1 textured (the pixel shader
  doesn't read it), PS bools b80 / b81 "Additive" / "Subtractive" from the
  blend mode at `+24`.

**The vertex shader** (`particleshadervp`, with a debug file): position ×
the model-view-projection matrix, colour and UV passed through, and the
clip-space position a second time for the pixel shader.

**The pixel shader** (microcode only, disassembled with `--dump_shaders`;
its constant table names every input). Its inputs are UV, clip position,
colour (texture coordinates first, then colours, as always):

1. **Soft particles.** A flat sprite that cuts into the ground shows a hard
   straight line where it meets it. The shader turns the pixel's clip
   position into a screen position (`0.5 + 0.5·x/w`, `0.5 − 0.5·y/w`),
   reads the scene's depth there, and turns it into a distance with
   **c73 "NearFar"**: `scene = NearFar.y / ((1 − NearFar.x) − depth)`
   (depth being the game's reversed one). The sprite fades out over the last
   "Falloff" units before the scene: `soft = saturate((scene − clip z) / Falloff)`.
2. colour = texture × vertex colour; alpha = texture alpha × vertex alpha ×
   **soft² × fade** (the square is really there: `soft` is multiplied in
   twice).
3. Additive and subtractive sprites (b80 / b81, where alpha does nothing)
   scale their colour by the same `soft² × fade`.
4. Fog (b69, c70-c72). Normal sprites blend towards the fog colour.
   Additive ones are multiplied by `mix(fog colour, 1, f) × f`, so they
   fade into the fog instead of adding its colour.

The literal constants (0.5, 1) sit right before the microcode in the
`.out` file, as for the other shaders (findings/11). The palettized
variant is the same after the usual four-texel palette lookup.

## 2. Water: `xnWaterSpecularShader`

**How it's drawn.** Indexed immediate geometry (`BeginIndexedPrims`,
format `0x2031`: position, normal, colour, UV), streamed by the same loop
as the characters (`0x823F3130`). The draw setup (vtable `0x82018E64`,
slot 14, `0x8244A1D0`, about 650 instructions) binds **nine textures**, one
per sampler; the pixel shader's constant table names them:

| Sampler | Name | Where it comes from |
|---|---|---|
| 0 | DiffuseTex | material `+92` |
| 1 | DistortMap | material `+96` |
| 2 | BackGroundMap | the scene drawn so far: the context's `0x82430F28` resolves colour target 0 **right inside this setup** (strip by strip with predication) |
| 3 | DepthMap | the scene's depth (`0x824310A0`, as for the particles) |
| 4 | NormalMap | material `+100` |
| 5, 6 | NormalTex0 / 1 | two consecutive frames of a 15-frame animated normal map (a table at `0x8258E420`, getter `0x82431440`), picked from the game's clock (`0x8235ABC8`, milliseconds × 0.001 × 15 frames per second) |
| 7 | ReflectMap | a D3D texture the context keeps at `+1084`: the planar reflection picture the frame renders first |
| 8 | ReflectMask | material `+104` |

Sampler 0 gets the material's address and filter modes, the others fixed
ones (the depth one point-sampled). Shaders from the table at
`0x82597378`: `waterspecularvp`, `waterspecularfp`. Constants, with the
names from the constant table: PS c2.x Fade, c23.x PixelHeight (1/720;
c22.x = 1/1280 is set too), c25.x Blend (between the two animation
frames), c100.x ReflectBumpiness and c101.x WaterBumpiness (floats at
`+112` / `+116`), c102 ReflectColor (the `0xAARRGGBB` at `+108`, as RGBA),
bool b10 IsDisableReflection (`+132`); plus, set by the context, c128
CameraPos, c129 ViewDirection, c73 NearFar, the fog (b69, c70-c72) and the
Fx shadows (c200-c208). The surface colours `+64..+76` go to c64-c67 like
every material, but this pixel shader doesn't use them.

**The vertex shader** (`waterspecularvp`, with a debug file): position ×
the model-view-projection matrix; colour and UV passed through; the world
position (× the world matrix c12-c15); the clip position once more. It
declares a time constant (VS c128) and never uses it.

**The pixel shader.** Since the Xbox can't look "through" a surface while
drawing it, the water paints a wobbly view of the copies made just before
it. In order:

1. The screen position, and two wobble vectors from the DistortMap: one
   read at the water's UV (its blue and alpha channels, moving with the
   water), one read at the screen position (red and green).
2. **Reflection** (unless b10): the ReflectMap at the screen position
   pushed by the first wobble × ReflectBumpiness/2, times ReflectColor; its
   strength = its alpha × ReflectColor's alpha × the ReflectMask (read at
   the same spot).
3. **Refraction**: the BackGroundMap, pushed vertically by the first
   wobble's y × ReflectBumpiness/4. The depth copy is read three times,
   under the pixel, at the pushed spot and one pixel above it, and turned
   into distances behind the water's surface (with NearFar, as the
   particles do). If either pushed spot is nearer than minus half the
   water's local depth (something standing in front of the water), there's
   no push: that's how the wobble avoids smearing foreground objects into
   the water.
4. The water's own colour: DiffuseTex at the UV pushed by the second wobble
   × WaterBumpiness/2, times the vertex colour, darkened by the Fx shadows.
   This material has its own numbers for those: up to **65 %** darker
   (the lit materials: 30 %), full within 2 units, fading over 18, none
   beyond 20.
5. A **glint**: the normal is the NormalMap (at the pushed UV) plus the
   animated normal map (the two frames mixed by Blend) minus 1,
   normalized. A light direction made from the camera's horizontal view
   direction and a slight downward part, `normalize(−view.x, −view.z,
   −0.5)`, is mirrored about that normal and compared with the direction
   to the camera: glint = saturate(that) × 0.2. The maps' blue channel is
   "up", so the comparison with world directions swaps y and z.
6. colour = diffuse × (1 − shadow) + glint, mixed towards the reflection by
   its strength, then laid **over the scene copy** by the diffuse alpha.
   The water does its own blending this way; its output alpha is just the
   fade.
7. Fog, as the other materials.

Its literal constants (the Fx shadow counts 1-7, 0.5, −1, 0.25, 0.2, 0.65,
400, 1/18) sit before the microcode as usual. Reading the microcode, the
components come shuffled (the colour copy is fetched as `.yx_z`, normals
as `.yzx_`), so each channel was followed through by hand; our texture
cache applies each texture's component swizzle the way the GPU does, so
`.x` in the microcode is red on our side.

## 3. Plumbing

* **Textures from D3D's sampler copy.** Water's samplers 5-7 aren't
  reachable from the material, so the recorder reads all nine from D3D's
  copy of the GPU fetch constants, which is also exactly what the GPU
  samples (a sampler the setup doesn't touch keeps its previous texture,
  on the Xbox and here). That copy holds **physical** addresses, and our
  texture cache reads guest memory by virtual address. Physical memory is
  visible through three windows (`0xA0000000`, `0xC0000000`,
  `0xE0000000` − 4 KB), but only the one the game allocated through has
  its pages mapped for us, so `guest::ReadableAddressOfPhysical` tries each.
  Resolved textures are found by physical address anyway.
* **Nine texture bindings.** A draw's descriptor set had 5 textures and its
  parameter block at binding 5. Water needs 9, so every set now has
  textures 0-8 and the block at **binding 9** (all shaders updated). For
  the particle and water materials the binding number is the game's own
  sampler number. Each has its own 1024-byte block, `ParticleParams` and
  `WaterParams` (`frame.h`, `shaders/*_params.glsl`).
* **A new log line**, once per material, binding and format: `a <material>
  draw's texture N isn't available (format F, address A)`, for a texture
  the renderer couldn't get (unsupported format, unreadable memory). Such
  a draw is skipped, or for water's optional textures drawn with white.
* The periodic log line now counts draws "with a material block" (lit,
  shadow, particle, water) instead of "lit/shadow".

## 4. Checking it

![The waterfall area (name TBD): native left, emulated right](../images/waterfall-area-native-vs-emulated.jpg)

*The waterfall area (name TBD), the game's second area, on the same frame
from both renderers: the waterfalls are the water material, the glow above
the save totem (name TBD) is particles
(captured 2026-09-27, with depth of field, MSAA and
mipmaps native too).*

**Which pixels are which.** For one run the water's pixel shader returned
magenta and the particles' green (then reverted). In the waterfall area:
the two **waterfalls** are the water material (80,000 pixels), the glow
above the save totem and the splash at the top of the waterfall are
particles (13,000 pixels). The small blue sparkles (name TBD) floating
around that area and Wumpa Island are **not** particles: they're another material, and were
already drawn natively. Those two masks then measure the difference in the
same-frame A/B (findings/11, section 6) at that spot:

| Region | Mean difference | Signed (R, G, B) |
|---|---|---|
| Whole frame | 0.65 / 255 | |
| Water (the waterfalls) | 0.55 / 255 | +0.00, +0.04, +0.18 |
| Particles | 1.15 / 255 | −0.18, −0.25, −0.27 |

A few steps further, 0.63 / 255 for the whole frame.

**Wumpa Island.** Its water uses two materials, one with the
reflection on and one with it off (a temporary log line printed their
values: ReflectBumpiness 0.015, WaterBumpiness about 0.01, ReflectColor
white). At the river the emulated picture is blurred by depth of field,
which isn't drawn natively yet; after blurring both pictures by 3 pixels
the river differs by 0.68 / 255. The sea in the background shows the same
wobbly reflection of the trees in both.

**Nothing else moved.** The draw set's layout changed for every material,
so the title and menu were compared again, against a build of the previous
commit: menu 1.41 (before) / 1.42 (after), title 0.06 / 0.15 (it animates).
The 0.47 in older notes was measured on a different menu frame, so it isn't
comparable.

## 5. Not drawn natively yet

* **Depth of field** (`xnDOFShader`, inside `FramebufferFxExt::v30`): now
  the biggest visible difference in the hub (the emulated background is
  soft, ours sharp). It's also what makes comparisons in the distance
  unfair. (Done next: findings/15.)
* `xnFxGridShader`, `xnBumpMegaShader` (later levels), MSAA, mipmaps,
  render target 1 (the lit material's motion-blur velocity), the character
  refraction variant (b11), the unlit simple shader's point lights and Fx
  shadows (its literals differ: c255.w = 0.65, like the water's shadows).

## 6. Overlapping glows on Wumpa Island

At `goto 1 430.020 -5.021 -357.549` on Wumpa Island, the native renderer
spent more time waiting for the GPU. The photo's draw list showed 14
`xnParticleShader` batches. Six had flags `0x8D` and some of their screen
rectangles extended beyond the whole view. A rectangle measures the bounds
of a batch, so it cannot tell how many pixels the GPU actually shaded.

The spotter's erase modes zero vertex colours. The GPU still runs the
shader. For timing, a temporary build instead left the selected draws
without a pipeline in `PrepareScene`, so `RecordPasses` skipped them.
Simulation, vertex generation and the scene depth copy stayed on. This
measures the cost of drawing the effects in this view. It does not measure
all particle work or explain CPU performance in other scenes.

Linux, native only, 1920×1080, uncapped. Each sample was a three-second
console profile after a 400 ms settling interval. Modes alternated in one
session with the player stationary. Frame time is 1000 / median fps.

| Draws | Samples | Median fps | ms/frame |
|---|---:|---:|---:|
| Original fragment module | 4 | 225.55 | 4.43 |
| Skip all particles | 2 | 306.80 | 3.26 |
| Skip particles with `fade_rgb` (additive or subtractive) | 1 | 305.80 | 3.27 |
| Skip particles without `fade_rgb` | 1 | 228.50 | 4.38 |
| Specialize the six glow batches | 4 | 252.45 | 3.96 |

The main cost here was the group that fades RGB. Removing just the
alpha-test branch in a separate trial gave no clear gain. Instead,
`NativeRenderer::PrepareScene` checks the final flags after depth binding.
For exactly `0x8D` (textured, fade RGB, fog, soft depth), the pipeline
cache selects a fragment specialization with those flags fixed. This lets
the driver remove the unused paths, including palette filtering. It keeps
the same shader math, textures, depth reads, blending and draw order.
All other flags, including reduced flashes, use the general path.

Freezing gameplay still allowed animated draws to change between photos.
A temporary replay of the same recorded `native::Frame` through the original
and specialized shaders gave **0 changed RGB pixels out of 2,073,600**.
The project's same-frame A/B capture at 1280×720 gave a full-frame mean
absolute RGB difference of **0.736 / 255** between native and emulated.
That comparison includes differences elsewhere in the two renderers.
Start with `--renderer=emulated --native_only=false --emulated_draw_every=1`,
`--render_resolution=720 --readback_resolve=full` and the capture directory
and trigger from finding 11. Switch with `tool bind_renderer` before
triggering. Starting with `--renderer=native` now leaves the emulated GPU
idle for the session.

The timing switches and frame replay were local tests only. Other effects,
drivers, Windows and frame times during combat remain unmeasured.

## 7. Particle simulation and geometry on Wumpa Island

How much of the cost in s.6 is on the CPU? The shader experiment still
ran the simulation and built the geometry. The game also submits other
immediate draws, so timing every `BeginPrims` would include unrelated work.

`tools/rtti_vtables.py` identified the Pure3D methods. The recompiled
functions show these paths (offsets in bytes).

* `ParticleController` slot 7 (`sub_823CB148`) and `SpriteParticleEmitter`
  slot 18 (`sub_823D1538`) cover the update. The emitter can call its
  stepping routine `sub_823D13D0` twice.
* `SpriteParticleUpdater` slots 4 and 5 (`sub_823CAD40` and `sub_823CAF08`)
  walk the particle pointers at emitter +528. Both advance age (+48) and
  call four handlers. Slot 4 compares age to lifetime (+44), interpolates
  size (+16) using the table object at emitter +516 and passes the interval
  and fraction to callbacks. One motion callback, `sub_823CA028`, reads
  three scalar curves and a vector table at object +20, +32, +48 and +52.
* `SpriteParticleRenderer` slot 4 (`sub_823D1CD8`) requests six vertices
  per sprite in format `0x2021`. The loop at `0x823D1E20` transforms the
  centre into camera space, uses the rotation at +20 and size at +16
  for the corners, and writes two triangles with colour (+12) and UVs
  selected by the frame byte (+25). Each vertex calls `sub_820D77B8` to
  advance the stream columns by their stride and increment the count.

A local timing build wrapped those five methods and measured the interval
from the return of `BeginPrims` to entry to `EndPrims` inside the sprite
renderer. Median per-frame times across 31 blocks of 300 frames at the
s.6 position, Linux, 1080p uncapped, original stream code, after the
number of vertices settled (at least 380,000 per block, median 1,351 per
frame). Times include nested calls and timer overhead.

| CPU work | Microseconds per frame |
|---|---:|
| Particle controller | 66.85 |
| Emitter update, including both updater paths | 65.54 |
| Updater slots 4 and 5 | 26.76 and 14.08 |
| Sprite renderer including draw setup | 67.59 |
| Geometry within that renderer | 37.18 |

Two trials that did not pay off:

* A rotation cache keyed by the exact angle hit about 36% of the time.
  With lookup and call overhead the loop took about 50 microseconds.
* The motion callback ran about 174 times per frame. Adding just the
  guest range checks for its table object and four curves to the original
  raised slot 4 from 28.4 to 48.0 microseconds. A future simulation
  rewrite should validate a batch at a time where the data lifetime
  allows it. The original still updates every sprite.

The change in `src/decomp/vertex_streams.cpp` replaces the single-vertex
advance for all callers. The intermediate comparisons of optional columns
do not survive the final UV comparison. Keep the final condition register,
the full 64-bit sums in the registers, the low 32 bits in the stream and
the null columns exactly as before. The existing `native_vertex_streams`
switch selects the original when off. `debug_native_vertex_check` compared
all 32 stream bytes and the registers in `decomp::RegistersDiffer` on
**4,665,359 calls with zero differences**.

The first timing switch inside the helper added overhead of its own.
Separate builds with no such switch gave 165.7 and 155.1 ns per sprite
(original and trial). In the final version with the existing port flags,
switching native streams on, off, then on in one run gave the following
medians inside the sprite geometry loop. The flag also controls the mesh
batch writer, so only the sprite interval is compared.

| Stream advance | 300-frame blocks | Microseconds/frame | ns/sprite |
|---|---:|---:|---:|
| Recompiled | 6 | 37.51 | 168.0 |
| Native | 12 | 35.85 | 160.9 |

This is a small CPU saving. No whole-frame speedup was established.
The final same-frame A/B capture at 720p with native streams enabled
showed 14 particle draws and a mean absolute RGB difference of 0.703 / 255
between native and emulated. Both renderers consume the same stream, so
the register and memory check above is the test against the original.
Windows and particle-heavy combat remain untested. The timers, rotation
cache and range-check experiment were local only.

## 8. Low-resolution particles (setting `particle_resolution`)

The overlapping glows in s.6 cover much of the screen, so the GPU blends the
same pixels many times. Their cost grows with the number of pixels, which
makes them the first thing a small GPU runs out of time for (waterfall mist,
explosions, enemies vanishing in a group). The GPU profile (finding 57
s.20) puts them at about a third of the frame at the waterfall of Wumpa
Island under a simulated slow GPU.

`particle_resolution` 1 (half) or 2 (quarter) draws them into a smaller
layer and puts that layer on the scene in one pass. Only the resolution
changes: the same sprites, shader and order.

**Which draws.** A run of back-to-back `xnParticleShader` draws on the same
surfaces, each with:

* additive blending (ONE, ONE) or "over" blending (SRC_ALPHA,
  ONE_MINUS_SRC_ALPHA), the two modes the sprites at the waterfall use;
* a depth test that passes in front of the scene (GEQUAL or GREATER, the
  depth being reversed), no depth write, no stencil.

Any other draw ends the run. A frame at the waterfall had about 14 sprite
draws in about 3 runs; 13 of the 14 qualified.

**The layer.** It starts as (0, 0, 0, 1). Its colour gathers C, the light
the sprites add; its alpha holds T, how much of the scene still shows. The
colour blends as the game asks. The alpha of an "over" sprite multiplies T
by one minus its alpha; an additive sprite leaves it. Drawing a mix of the
two kinds one by one onto a scene colour S gives S x T + C, so one pass
(`particle_layer.frag`, colour blend ONE and SRC_ALPHA, the scene's alpha
kept) gives the same result as the sprites drawn at full size. Rounding
differs: C and T are stored in 8 bits per channel once instead of after
every sprite.

**Depth.** The sprites keep their depth test. At the start of each run the
depth surface, as it is at that moment, is shrunk to the layer's size (the
depth copy pass reading sample 0 at the centre of each 2x2 or 4x4 block,
`RenderTargets::LayerDepth`). In the layer, the sprite's fragment shader
discards a pixel behind it (`kLayerDepthTest`, specialization constant 1).
The game's own soft-edge depth copy is still read as before.

A first version used only the soft edge: a soft sprite fades to nothing
behind the scene, so the depth test seemed redundant. It qualified no
sprite at the waterfall, because the depth surface is written after the
game's depth copy (characters are drawn later), so the copy no longer
matches what the depth test would see.

**Results.** Wumpa Island waterfall, 1920x1080, 2x anti-aliasing, every draw
sent six times (`debug_gpu_slowdown=6`, a GPU six times slower), three
settings alternated twice in one session:

| particle_resolution | glow draws (ms) | GPU frame (ms) |
|---|---:|---:|
| 0 full (original) | 4.28 | 11.6 |
| 1 half | 3.1 | 10.55 |
| 2 quarter | 1.8 | 9.1 |

Each run has a fixed cost: the clear, the depth shrink, and a composite
over the whole surface. That keeps half from saving three quarters of the
sprite time.

Frozen-frame photos at normal load: half differs from full by a mean 0.43
/ 255 and quarter by 0.55, against 0.30 between two photos at full
(animation keeps running while frozen). At quarter the edges of the mist
look slightly blocky. Crash's outline in front of the mist stays sharp at
both.

**Small runs stay at full size.** A run's screen part is the union of its
sprites' vertices through their MVP; a vertex behind the camera counts as
the whole view. Runs under 2% of the view stay at full size, since their
own passes would cost more than they save. Bigger runs clear, shrink the
depth and composite only their part (2 pixels' margin; the layer keeps 1
more for the composite's filtering). Before this rule, the 4 to 5 tiny glow
runs a frame on Wumpa Island cost about 0.4 ms at the simulated slow GPU
while gaining nothing.

**TNT.** Three `StateProps:global:sp_crateTNT` crates (`cheat spawn
StateProps:global:sp_crateTNT 1 1 at <x y z>`) set off by a punch next to
Crash's house, GPU time per 0.4 s window at six times the load:

| particle_resolution | calm | blast peak | extra over calm |
|---|---:|---:|---:|
| 0 full | 6.3 ms | 11-11.9 ms | +5.0 ms |
| 1 half | 6.3 ms | 8.6 ms | +2.3 ms |
| 2 quarter | 6.3 ms | 7.4 ms | +1.2 ms |

Most of the blast's cost is its smoke ("over" sprites), then its fire
glows. The flying planks are meshes. Photos of the blast at the three
settings show the same smoke and dust; its soft edges stay soft at quarter.

**Mutants attacking.** Three Ratcicles with their AI on, fighting Crash for
6 s: 7.8 to 9.5 ms per frame at any setting (each fight plays out
differently). Particles are 10 to 15% of that; the world's meshes (the ice
attacks are meshes), characters and depth of field make up most of the
rest.

Not tested yet: Windows, AMD.

## Reproduce

On a **copy** of the save data, loading a save in the waterfall area. The
Load Game list sometimes loads straight away and sometimes waits, so look
at the newest capture before each press:

```bash
S=<tmp>; cp -a user/saves $S/userdata
crash_mom --game_data_root=$PWD/game --user_data_root=$S/userdata --renderer=native \
  --readback_resolve=full --debug_capture_dir=$S/cap --debug_capture_interval_ms=5000 \
  --debug_native_ab_trigger=$S/ab.now --debug_input_fifo=$S/input.fifo \
  --debug_input_script="8000:start,9500:start,11000:start,12500:start,14000:start,17000:start" &
# ~24 s: main menu. Then, a few seconds apart:
echo down > $S/input.fifo; echo a > $S/input.fifo      # Load Game
# ~40 s: the save list; `echo down` to the save (yellow = selected), then:
echo a > $S/input.fifo
touch $S/ab.now                                        # ~20 s later: ab_<ms>_{native,emulated}.ppm
```

The two pixel shaders: add `--dump_shaders=$S/shaders` and match the dumps
to `game/shaders/particleshaderfp.out` / `waterspecularfp.out` (each dump's
32-bit words, byte-swapped, appear in the file). Game content: keep it
local.

## 9. Water without reflections showed somebody else's picture

The water's material always samples one texture, the context's copy of the picture
(`sub_8242FED8`), which other effects and the other views of a split screen write too. With Water
Reflections off nobody draws a mirror image into it, so whatever was left came out on the water: a
picture that stands still on the screen while the camera moves, or player 2 in player 1's water. Such
water is now drawn without a reflection (`far_objects::MirrorPicture`).
