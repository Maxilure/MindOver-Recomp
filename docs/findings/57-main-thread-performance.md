# 57. The game's main thread: where its time goes, and the first cuts

## 1. The report

A log from a PC with a 2-core / 4-thread low-power CPU, playing at a 60 fps
cap with streaming software running, showed what the frame-rate lines call
**CPU-bound**:

| stretch | fps | main thread per frame |
|---|---|---|
| calm areas | 59-60 | game 2.7-11 ms |
| a busy fight (~420 draws per frame), over a minute | 37-46 | game 18-22 ms, our frame end 4.3 ms |

"Waiting for the GPU" stayed at ~0 ms and the sound had no gaps: the game's
main thread simply needed more than 16.7 ms per frame. The same scene on a
desktop CPU needs 3-5 ms, so the PC is roughly 4x slower per frame, before
the streaming encoder takes its share of the same four threads.

Two things in that log were ours to fix, not the PC's:

- **162,000 of its 163,671 lines** were one SDK warning, "Too few processor
  cores - scheduling will be wonky": ~300 lines a second (section 5).
- **Our renderer's texture checks** took 2.6-2.8 ms per frame in the fight.

## 2. A profiler for gameplay

The slow-load sampler (findings/29 s.7) already sampled the main thread's
host call stack with a signal; it only ran in the title's loading states.
The debug console now has

```
profile <seconds> [file]      wait profile [ms]
```

which samples the main thread every 1 ms in any state and writes a report:

- **SELF**: the innermost game function of each sample (where the time is
  spent), and **INCLUSIVE**: every game function on the stack once (the
  systems that contain the time).
- **HOST**: the innermost host frame, the innermost frame outside system
  libraries (libc, libm, the GPU driver), our and the SDK's functions
  inclusively, and a **CALLED FROM** table (each big entry's callers).
- The game frames' average timings over the run.

Measure with `--fps_cap=0 --present_vsync=false`: with a cap (or V-sync,
which caps at the monitor's refresh) the frame pacer's sleep shows up as
time, and a saving only moves time into the pacer (seen: two runs at 180 Hz
with very different profiles and the same frame rate).

## 3. The first profile (Wumpa Island, uncapped, 174.6 fps)

Per frame ~5.7 ms. The top entries:

| share | what |
|---|---|
| 23.2% | `sub_823ED688` alone: the characters' CPU SKINNING loop |
| 17.9% | `sub_82433510` (SwapBuffers): mostly our renderer's frame end, called from inside it |
| ~16% | our recorder inside the game's draw calls |
| 3.0% | XXH3 hashing (texture and mesh-buffer change checks) |
| 2.4% | creating Vulkan images (`CreateDedicatedAllocationImage`) |
| 1.1-1.6% | the SDK's `perf::IncrementCounter` |

### 3.1 Why the skinning loop is slow when recompiled

`sub_823ED688` moves every vertex of an animated mesh piece by its bones.
The recompiled version keeps every PowerPC register in memory, and each of
its ~34 fused multiply-adds per vertex (`fmadds`) is `std::fma` on doubles.
The game is compiled for plain x86-64 (`-msse4.1`, no FMA) with
`-mcmodel=large`, so `std::fma` can't become an instruction: it is an
INDIRECT CALL into libm's `fma` for every multiply-add. That is true of
every `fmadds` in the whole game; this loop just has the most of them.

## 4. The skinning loop in C++ (src/decomp/skinning.cpp)

The function, read from the disassembly (the file's header has the record
layout): r3 = the piece's skin record (vertex count +12, flags +8, streams
in/out: positions +24/+32, normals +28/+36 (flag 0x10), binormals +40/+44
(0x800), tangents +48/+52 (0x1000), 4 bone slots per vertex at +80, 3
weights per vertex at +84 or none), r4 / r5 = the bone matrices and the
palette (slot -> matrix number), r6 = the bounding box out. Positions blend
up to 4 bones (w3 = 1 - w0 - w1 - w2), skipped after bone 0 when w0 == 1.0;
directions use bone 0's 3x3 only; the box starts at +-100,000 (constants
0x8200F850 / 0x8200F860).

**Exact, not approximate.** The rewrite follows the original instruction by
instruction: products and sums as float operations (the recompiled code
computes them in double and rounds to float, which for two floats is the
same result), every `fmadds` as `float(fma(double, double, double))` like the
recompiled code, the same fusing order, inputs re-read after each store (in
case an input and an output ever share memory), the FPU's flush mode set as
the original leaves it. The CPU's FMA instruction is used when the CPU has
one (a clone compiled with `target("fma")`, chosen by CPUID + XGETBV); it
gives the same correctly rounded result as the library call. Older CPUs take
the same code with `std::fma`.

