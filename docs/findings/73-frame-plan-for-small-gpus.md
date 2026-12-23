# 73. The frame plan: doing only what ends up on the screen

Status: built, on by default (`native_frame_plan` 2). The picture is the
same; the check that proves it is part of the port (section 5).

Players with small graphics cards (GeForce 920M, GTX 750, Intel HD 620) get
45-57 fps, or 60 with drops, at settings close to the original's. So: where
does the GPU's time go, command by command, and how much of that can anyone
see?

## 1. Where the time goes

The debug console's `gpu frame <file> [frames]` puts a GPU timestamp after
every single command of the frame and averages over many frames
(`src/native/gpu_frame_listing.*`). The frame must repeat itself: `cheat
freeze on` first. Each line also says how much of the screen the command
covers and who reads its result.

One frame at the start of Wumpa Island, 1080p, 2x anti-aliasing, before this
work: the world itself was about a third. The rest was how the Xbox 360
works. Its GPU draws into 10 MB of very fast memory, and every picture has to
be copied out of it before anything can read it. That is close to free on
the console. On a PC each copy sends the whole picture through the graphics
memory once more, which is what small cards have least of:

* 11 full-screen copies a frame, most of them in three strips, because the
  picture doesn't fit in the 10 MB in one piece;
* a full-screen shadow pass for a shadow the size of Crash;
* a full-screen quad that only carries the picture from one surface to
  another;
* a reflection of the world, drawn and copied in full, for water that covers
  1% of the screen or none;
* a sky painted over the whole screen, then hidden behind the world.

## 2. The plan

The port has the whole command list before the GPU sees any of it, which the
game never had. `src/native/frame_plan.*` reads it once forwards and once
backwards. Going backwards it keeps, for every surface and copied texture,
the part of the picture that something later still needs. At the end of the
list that is everything the next frame may go on using; anything unknown
counts as "all of it", so the plan may do too much but never too little.

| what | when | instead |
|---|---|---|
| join | the three strips of one copy | one copy |
| share | a copy of a whole picture without anti-aliasing | none: the texture refers to the surface's image, and whoever writes first takes a fresh one |
| skip | nobody looks at the result | nothing |
| region | only a part is read | only that part (reflections: where the water is; depth: where soft sprites are; shadows: where a shadow touched the stencil) |
| behind | the sky, painted first | painted after the solid world, only where nothing was drawn (depth still at its cleared value) |
| whole | a clear or draw that replaces everything | nothing loaded from memory first (the cheapest start of a pass) |

Copies of the depth and of the stencil are separate now: most readers want
only one of the two.

## 3. The world's shader, cut to fit

Most of the world uses the game's "simple" material. Its shader has a branch
for every feature a draw might use, and a `discard` for cut-out leaves, which
stops the GPU from rejecting hidden pixels early. The recorder knows which
features each draw uses, so the pipeline is built for exactly those (Vulkan
specialization constants; `simple.frag` `kKnownFlags`). 1 to 4% of the whole
frame, 14% at one spot. About 40 more pipelines for Wumpa Island, 0.1-0.3 ms
each to make.

## 4. Results

GPU time per frame, 1080p, 2x anti-aliasing, depth of field on, five spots of
Wumpa Island, plan off and on alternated within one run:

| spot | plan off | plan on | saved |
|---|---:|---:|---:|
| start of the area | 2.40 ms | 1.55 ms | 35% |
| waterfall | 3.45 ms | 2.59 ms | 25% |
| dig spot | 2.11 ms | 1.31 ms | 38% |
| by the voodoo doll | 2.06 ms | 1.03 ms | 50% |
| by Coco | 2.26 ms | 1.56 ms | 31% |

"Plan off" is every command as the game asks for it. Joining strips and
dropping dead copies was already in ([finding 57](57-main-thread-performance.md),
`native_frame_plan` 1 now), worth 2-19% of this. These are measurements on one
desktop card; a laptop card with slower memory should gain more, which only
its owners can confirm.

What is left at the start of the area: world 44%, depth of field 17%, the
anti-aliased picture's own copies 10%, reflections 15%.

**Tried and dropped:**

* the solid world nearest mesh first, so near things hide far ones: no gain
  at any spot, 2-4% worse at two. The game's own order already hides little
  behind much, and the new order changes textures more often;
* leaving out glow pixels that add less than half a colour step: 0% (blending
  them is as cheap as testing them);
* 16x anisotropic filtering as the suspect for the ground's cost: capping it
  at 1x (`texture_filtering`) saves only 2-5%.

## 5. The proof

`flag debug_frame_plan_check true` draws every frame twice, once with the plan
and once exactly as the game asks, on its own set of surfaces, and compares
every pixel. Copies the plan leaves out are filled with garbage first, so a
wrong "nobody reads this" shows at once.

* Boot, menus, loading, five spots, walking and jumping: 6,574 frames, no
  difference.
* 28 graphics settings switched live (anti-aliasing 0-8x, resolution, render
  scale, depth of field, motion blur, shadows, cut-outs, filtering): 20,687
  frames. Two frames at 8x anti-aliasing differ by at most 2/255.
* Low-resolution particles at half and quarter (1,787 frames), split screen
  with 2, 3 and 4 views (2,987), the ice level (1,187), the desert (587), a
  level change (1,487), the boot sequence (2,387), N. Gin's lab (1,187): no
  difference.
* Pictures wider than 16:9: up to 2/255. The strips' borders fall between
  pixels there, so the rounding described below reaches the whole picture. With
  anti-aliasing on, joining the strips alone (level 1) gives the same
  differences. With it off, level 1 gives none and level 2 at most 1/255 on
  under 500 of 4.1 million pixels; that rest was not traced further.
* Low-resolution particles group back-to-back sprites into one small layer.
  With fewer commands in between, two small groups can become one, which is
  then large enough for the layer: up to 75/255 on a few hundred pixels at a
  sprite's edge. Both are the same approximation. The check gives both
  pictures the game's grouping.
* A handful of pixels along the seam of two joined strips differ by 1/255: the
  graphics driver rounds the average of two samples differently when a copy
  covers part of the picture. Counted apart.

## 6. "45 fps feels like 20"

The other half of the reports. Up to three frames can be on their way to the
screen. A GPU that is slower than the game keeps that queue full, and then
the game waited for it AFTER working out the next frame, from a controller
read long before. The log of a GeForce 920M shows 5-11 ms of waiting there
per frame.

`native_fresh_input` (on) does the same waiting before the next frame starts,
so the controller is read after it. The GPU always has one frame to work on
meanwhile, so the frame rate stays. Measured at 4K on a GPU slowed down on
purpose (`debug_gpu_slowdown` N draws everything N times), from the start of a
frame to its finished picture:

| | fps | before | after |
|---|---:|---:|---:|
| slowdown 6 | 55-60 | 67-73 ms | 35 ms |
| slowdown 12 | 31 | 131 ms | 63 ms |

A GPU faster than the game never has a queue: nothing changes there. The log
says "the GPU is slower than the game" with both numbers when it is.
