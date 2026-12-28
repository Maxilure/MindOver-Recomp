# 77. The performance report: what held the frame rate back, and where

**Why.** Reports of low frame rates come mostly from Windows, some from PCs
whose graphics card is close to our test machine's. "It runs badly" has many
causes that look the same from outside. The game now answers for itself.

**What a player sends.** `user/logs/play-<date>_<time>-performance.txt`: one
page, written again every 10 s of play. The launcher's problem report packs it.
The log gets a `Performance:` line every 10 s. On screen: Options -> Developer ->
**Performance Panel**. Console: `performance`.

## 1. What it says

| part | from |
|---|---|
| the limit: graphics card / processor / main thread held up / screen / cap | the frame cut into work, GPU wait, swap and pacer wait |
| processor shares (main thread, the game, the whole PC), memory, page faults | the system, every second (`debug/pc_load.*`) |
| GPU time per kind of work, video memory | `gpu_profiler`, `VK_EXT_memory_budget` |
| the heaviest areas, the slowest second in each and where the player stood | per zone; coordinates for the console's `goto` |
| what cost the most there: kind, picture size, place, nearest object | three frames with every draw timed, the middle value |
| whose code the main thread was in (Windows) | ~40 looks a second at its instruction pointer |
| the longest frames and their likely cause | shaders built, GPU wait, files opened, pacer |

"Held up" = the main thread should have been running but the system's clock
for it says it wasn't: another program, the disk or a driver.

Areas are ranked by the work a frame needs, not by frame rate: under a cap
every area shows the same rate.

## 2. Names without shipping any

Objects and zones keep only a 64-bit key of their name (object +8, zone +8).
Every name becomes a key in one function, `sub_82356F08`
(`key = key * 0x1003F ^ letter`), while the level loads. It is wrapped and the
pair remembered, so the report says `L1_S1_R1`, read from the player's own
disc. `sub_822E6C90` ("this object is here now") gives the objects. The level's
name: game object +18 (a byte) into the list at +0xAC, text at entry +0x20.

Where a glow stands: glows are built in camera space, so the middle of their
corners goes through the draw's own matrix and back through the frame's camera.

First test at Wumpa Island's waterfall: the top entry was the waterfall's glow
sprites, 8.6 screens' worth of pixels, at their right place. Scenery whose
vertices are already in level coordinates has no place of its own.

## 3. Suspects on Windows

* **The frame pacer's sleep: measured and fixed** (`src/precise_sleep.*`). It was
  `std::this_thread::sleep_until`. Late by, on Windows 11 in a virtual machine
  (300 waits of 5.7 ms):

  | way to sleep | average | worst |
  |---|---:|---:|
  | plain, normal system tick | 10.76 ms | 37.16 ms |
  | plain, 1 ms tick asked for | 1.25 ms | 1.66 ms |
  | high-resolution waitable timer (now) | 0.38 ms | 1.64 ms |

  SDL asks for the 1 ms tick, so most players probably had the middle row, a
  little over the pacer's 1 ms of spinning. Whether some had the first one is
  not known. The report's `Short sleeps` line shows what a PC gets.
* **0.2.2-alpha is far behind.** None of the speed work since November is in
  it: the light GPU command stream, multiply-adds without a library call on
  processors without FMA (Intel before 2013), the frame plan. A report about
  0.2.2 says little about today's code.

## 4. Limits

Main thread sampling is on by default on Windows only (`performance_sampler`; Options -> Developer).
The Windows readings were run under Wine, not yet on Windows itself.
Cost: none measurable. Wumpa Island, uncapped, two 5 s windows each: 272 and 270 fps
with the report, 272 and 267 without.

## 5. The first spots it found: Wumpa Island's R3 / R3D, and water

Test places (console `goto 1 ...`, straight from the start of the level; a
second teleport can leave the camera behind): the transition at -525.238
-72.690 239.330 and the slowest area at -502.370 -78.556 240.130.

Processor-bound: 4.05 ms per frame against 2.76 in a calm area (profile of the
main thread). Drawing takes 0.7 ms more (362 draws against 208), props and
characters 0.33 ms more.

**No levels of detail.** No simpler versions of far objects were found. An
object is drawn in full until its own distance limit fades it out. Objects out
of view are animated on every 4th frame (`sub_822B6608`), the one saving of
this kind. Leaving out objects under 8 pixels (`far_object_pixels`, off; 51 of
them here) saved 3%, hardly more than the noise.

**Water draws the scenery twice.** The mirror image (`sub_822B2638`) is about 60
draws here, all large pieces, for a little water at the bottom of the picture.
Where no water mirrors, the game's own answer is 0 and it draws plain water;
`water_reflections = 0` (Options -> Graphics, Off) gives that answer everywhere.
Alternating test, 3 rounds of 3 s, uncapped at 720p:

| spot | reflections on | off | |
|---|---:|---:|---:|
| the slow area | 4.31 ms | 3.69 ms | -14.5% |
| the waterfall | 2.94 ms | 2.66 ms | -9.4% |

The water stays, without the mirrored scenery, a little brighter.