**Checked byte for byte** with `--debug_native_skin_check`: every call runs
the original first, keeps its outputs, runs ours and compares every byte
(on a mismatch the original's bytes are kept and the first few are logged).

| run | calls | vertices | differences |
|---|---|---|---|
| Wumpa Island, FMA | 13,959 | 14,015,682 | 0 |
| Wumpa Island, no FMA | 15,576 | 17,681,725 | 0 |
| a titan save, FMA | 18,061 | 22,106,125 | 0 |
| a titan save, no FMA | 18,067 | 22,112,173 | 0 |

Speed (same spot, uncapped, V-sync off): **184 -> 218 fps**, 0.86 ms less per
frame; the function's share 22.9% -> 10.2% (about 2.5x faster).
`--native_skinning=false` brings the original back for comparisons.

## 5. The SDK's core-count warning (patch 0020)

`XThread::SetActiveCpu` pins a host thread to the guest's core only on PCs
with 6+ logical processors, and otherwise logged the warning, at EVERY
`KeSetAffinityThread`. The game's D3D code moves its threads between cores
constantly: ~300 formatted log writes a second on the threads the game
waits for, on exactly the PCs with the least CPU to spare. Now said once,
with the core count. Behaviour unchanged (affinities ignored below 6).

## 6. Our renderer's main-thread costs

- **Recycled texture images.** Every texture upload created a new image
  with its own memory allocation (a slow driver call) and retired the old
  one. Even a still scene uploads ~0.9 textures a frame (palette copies,
  animated textures). Retired images the GPU is done with now wait in a
  pool (at most 48) and an upload of the same format, size, mip count and
  channel order reuses one: image creation 2.7% -> 0.7% of the main thread;
  ~75-90% of uploads go into a recycled image (log: "uploaded (N into
  recycled images, M new)"). Same-frame A/B against the emulated picture
  afterwards: 0.56 and 0.45/255 (the usual).
- **Mesh buffers behind the write watch.** Every mesh buffer a frame used was
  hashed in full every frame. They now use the texture cache's write watch
  (findings/20): pages protected after a hash, the hash skipped while nothing
  wrote there, a cool-down for buffers caught changing, every watched buffer
  re-hashed once every 32 frames as a safety net. Wumpa Island: ~356 buffers
  skipped, ~12 hashed per frame, 0 missed; hashing 3.7% -> 1.8%.
- **No zero-fill of the frame's vertex copy.** The recorder grows its
  per-frame vertex and index copies with `resize()`, which zero-filled ~700
  KB per frame right before overwriting it (~1%). `Frame::vertex_data` /
  `indices` are now `RawVector`s (an allocator whose default construction
  leaves plain words uninitialised).

## 7. The SDK's perf counters in the game's code

The SDK defines `REXGLUE_ENABLE_PERF_COUNTERS` for every build that isn't
"Release", and the game is built RelWithDebInfo (also by the installer).
Then every INDIRECT call in the recompiled code (each virtual function call:
`REX_CALL_INDIRECT_FUNC`) does an atomic add through a call into the SDK
library, for a counter nothing reads: ~1.5% of the main thread. CMakeLists
now undefines it for the game's two targets (`crash_mom` and the generated
code's `crash_mom_recomp`). The only SDK header whose class LAYOUT depends on
the switch is `ui/overlay/debug_overlay.h`, which the port never includes.

**But the SDK's `share/rexglue/rex_app.cpp` does** (fixed 2026-11-12): the SDK
ships ReXApp's source and `rexglue_setup_target` compiles it into the game's
exe, where it creates the `DebugOverlayDialog`. Undefined there, the object
was allocated in the small layout, while the SDK library's `OnDraw` (built
with the counters) wrote the frame-time history past its end: **Tools →
Debug overlay** crashed at once (a write in `debug_overlay.cpp:48`, from a
player's crash report on Windows). That one file gets the switch back
(`set_source_files_properties(... COMPILE_OPTIONS -D...)`, same "not Release"
rule; source options come after the target's `-U`). Checked in
`compile_commands.json` (`-D -U -D`) and by toggling the overlay in a run.

## 8. Results so far

Wumpa Island, uncapped, V-sync off, same spot:

| step | fps | per frame |
|---|---|---|
| before | 184 | 5.42 ms |
| skinning in C++ | 218 | 4.56 ms |
| + recycled images | 223 | 4.45 ms |
| + mesh-buffer watch, no zero-fill | 235 | 4.25 ms |
| + no perf counters in the game code | 236 | 4.21 ms |

**184 -> 236 fps (+28%), 1.2 ms less per frame** on this desktop CPU. The
per-frame work scales with the CPU, so on a PC about 4x slower that is
roughly 4-5 ms less per frame in the same kind of scene.

## 9. Next candidates (from the same profiles)

- Every `fmadds` in the game is a library call (section 3.1). Building the
  generated code with FMA would need a second build for CPUs without it (or
  a CPU floor); per function, a native rewrite like section 4 does it.
- The skinning loop is still the biggest single function (~10%): it could
  use SIMD (four vertices at once) and stay exact.
- `sub_8245C1A0` (~3%, called from everywhere) is the game's memory copy:
  the SDK has native CRT hooks for it (`[entrypoint.rexcrt]`).
- Recording our Vulkan commands (~6% including the driver) could move to
  another thread: the frame is already captured before it's drawn.

## 10. Recording our Vulkan commands on a thread of its own

After the native back-end rewrites (findings/60), the largest piece of the
main thread uncapped on Wumpa Island was our own renderer's frame end,
`NativeRenderer::OnFrameEnd`: ~20%, almost all of it recording the frame's
Vulkan commands (~7% inside the GPU driver).

That recording has two halves. The first resolves what each draw needs:
textures and mesh buffers from the caches (they hash and upload GUEST
memory, which the game changes during its next frame), uploads, pipelines.
The second records the render passes and draws, the present pass and the
submit, and reads only what the first half left: our copy of the frame's
command list, the prepared draws, the render targets. So the first half
stays on the game thread (`PrepareFrame`), and the second runs on a thread
of its own ("Native Record") inside the presenter's refresh, while the
game goes on with its next frame. The next frame end waits for it first.

- One Vulkan command buffer is recorded by both threads, one after the
  other (the hand-over is a mutex + condition variable).
- The frame is double-buffered: `pass_frame_` is the one the record thread
  draws, while the recorder refills the other one's storage.
- The per-draw descriptor sets (`vkAllocateDescriptorSets` +
  `vkUpdateDescriptorSets`) moved to the second half too: with only the
  passes moved, the record thread had 0.2 ms a frame and most of the
  driver's time was still on the game thread.
- When the presenter skips its callback (no active output, a failed
  refresh), the first half's commands are still submitted, so the caches'
  uploads are real.
- Native gaps the second half meets are collected and reported on the game
  thread; an F10 photo or an A/B capture runs that frame on the game thread
  (`ab_capture::NeedsSameFrame`), as before.
- Switch: `native_record_thread` (on by default; live).

Checked: frozen-game screen captures with the switch on, off and on again
differ only where the game itself moves (water, idle animation, a HUD card
leaving); F9 back and forth, the dual window opened and closed, photos and
quitting, all with the thread on, no errors.

Measured (uncapped, Native Only, the switch flipped live, two pairs):
`OnFrameEnd` 20.57 / 20.16% of the main thread -> 13.51 / 13.01%; 221 /
216 fps -> 247 / 236 fps. What stays on the game thread is mostly the
texture and buffer caches (they must: guest memory).

## 11. Skinning four vertices at once

The skinning loop (section 4) was still ~13% of the main thread. The SIMD
version (`SkinSimd`, switch `native_skinning_simd`, live) does the same
operations in the same order on four vertices, each in a 64-bit lane of a
256-bit register holding a float value as a double:

- fmadds = `_mm256_fmadd_pd` (per lane exactly std::fma), then the round to
  float (`cvtpd_ps` + `cvtps_pd`), as the recompiled code does;
- fmuls / fadds / fsubs in double, then the round (for two float values the
  same as the float operation: double has more than 2 x 24 + 2 bits);
- bone matrices loaded a row at a time, byte-swapped by `pshufb`,
  transposed into lanes; each group's 48 bytes of positions (and weights)
  loaded at once and split into x y z by blends and shuffles;
- blended vertices (w0 != 1, NaN included) take bones 1-3 per lane, the
  other lanes' results thrown away;
- the bounding box still grows vertex by vertex (with +0 / -0 the order
  decides which one stays), and a call whose outputs overlap any input runs
  the scalar loop (the original re-reads inputs after each store).

Checked with `--debug_native_skin_check`: ~45 million vertices on Wumpa
Island and the titan save (enemies spawned), 0 differences. Positive
control: a change in the blended-vertex branch only differed on the first
call (removed after).

Measured (two runs of two pairs, switch flipped live): one vertex at a time
12.64 / 13.19 / 13.47 / 13.94% -> four at once 9.69 / 10.64 / 11.61 /
10.95%: about a fifth faster. Run-to-run noise is large here (270-307 fps
for the same setting). What limits it is the round to float after every
single operation, which staying bit-identical requires.

## 12. CPUs without the FMA instruction (issue #42)

**What was seen.** A log from an Intel Core i5-2400 (Sandy Bridge, 4
threads: no FMA instruction, AVX without AVX2) with a GeForce GTX 750 on
Wumpa Island, one player, 60 fps cap: 20-24 fps. Per frame, the game's own
work on the main thread was 40-43 ms; our renderer 1.5-5 ms; SwapBuffers
(waiting for the GPU or the screen) 0.0 ms. The GPU was waiting for the
CPU. The log's `Skinning: native C++ (no FMA instruction: std::fma)` names
the CPU's missing instruction.

**Why that costs so much.** Section 3.1: the game is compiled for plain
x86-64, so every `fmadds` is a call to the maths library's `fma`. With the
FMA instruction the library uses it; without, it computes the exact fused
result in software. Measured on a Linux PC with glibc forced onto its
software path (`GLIBC_TUNABLES=glibc.cpu.hwcaps=-FMA,-AVX2_Usable,-FMA4`),
one call through a non-inlined function: **147 ns** a multiply-add, against
4.7 ns with the instruction. (The Windows runtime's software `fma` was not
measured; the order of magnitude is the point.) Our rewrites (sections 4,
11, findings/60) still called `std::fma` in their copy for CPUs without FMA.

**The change: `decomp::FmaOfFloats` (decomp/cpu_features.h).** Every
fused multiply-add in the skinning loop and in the matrix helpers has three
FLOAT inputs. The product of two floats is exact in double (24 + 24
significant bits fit in 53; float's exponent range squared fits double's),
so `a * b + c` in double rounds once, at the add, which is exactly what
`fma` does. Any nonzero result is a multiple of 2^-298, never one of
double's denormals, so flush-to-zero and denormals-are-zero can't tell the
two apart. The only thing that can differ is which NaN comes out when an
input is a NaN: a NaN result calls `std::fma`, as before. In the FMA copy
`a * b + c` is contracted to the instruction itself (`#pragma clang fp
contract(on)` inside the helper): the generated code there is one
`vfmadd231sd`, as before.

**Checked**, a test program outside the repository (clang 18, `-O2
-msse4.1 -ffp-contract=off`), 200 million triples of floats (random bits,
game-like values, near-total cancellation, tiny and denormal values) plus
every combination of zeros, infinities, NaNs (two payloads), the smallest
and largest floats; with and without flush-to-zero + denormals-are-zero:

| compared | differences |
|---|---|
| plain copy vs `float(std::fma(...))`, library with the instruction | 0 of 200,005,832 |
| plain copy vs the library forced onto its software path | 0 of 20,005,832 |
| FMA copy vs the old FMA copy (`std::fma` inlined) | 0 of 50,005,832 |

Speed of the plain copy in the same loop: 4.0 ns a multiply-add against
147 ns for the library's software path.

**What it changes in the game.** Only the plain copies of the skinning loop
and of the matrix helpers (Mul, MulAffine, Invert, InvertRigid,
Orthonormalise, Normalise3, UpdateTransforms), i.e. CPUs without FMA (or
`--debug_native_skin_no_fma` / `--debug_native_matrix_no_fma`). The log line
now says `no FMA instruction: exact float multiply-add`.

Not done here: every other `fmadds` of the recompiled game still calls the
library. A recompiler-side version of the same idea (with a check that both
multiplicands hold floats, since a recompiled register can hold a full
double) would cover the whole game; that is SDK code. The zone fade and the
frustum test (findings/60) work on doubles and keep `std::fma`.

**Checked in the game** (Windows 11, Ryzen 7 5700X, a CPU with FMA made to
take the plain path with `debug_native_skin_no_fma` and
`debug_native_matrix_no_fma`, both `*_check` flags on, a save loaded on
Wumpa Island, ~1.5 min): skinning 82,564 calls / 80,454,356 vertices, 0
calls differed; the matrix helpers 30.7 million calls (Mul, Normalise3,
MulAffine, Invert, InvertRigid, UpdateTransforms, Orthonormalise), 0
differed.

Not measured: the frame rate on a CPU without FMA. To do: the issue's
reporter (or anyone with a pre-Haswell Intel / pre-Piledriver AMD CPU)
compares the frame rate on Wumpa Island with the previous build.

## 13. One quarter of the frame in a pointer check; multiply-adds inline

**What the profile showed.** Wumpa Island, Native Only, uncapped, V-sync
off (save in the hub, standing still, 15 s of console `profile`): 203 fps,
4.38 ms of game work per frame, and **24.7% of the main thread inside
`BaseHeap::QueryRegionInfo`**, every sample of it called from
`guest_memory::Readable()`. The two game functions at the top of the list,
`sub_8218C820` (12.9%) and `sub_822F2AF8` (6.3%), were that cost: they are
the two places the frozen-pool fix (`game_bugs/state_prop_bounds.cpp`)
hooks, and it asks `Readable()` several times per state prop per frame.

**Why so slow.** `Readable()` asked `QueryRegionInfo` for each page whether
it is committed. That SDK call also measures the REGION the page belongs to,
walking the page table from that page to the region's end under the heap's
lock. Since the game's main heap became one 135 MB allocation
(`system/game_memory.cpp`, findings/71), the region of nearly every game
object is about 33,000 pages long. So each check walked tens of thousands of
page entries.

**Fix.** SDK patch 0024 adds `BaseHeap::QueryRangeCommittedReadable(low,
high)`, which looks only at the asked pages (committed + readable, one
locked pass). `Readable()` uses it and gives the same answers as before
(the old protection test and commit test in one). Its whole cost now: 0.3%
of the main thread.

**Multiply-adds in the whole recompiled game.** The same patch makes the
recompiler emit `rex::ppc::FusedMulAdd(a, b, c)` (in `rex/ppc/intrinsics.h`)
instead of `std::fma(a, b, c)` for every `fmadd(s)`, `fmsub(s)`,
`fnmadd(s)` and `fnmsub(s)`: 3,375 sites. This is section 12's idea applied
to the recompiled code, with the check section 12 asked for, because a
recompiled register CAN hold a full double:

- if `a` and `b` both hold float values (`double(float(x)) == x`), their
  product is exact in double, so `a * b + c` rounds once, at the add,
  exactly as `fma` does (any `c`, any rounding mode; the recompiled code
  turns flush-to-zero off before these instructions);
- otherwise, or when the result is a NaN, `std::fma` as before.

Checked outside the game against `std::fma` on 100 million cases (random
floats, real doubles in `a`, cancellations, denormals, and every
combination of zeros, infinities, NaNs and the extreme floats). Run once
with the library's FMA path and once with it turned off
(`GLIBC_TUNABLES=glibc.cpu.hwcaps=-FMA,-AVX2_Usable,-FMA4`): 0 results
differ, before and after the round to float. Per call in a dependent chain:
2.9 ns, against 3.4 ns (library with the instruction) and 11.3 ns (library
without it). On a CPU with FMA the library call was only ~0.4% of the main
thread. The gain is for CPUs without the instruction (issue #42), where
every multiply-add of the game used to go through the library's software
path.

**Result** (same spot, same settings):

| | fps | game work per frame |
|---|---|---|
| before | 203 | 4.38 ms |
| after (0024 + section 12) | 258-265 | 3.31 ms |

Then the section 12 checks again, on the new build with the no-FMA paths
forced (`debug_native_skin_no_fma`, `debug_native_matrix_no_fma`, both
`*_check` flags): 23 million vertices and ~6 million matrix calls, 0
differed, 0 errors.

**Build note.** This machine's glibc 2.44 no longer declares
`posix_spawn_file_actions_addchdir` (only the `_np` name), but SDL3's cached
configure result still said it exists, so the SDK's rebuild failed in
`SDL_posixprocess.c`. `cmake -U HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCHDIR
out/build/linux-amd64` (inside the SDK) re-runs the check.


## 14. The texture cache at high frame rates

After section 13, the texture cache was ~6% of the main thread uncapped on
Wumpa Island (`TextureCache::Get` inclusive), in a scene where it hashes ~2
textures and uploads ~0.9 per frame. A temporary census of every upload and
hash (address, size, palette copy or not) found two costs that grew with the
frame rate:

- **Palette copies made new images.** Every upload in a still scene was a
  PALETTE COPY (findings/09 s.10): a 256x1 colour table from the game's ring
  of 16 text palettes (`FB05C000`..`FB06B000`), which the game refills with new
  colours about once a frame. Each set of colours is its own cache entry (keyed
  by content), unused entries leave every 64 frames in batches of ~50, and the
  spare-image pool (section 6) kept only 48 images of all shapes: most of a
  batch was destroyed, and the next uploads created new images, each with its
  own memory allocation (`CreateDedicatedAllocationImage`, 1.3%). Now small
  images (one level, at most 1024 pixels) have their own spare cap of 256
  (256 KB of VRAM): 0 new images after the start (log: "uploaded (N into
  recycled images, 0 new)").
- **The write watch's safety net ran per frame.** Each watched texture is
  re-hashed every 32 rounds anyway (findings/20), which at 260 fps is ~4x
  more hashing per second than at 60 fps, for a net that has never caught a
  missed write. It now counts VERIFY TICKS (at most one per 1/60 s,
  `TextureCache::BeginFrame`): the same once-per-~0.5 s per texture as at
  60 fps, at any frame rate. Hashed textures per frame: 2.0 -> 0.5.
- The cleanup's "unused for a while" (10 s, 2 s for palette copies) is
  counted in the same ticks, so at high frame rates colour sets aren't
  dropped after half a second and uploaded again.

Result (shares of the main thread, same spot): `TextureCache::Get` 6.1% ->
2.8%, `XXH3_hashLong` 2.1% -> 0.8%, image creation 1.3% -> 0. The frame
rate of that run isn't comparable (another program was loading the CPU and
GPU at the time). Nothing changes in what is drawn: the same uploads, into
reused images instead of new ones.

## 15. "The draw code" was mostly our recorder; one copy moved off the game thread

The profile listed the game's draw functions near the top (`sub_82443BD0`
xnPrimBuffer::Draw 3.2%, `sub_82430870` EndPrims 2.4%, the vertex writer
2.1%), but those are SELF counts, which include our handlers running inside
them. The game's own instructions in them: 31 and 6 samples of ~14,000
(0.2% and 0.04%). Translating them to C++ would gain nothing. What costs is
the recorder (`OnDrawPrimBuffer` 6.6% inclusive, `OnPrimBufferDraw` 3.7%,
`BeginImmediate` 3.6%, `OnEndPrims` 2.4%) and the first half of our frame end.

- `OnEndPrims` copies each immediate draw's vertices out of guest memory,
  byte-swapping every word. The loop already compiles to `pshufb` (16 bytes a
  step); what remains is reading ~770 KB a frame.
- `PrepareScene` (game thread) then copied that whole frame of vertices and
  indices AGAIN into the GPU's upload pool: ~3% of the game thread
  (`__memcpy_avx_unaligned_erms`). That copy needs nothing from the game,
  so PrepareScene now only RESERVES the pool space and notes the copy; the
  copy happens in `SubmitCommands` right before the pool is flushed, which
  is the record thread (findings/57 s.10) unless a photo wants the frame at
  once. The sources stay valid: the frame's vectors move into `pass_frame_`
  at the hand-over and live until the next frame end waits for the record
  thread.

Result, Wumpa Island, uncapped, V-sync off, same spot (with section 14's
texture cache): **~260 -> ~283 fps**, game work per frame 3.31 -> 3.17 ms,
our frame end on the game thread 0.55 -> 0.34 ms; 0 errors, the picture
(HUD, skinned characters, particles) checked in a photo.

## 16. Small costs of our own that grew with the frame rate

A profile after section 15 (Wumpa Island, uncapped, V-sync off, same spot;
~277 fps) had no single big item left outside the skinning loop, but a few
of OUR costs per draw or per frame:

- **Clock reads for the cost log line.** The renderer timed every texture
  and every mesh-buffer lookup (two `clock_gettime` calls each, ~2,000 a
  frame) only to fill its "textures / mesh buffers" log numbers: 1.3% of the
  game thread. Those per-lookup timers (`TickTimer`) now count the CPU's
  time-stamp counter (`rdtsc`, one instruction) and the log line converts
  the ticks to ms with the counter's rate measured against the steady clock
  since the start (fixed-rate "invariant TSC" on CPUs of the last ~15 years;
  other CPUs fall back to the clock).
- **The material blocks.** `PrepareScene` still copied the frame's
  `MaterialBlock`s (1 KB per draw that has one, ~90 a frame) into the GPU
  upload pool on the game thread. They now join section 15's copies made at
  submit on the record thread; the per-draw touches `PrepareScene` makes
  (texture sizes, feature flags) go into the frame's own array, which is what
  gets copied, so the bytes the GPU reads are the same.
- **The mesh buffers' safety net ran per frame.** As section 14 found for
  textures, each watched mesh buffer was re-hashed every 32 FRAMES: ~11
  hashes a frame at ~300 fps against ~2 at 60. The buffer cache now uses the
  same verify ticks (at most one per 1/60 s); its "unused for 10 s" cleanup
  is counted in those ticks too (in frames it was 2 s at 300 fps). Hashed
  per frame: 10.9 -> 2.4.
- **Lookups.** `GetSampler` (per texture bind) and `BufferCache::Get` (per
  mesh draw) went to `std::unordered_map::find` every time; both now have a
  small direct-mapped table of recent keys in front (the buffer cache's
  holds pointers to map nodes, which don't move; the cleanup empties it
  before it erases).

Our frame end on the game thread: 0.34 -> 0.25 ms per frame; the game
thread's whole frame work 3.27 -> 3.01 ms (277 -> ~300 fps, within this
spot's run-to-run noise of about +-10 fps). 0 errors.

Looked at and LEFT: the per-frame name lookups of menu pages and texts by
our prompt-picture hooks (`prompt_icons` FrontEndFrame / HudFrame, ~14 page
and ~34 text lookups a frame through the game's own search, ~2%). Caching
them would need a reliable way to know a page is still loaded (a stale page
pointer would be a write into freed memory), which the game doesn't give.
The skinning loop (~11%) is at the limit of the bit-identical rules
(section 11), and the vertex-stream writer (~2%) is a plain memory copy.

## 17. The small code model

On Linux x86-64 the SDK compiles everything with `-mcmodel=large`
(`rexglue_helpers.cmake`, "for very large recompiled executables"). Under
that model the compiler can't assume code or static data within 2 GB of the
instruction using it, so every call between functions and every access to a
global is a 64-bit absolute address loaded with `movabs` plus an indirect
call or load through it. This game's whole exe holds ~23 MB of code and
~2 MB of static data, far inside the small model's 2 GB, and the Windows
build (MSVC ABI) has always used the small model.

`CMakeLists.txt` now adds `-mcmodel=small` to our two targets (`crash_mom`
and the recompiled `crash_mom_recomp`; it comes after the SDK's flag, so it
wins); CMake option `CRASHMOM_SMALL_CODE_MODEL` (default ON) turns it off.
An image that ever outgrew it would fail at LINK time (relocation overflow),
never silently. Code size: 23.1 -> 21.4 MB.

Measured on the same spot as above, the two builds alternated (each run =
15 s of `profile`):

| run | large model | small model |
|---|---|---|
| 1 | 302.3 fps, 3.04 ms | 326.4 fps, 2.81 ms |
| 2 | 316.5 fps, 2.90 ms | 316.9 fps, 2.90 ms |
| 3 | 302.2 fps, 3.04 ms | 318.3 fps, 2.89 ms |

About 4% less game work per frame (2.99 -> 2.87 ms on average), never
slower in a pair. The code model changes how addresses are reached, not
what is computed: with `--debug_native_skin_check`, `_matrix_check` and
`_vertex_check` on, 7.7 million skinned vertices, ~2 million matrix calls
and 7 million stream vertices compared, 0 differed; the picture checked in a
photo, 0 errors.

## 18. A dip when a menu closes: palette copies made new GPU images (2026-12-15)

A playtest: "a minor dip when going into the Options and leaving them, in
game and in the main menu, as if it had to do with the animation". Measured
frame by frame (uncapped, `--debug_fps_csv`): in the main menu the frame rate
fell from ~1,700 to ~500 fps for the half second the Options page slid
away, and the time went to the frame end waiting for the GPU, not to the
game. The game's own update and the port's front-end hooks were timed too
(all under 0.5 ms): not them.

**Cause.** A text's colour lives in its font page's palette, which the game
refills with new colours whenever a text fades. Since findings/09 s.10 the
native renderer copies a palette at the draw and keys the copy by its
CONTENT, so every fade step is a new texture entry. Those entries lived like
any texture (swept every 64 frames, ~2 s unused): at 1,700 fps one closing
slide made ~1,600 of them, far more than the 256 spare small images, so
nearly every frame CREATED new GPU images. The log said it: "5.28 uploaded
(0 into recycled images, 1584 new)".

**Fix** (`texture_cache.cpp`, "PALETTE COPIES RETIRE FAST"): palette copies
are listed apart and swept every 8 frames; one unused for 16 frames goes to
the graveyard and becomes a spare once the GPU is done with it, so a fade
keeps a few dozen alive and their uploads reuse images. After: the same
close "12.00 uploaded (3600 into recycled images, 0 new)", and the frame rate
stays at ~1,850 fps through the slide. In game the Options and pause slides
now go smoothly between the menu's rate and play's.

## 19. The frustum test and the zone fade without FMA (2026-12-20)

**What was seen.** A new log from issue #42's reporter (i5-2400, no FMA,
GTX 750; a build of 2026-12-07 with sections 12 and 13): 60 fps on average
over 17 minutes, the game's frame 9-15 ms (40+ ms before). The same log
still says:

```
Frustum test: native C++ (no FMA instruction: std::fma)
Zone fade:    native C++ (no FMA instruction: std::fma)
```

These two rewrites (findings/60) kept `std::fma` in their copy for CPUs
without FMA: a call into the maths library, which computes it in software
there. The frustum test does 2 per plane tested, thousands of planes a
frame.

**The change.** Every input of the frustum test's two fmadds holds a float
(lfs loads, an fmuls / fmadds result rounded to float), so they use
`decomp::FmaOfFloats` (section 12's exact float multiply-add). In the zone
fade, the distance's two fmadds are all floats too; the fade step's
(speed x dt + fade) takes `dt` from the caller in f1, so it is checked once
per call (`double(float(dt)) == dt`): a float -> `FmaOfFloats`, otherwise
`std::fma` as before. New switches `debug_native_frustum_no_fma` and
`debug_native_zone_no_fma` take the plain copy on any CPU, to compare it
with `debug_native_frustum_check` / `debug_native_zone_check` on a PC that
has FMA. The log lines now say `no FMA instruction: exact float multiply-add`.

**Checked**, a test program outside the repository (clang 18, `-O2
-msse4.1 -ffp-contract=off`): the plane test's and the fade's arithmetic,
old against new, 20 million cases each (random bits, game-like values,
zeros, infinities, NaNs, denormals, the largest floats; `dt` a float or a
real double one time in four), normal and FTZ+DAZ:

| compared | differences |
|---|---|
| plain copy, new vs `std::fma` | 0 of 40,000,000 |
| FMA copy, new vs old | 0 outside NaN results |

In the FMA copy both versions are the instruction (`vfmadd`), but the
compiler may order its operands differently: with two NaN inputs, which
NaN's payload comes out can differ (the "inside" answer can't: a NaN
answers inside either way). Speed of the plain copy, 4,000 plane tests:
1.37 ms with glibc forced onto its software `fma`, 0.02 ms new.

**Checked in the game** (Windows 11, Ryzen 7 5700X: a CPU with FMA made to
take the plain copies with `debug_native_frustum_no_fma` and
`debug_native_zone_no_fma`, both `*_check` switches on, a save loaded on
Wumpa Island, uncapped, ~100 s): frustum test 16,484,564 calls, zone fade
575,840 calls, 0 differed.

How much it saves: in that run the frustum test was called ~470 times a
frame (box tests; each walks planes until one rejects the box, 2 fmadds per
plane) and the zone fade ~17 times (3 fmadds per object of its zone). At a
few planes per box that is a few thousand library `fma` calls a frame: at
glibc's ~150 ns, about 0.5 ms a frame on a CPU without FMA. Not measured on
such a CPU; the Windows runtime's software `fma` speed is unknown here.

## 20. The GPU's own time, and the copies between surfaces (2026-12-22)

Players with small GPUs reported dips (issue #42). A GeForce 920M laptop's
logs show our frame end waiting 12 to 15 ms per frame for the GPU in its
slow moments, at 1080p and at 720p. Every measurement until here was CPU
time, which can show that the GPU is late but not why.

**GPU profile** (`src/native/gpu_profiler.*`, setting `gpu_profile`, on by
default). A Vulkan timestamp is written whenever the kind of work changes
in a frame's command buffer (material, the three kinds of resolve, clears,
the frame copy, the present pass). The results are read when the frame's
slot comes round again, after its fence. A log line every
`debug_gpu_profile_log_s` seconds (30) lists the sections by time. Console
`gpu`, `gpu reset` and `gpu resolves` (one frame's resolve list) ask the
running game.

**A slow GPU on a fast PC.** `debug_gpu_slowdown=N` sends every draw N
times, so the GPU work grows N times in the same proportions. Resolves are
not repeated (some clear their source after copying), so their numbers
under the switch are their real cost. See-through draws look wrong while
it is on.

Wumpa Island, 1920x1080, 2x anti-aliasing (the defaults), N = 6, GTX 1660
SUPER:

| spot | GPU per frame | largest parts |
|---|---:|---|
| near Crash's house | 7.9 ms | world 38%, resolves 21%, depth of field 15% |
| waterfall mist | 14.1 ms | glows 31%, resolves 24%, world 16% |

Killing eight Znus at once changed none of these numbers.

**Resolves.** The game draws for the Xbox's 3-strip tiling. Every copy it
asks for is three strips 448 pixels wide (x 0, 416 and 832, overlapping by
32), 28 a frame at the waterfall. The same depth surface is copied into the
same texture several times a frame. `native_resolve_merge` (now
`native_frame_plan` 1; level 2 goes much further, [finding 73](73-frame-plan-for-small-gpus.md))
plans the frame's copies before recording:

1. back-to-back strips of the same copy (same source, destination, kind,
   rows and offset, nothing drawn between them) become one copy;
2. a copy identical to the last one into that texture, with nothing drawn
   into the source since, is skipped;
3. a copy no draw samples before the next copy over the whole texture is
   skipped. The frame's last copy into a texture stays whenever a draw
   sampled that texture in the last 300 frames (the next frame may read
   it).

At the waterfall: 28 copies became 11 (16 strips joined, 1 dead copy, no
repeats). The GPU frame went from 5.13 to 4.94 ms (about 4%, alternated in
one session at normal load). The remaining copies are all read. Frozen
photos with the plan on and off differ no more than two photos with it
off.

A census (log line "copy census") also counts copies whose texture no draw
sampled lately: 0 of 7 colour copies; of 4 depth copies, 1 depth part and 3
stencil parts. The stencil part can't be skipped alone yet (one pass writes
both).

**Settings on a small GPU.** Same scenes, six times the load:

| spot, settings | GPU per frame |
|---|---:|
| house, defaults (1080p, 2x anti-aliasing, depth of field) | 6.56 ms |
| house, anti-aliasing off | 6.23 ms |
| house, 720p, anti-aliasing off | 4.98 ms |
| house, 720p, anti-aliasing off, depth of field off | 4.19 ms |
| house, 540p, anti-aliasing off, depth of field off | 2.68 ms |
| house, 480p, anti-aliasing off, depth of field off | 2.17 ms |
| waterfall, defaults | 11.4 ms |
| waterfall, 720p, anti-aliasing off, particles half | 5.9 ms |

Depth of field "Off" used to save nothing. The setting sets the game's
blur radius to 0, so the native pass still read 14 texels per pixel, every
one the centre. `dof.frag` now returns the centre at once when both radius
values are 0; the motion blur option still applies. Options -> Graphics ->
Resolution now also offers 480p and 540p, below the Xbox 360's 720p: the
HUD stays readable, the picture is softer.

Why these GPUs struggle although their compute is above the 360's (Xenos
~0.24 TFLOPS; GeForce 920M ~0.44, GTX 750 ~1.1): the 360 blends, resolves
and anti-aliases inside 10 MB of eDRAM on the GPU, so overdraw and copies
cost it almost nothing. A PC GPU pays for every blended pixel in memory
bandwidth, and a GeForce 920M has about 14 GB/s, less than the 360's main
memory before counting the eDRAM.

