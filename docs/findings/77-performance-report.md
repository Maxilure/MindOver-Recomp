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