**Half Rate** (`water_reflections = 1`): the mirror image is drawn every second
frame and used twice. The game copies it into a texture that a later copy of
the same frame overwrites, so the renderer keeps the image itself
(`KeepMirror` / `ReuseMirror`: another name for the same image, nothing is
copied). On the frame between, the pass is skipped and answers "drawn". Always
drawn after a camera jump (over 2 units), in split screen and with the
emulated renderer. A second run of the test at the slow area: full 3.84 ms, half
3.70 (-3.7%), off 3.36 (-12.5%). Still photos match the full rate.

**Tried without a gain:** animating objects under 64 pixels 30 times a second
instead of every frame: 4.02 -> 3.99 ms, within the noise. Removed.

## 6. The drawing itself: skinning, and our own waste

The profile of the slow area has no large piece left but one: the characters'
CPU skinning (findings/57), 8% of the main thread, about 40 ns per vertex and
8,000 vertices a frame. Two reasons:

* each vertex fetched, byte-swapped and widened four bone matrices of its own,
  although a piece has a few dozen bones: now converted once per piece;
* the maths ran in double, four vertices at a time, rounded to float after
  every step. With FMA: eight floats at a time, `fmadds` as one float FMA. The
  recompiled code rounds twice (double, then float), the Xbox once; the two can
  differ in the last bit about once in 2^29 operations. None in 4.4 million
  vertices compared.

**Processors without FMA** (Intel before 2013) took one vertex at a time. With
AVX (2011 and later) they now take four, bit for bit the same (product of two
floats exact in double). `skinning_simd.inc` holds the loop once, compiled for
both. Share of the main thread with FMA: 8.0% -> 4.3%.

**Our own code**, found in the same profile:

| what | main thread |
|---|---:|
| the ghost watch (`debug/ghost_watch.cpp`) and the breakables' fix read game memory through a system call per word; now a check of the page table | 1.3% |
| the players' button texts were looked up by name twice a frame; now once | ~1% |

Together, at the slow area (uncapped, 720p, old and new build in turn, 6 s a run):

| | before | after | |
|---|---:|---:|---:|
| with FMA (3 runs each) | 3.83 ms | 3.55 ms | -7.2% |
| skinning without FMA (2 runs each) | 4.01 ms | 3.70 ms | -7.8% |

The second row only takes FMA away from the skinning, on a newer processor; a
real 2012 processor was not measured.

Pitfall for measurements: after the console's `goto` the camera sometimes stays
where it was (about every second try here), and the frame rate is then that of
the old view. A photo per run tells.

## 7. The dip at the border between two areas

**Seen.** Walking from `L1_S3_R3` into `L1_S3_R3D` (Wumpa Island): 270 fps, but
the slowest 1% at about 105. Not one long frame: about 40 in a row of 9 ms.

**How it was found.** An average hides half a second, so the console's profiler
got two filters: `profile long <ms> <seconds> [file]` keeps only the samples of
frames longer than that, `profile heavy <million instructions> <seconds> [file]`
only those that did more work. Both list processor time, instructions and cycles
of each such frame: more instructions = more work; the same number in more
cycles = the core was shared or waiting for memory (single slow frames here are
often that). The frames of the dip had 64 million instructions, the usual ones
21, and half the samples were on another stack: the game's loading task.

**The cause: a slice of time in milliseconds.** The areas next to the new one
are loaded by a cooperative task (a fiber, findings/05) on the main thread, a
slice in every frame. After each piece the loader (`sub_82354C88`) compares the
time since its slice began with a fixed length, set by `sub_8227CDD0`: 5 ms in
play, 20 ms on a loading screen. On the console 5 ms was 15% of a frame. At
270 fps it comes on top of a 3.7 ms frame. No file, shader or texture of ours
was behind it.

**The fix** (`src/world/load_slices.*`, `load_slices_by_frame_rate`, on): the
slice keeps its share of the frame, 5 ms x frame time / 33.3 ms, through a hook
on that one comparison (0x82354D44). Nothing changes at 30 fps and below, on
loading screens, in menus and cutscenes, or when a player stands in an area that
isn't loaded yet.

Walking over the border and back, uncapped at 720p, fix on and off in turn in
the same run, five runs:

| | off (7 crossings) | on (10 crossings) |
|---|---:|---:|
| slowest 1% | 106 fps (100-112) | 154 fps (129-177) |
| frames over 7 ms | 38 (36-41) | 9 (1-26) |
| time until the area is loaded | 0.4-0.5 s | 1.0-1.2 s |

The longer loading is the price. At the original's 30 fps the same border takes
1.5 to 1.9 s, so the areas still come sooner than in the original. (The first
crossing after a test teleport took 2.1 s in the last two runs, probably with
the rest of the teleport's own loading in it.)

With a cap of 60 the frame rate hides it, the work per frame does not: longest
frame of a crossing 14.2 ms before, 8.9 after (one crossing each). A processor
half as fast misses 60 fps with the first and not with the second; that is a
calculation, only one PC was measured, on Linux.

Starting a level takes as long as before (11.0 s from launch, three runs each).

**Our own part:** the memory survey (`debug/memory_survey.cpp`) walked the memory
tables once a second, 16 million instructions, 1 to 2 ms in one frame. Now every
10 s, and when the console asks.

**The other slow stretch, `L1_S2_R2` (231 fps), is a fight.** At its slowest
place, with the enemies 4.08 ms per frame, without them 3.33. The 0.75 ms are
spread over the characters: skinning 0.16, their drawing and shadows, their AI.
No single piece to take out (one run).