**Render Scale** (`render_scale`, 25-100%, Options -> Graphics under
Resolution): a percentage of the Resolution's rows and columns drawn, then
scaled up to the window by the present pass (`RenderScaleSetting`; never
below 200 rows). Waterfall, defaults otherwise, six times the load: 100% =
11.5 ms, 75% = 6.7 ms, 50% = 5.2 ms per frame on the GPU.

**Next:** first-time stutters (section 21), a texture resolution setting.

## 21. Pipelines ready before a draw needs them (2026-12-28)

**Seen.** A 17-minute session across Wumpa Island had one 34 ms frame that built
ten pipelines (30 ms), although the driver kept a cache on disk. A pipeline is
the driver's compiled program for one combination of shaders and drawing state.
Ours were made by the first draw that needed one, on the game's main thread.

**Cost on a first start** (NVIDIA driver, its disk cache pointed at an empty
folder, start straight into a level, a short fight): 46 to 55 pipelines, 510 to
660 ms of the main thread, the slowest 70 to 78 ms.

**The change** (`src/native/pipelines_ahead.*`, `native_pipelines_ahead`, on). A
`PipelineKey` (32 bytes) says everything a pipeline is made of, so
`MakePipeline(key)` needs no draw. A thread of low priority makes all known
keys from launch on. The game's thread takes a finished one; if the one it needs
is being made at that moment, it waits for the rest; if it is unknown, it makes
it as before and notes the key in `<cache>/native/pipelines.txt` for the next
start. The port ships 125 keys (`known_pipelines.inc`), met in 33 places across
the game with two titans spawned in each; `tools/known_pipelines.py` adds more.
Anti-aliasing and smooth cut-outs change the keys, so the list is fitted to the
settings and made again, in the background, when they change in play.

**After,** same first start, no list from the PC itself, four runs, two of them
in places the list was not collected from: no pipeline made on the main thread.
The thread needs 1.3 s for all 125 (12 ms when the driver has them cached).

On one processor core (two threads) also none, but the level appeared 28.6 s
after launch instead of 26.9 (one run each, starting straight into a save). The
usual start has movies and menus to hide that in.

Not covered: the first use of the particle layer (only with reduced particle
resolution) and the copy passes, a handful made once. Measured with one driver,
on Linux only.

## 22. More than one processor core: what can move (2026-12-28)

**Who does what.** Wumpa Island, uncapped, percent of one core: the game's main
thread 99, our record thread 21, sound 11, two others 9 each, the command ring 8.
The main thread's time: drawing the scene 46%, the actors' behaviours 25%.
Neither can be split over cores: the behaviours depend on their order, and
drawing reads live game objects everywhere. Three smaller jobs were looked at.

**Done: a frame's preparation on the record thread** (`native_prepare_on_thread`,
on). Every draw's textures, meshes and pipeline are looked up after the game's
frame. Nearly always everything is as it was, and nothing of the game's memory
is read. `PrepareCanWait()` decides per frame; it stays on the main thread when

* watched memory was written during the frame, or the last frame used something
  that isn't watched (just changed, so hashed every frame for a while);
* the frame holds a movie, or a picture of the port's own that was made anew;
* a photo or a debug check wants the frame at once.

The game writes its next frame meanwhile. The write watch therefore got a cut
(`WriteWatch::Cut`), taken as the frame ends: later writes count for the next
frame. The half-second safety re-hash asks again after reading, so a write that
overtook it is not reported as missed. What is left: a texture or mesh met for the
first time is read a moment later than before. Waiting for the GPU stays on the
main thread, before the game's next frame reads the controller.

Instructions per frame on the main thread, which vary by 0.5% between runs where
the time varies by 10%:

| | on the main thread | on the record thread | |
|---|---:|---:|---:|
| Wumpa Island, level start (2 runs each) | 19.5 million | 18.1 million | -7% |
| Ratcicle Kingdom, riding a titan (1 run each) | 22.0 | 20.9 | -5% |
| Wumpa Island, one processor core with two threads (2 runs each) | 19.5 | 18.1 | -7% |

The time per frame fell by 4 to 15%, also with the game held to one core (3.64 to
3.46 ms). In play 297 to 300 of 300 frames qualified. Tried: boot movies, menus, a
fight, an area change, split screen, a controller unplugged, resolution and
anti-aliasing changed in play. In a frozen scene, switching back and forth made
no difference beyond the slow drift the scene has anyway.

**A palette that kept a whole area on the main thread.** Near Wumpa Island's R3 no
frame qualified, in split screen or not. The water binds a palette through a
sampler; the game rewrites that ring of 16 all the time, and unlike other
materials' palettes it was read at the frame's end. It is now copied at the draw
too: 300 of 300. The log line says how many frames stayed and why.

**Split screen with area borders** (section 7 of findings/77): player 2 alone over
the R3 / R3D border, 730 units from player 1, then both together, there and back.
Both players' areas stayed loaded, nobody was held back while walking. Player 2
alone, slowest 1%: 75 and 78 fps with the original's loading slices, 90 to 115
with the new ones (2 and 8 crossings).

**Not possible: skinning on another core** (5% of the main thread, more in fights).
Only our recorder reads the skinned vertices, but the same loop makes the
piece's bounding box, which `sub_823DE5B8` stores in the object for the game's
visibility tests. A box that arrives at another moment every time would make
characters appear and vanish at random; the box needs every skinned position, so
it can't be made alone.

**Not worth it: looking menu texts up by a kept key** instead of hashing some 30
names per frame. 0.2% fewer instructions, hardly measurable. Removed.
