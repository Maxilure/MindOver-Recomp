# 22. Crash "falling" for a split second above 30 fps: when the game logic hears about the ground

2026-10-01. Found in playtesting at 60 fps: stepping down a stair-like
descent of ordinary walkable ground (seen first near the entrance of the
Ratcicle Kingdom), Crash switches to his **falling animation** for a split
second at every step, then catches himself. At the original 30 fps the same
spots are fine.

Short version: going down a small step, the physics loses the ground for a
moment and finds it again a few hundredths of a second later, at 30 fps and
at 60 alike. At 30 fps that usually happens within one frame, so the logic
that picks Crash's moves never notices. At 60 fps the same moment spans two
frames, the move logic asks in between, hears "not on ground" and starts the
fall. The fix (`--ground_grace_ms`, 40 by default) hides a lost ground
contact from the game logic for a little longer than one original frame.
On bumpy slopes the real cause turned out to be the reach check holding one
triangle; section 11's handover fixes that at the source. On real steps the
grace is still what hides the losses (findings/69 s.5).

## 1. How the physics keeps a character on the ground

**Character variables.** A behaviour doesn't keep its state in itself: each
character (`this+88`) has an array of numbered variables (`actor+32`; one
special actor uses the static table `0x82597B30` instead, lookup
`sub_821830E8`). Every moving character has a **`CPhysicsBehaviour`**
(RTTI, vtable `0x82032FC4`). Its setup (`sub_8217CD48`, vtable slot 2)
registers the variables it uses by ID and stores their indices in bytes:
`+39` = variable 10, the **ground contact** (a pointer to the collision
object under the character, 0 = none), `+40` = variable 11, a steep-ground
contact. `IsOnGround` (`sub_82182A88`, reached through the stub
`sub_82182B18`) is "ground contact != 0". It was found through its name,
registered for scripts at `0x82181A4C`.

**One frame** (`CPhysicsBehaviour::Update`, vtable slot 4, `sub_8217D0A0`,
`f1` = the frame's time step):

1. **Integrate** (`sub_821805F8`): gravity (`sub_82182A00`, −60 units/s²
   for Crash, −20 for the other characters seen), air drag only off the
   ground (in fixed 1/60 s steps), then the move = velocity x time step.
2. **Sweep.** The move goes on as a message; the collision code sweeps the
   character's collision ellipsoid through the world and reports what it
   touched through vtable slot 5 (`sub_8217DCF8` → `sub_8217E2A8` →
   `sub_821809C8`), which sets the ground contact through **SetContact**
   `sub_82182400(this, 0 ground / 1 steep, object)`.
3. **Reach check** (`sub_8217D008`). The contact is kept only while the
   *same collision triangle* is still within reach of the ellipsoid
   (`sub_8217D668` → `sub_8224E380`, a fixed distance); otherwise it's
   cleared (`SetContact(0, 0)` from `0x8217D090`).

A jump drops the contact itself (`ForceOffGround`, SetContact from
`0x82182CFC`) before the physics runs.

## 2. Who decides "falling": the fight tree, compiled into the game

Crash's moves and animations are chosen by his **fight tree**. Its source
ships on the disc as Lua (`fighttrees/Crashlua` in `default.rcf`). The file
format turned out to be Radical's own variant of Lua 5.0, read from the
game's loader (`LoadFunction` `0x8241AEA8`):

* header: `ESC "Lua"`, version byte `0x51`, little-endian, `int` / `size_t`
  / instruction / number sizes (number = 4-byte float), then a 4-byte test
  number;
* per function, Lua 5.0's order: source, line defined, 4 bytes (upvalues,
  parameters, vararg flag, stack size), line info as **16-bit** numbers,
  locals, upvalue names, constants (nil / float / string only) followed by
  the nested functions, then the code;
* instructions: Lua 5.0's layout and opcodes up to `RETURN` (27); `CLOSURE`
  is 35 (one opcode more than stock 5.0 before it).

Decoded, the walking/running state reads (source line ~2409):

```lua
if not IsOnGround(physics) and not IsTeleporting(physics) then
  if IsWalkingOffCliff(ledge) and GetSquareOfStickExtent(self) < 0.81 then
    return 522        -- walking slowly off an edge
  end
  return 523          -- fall
end
```

There's no counter and no timer: **one** "not on ground" answer starts the
fall. On the Xbox 360, though, the Lua is never run for this: tracing every
call of `IsOnGround` showed the script binding is never used while Crash
walks. The same tree is **compiled into the executable**. The walking state
is `sub_821A0DB0`, which returns the very same branch numbers (317, 321,
323, 324, ..., 522, 523, 531, 558, −1) and asks `IsOnGround` at
`0x821A121C`. The Lua copy (it also checks Wii remote motions) is for other
platforms.

## 3. Measuring it: a ground trace

`src/ground_physics.cpp` wraps `Update`, `SetContact` and `IsOnGround`
(strong definitions of the generated weak functions, like the audio trace).
With `--debug_ground_trace=<file.csv>` (`tools/play.sh --ground-trace`) it
writes one line per physics update of a moving character, one per contact
change (with the caller), and one per "not on ground" answer given to code
outside the physics (with the caller and how long ago the contact was
lost). Crash is easy to pick out: gravity −60.

**The order within one frame** (60 fps, milliseconds from the moment the
reach check dropped the contact):

| ms | What happens |
|---|---|
| −0.4 | the walking state asks: on the ground |
| +0.0 | physics update: the reach check drops the contact |
| +15.3 | next frame, the walking state asks: **not on the ground → fall** |
| +16.0 | physics update (still no contact) |
| +16.5 | collision sweep: ground again |

So the move logic only hears about a contact that's still lost after the
sweep of the frame that lost it.

## 4. Why a higher frame rate shows it

Going down a step, the contact is lost and found again a moment later, about
as often at 30 fps as at 60 (the same descent was walked at both). At
30 fps a frame lasts 33 ms, so most of those drops are over within the frame
that started them: the next sweep finds the lower step before the move logic
asks again. At 60 fps a frame lasts 17 ms. A drop that 30 fps hid now
spans two frames, the logic asks in between, and the fall starts. At 144 fps
it spans even more frames.

## 5. The fix

For up to **`--ground_grace_ms`** (default 40) after the reach check drops a
character's ground contact, every caller of `IsOnGround` *outside the
physics' own code* (`0x8217B000`-`0x82184000`) still hears "on the ground".
At 60 fps the logic asks about 16, 33 and 50 ms after a loss. Played on
the stair-like descent itself (traces at 60 fps):

| Grace | Losses heard by the move logic | Notes |
|---|---|---|
| 0 (off) | 48 of 63 | every loss of 10 ms or more |
| 30 ms (one original frame) | 5 of 15 | the two-frame drops (33-34 ms) still heard, 2-4 ms after the grace ran out: falls still seen now and then |
| 50 ms | 32 of 95 | nothing under 42 ms heard, but 50 ms sits right on the third check: heard or not by frame jitter |

40 ms, halfway between the second and third check, hides drops of up to two
60 fps frames. A real fall (an edge, a cliff) still starts within three
frames (~50 ms).

What stays exact:

* the physics (gravity, air drag, sliding, the reach check and the sweep),
  which keeps the real answer;
* jumps: their contact is dropped by `ForceOffGround`, which gets no grace;
* `--fps_cap=30`: the grace is off there (the original game, unchanged).

**A first attempt was wrong.** It changed gravity instead: a 1/30 s gravity
step while on the ground, to press characters onto uneven ground as hard as
at 30 fps. That made Crash slide on steep ground (the steep-ground slide
gathers that gravity) and didn't stop the falls, because the drops
themselves were never what differed between 30 and 60 fps. It was removed.

## 6. Results

The same scripted walk around the Ratcicle Kingdom courtyard:

| Run | Ground lost (airtime) | Heard by the move logic |
|---|---|---|
| 30 fps (original) | 3 (1, 1, 34 ms) | 1: the 34 ms one |
| 60 fps, no grace | 2 (17, 84 ms) | 2: both |
| 60 fps, grace 30 ms | 2 (15, 68 ms) | 1: the 68 ms one |
| 144 fps, grace 30 ms | 4 (0, 7, 21, 105 ms) | 1: the 105 ms one |

Short drops are hidden at 60 and 144 fps as at 30; longer ones still reach
the logic, as they did at 30 fps. In play on the descent, 30 ms removed most
falls; with 40 ms (the table in section 5) the falls on the descent are
gone.

## 7. Open questions

* More playtesting of the grace: other areas, other characters' move logic
  (the grace applies to every character), higher frame rates.
* Other logic that depends on the frame rate the same way (anything that
  reacts to a single frame's state).
* The fight tree's Lua copies: a disassembler for this format makes every
  character's move logic readable (`fighttrees/*lua`: Crash, the bosses, the
  enemy types), a start for the roadmap's script work.

## 8. Measured with exact replays: the slope "skip"

With the fixed step and game-frame replays (findings/29 s.6), the same
recorded presses can be run at exactly 30 and exactly 180 frames per second
with the ground grace off. A recorded walk down the stepped slope at the start
of the Ratcicle Kingdom courtyard (about 5 units of descent):

| | 30 fps | 180 fps |
|---|---|---|
| ground contact losses on the slope | none | 7 (44, 6, 39, 106, 139, 78, 61 ms) |
| vertical speed while walking down | steady about -4.3 units/s | sawtooth: snapped to 0.00, then gravity |

Frame by frame at 180 fps, each skip goes the same way: the body lands on the
slope with the slope's speed (about -3.9), a contact snaps the vertical speed
to exactly 0.00, gravity (-60 units/s², -0.33 per 1/180 s frame) needs
about 70 ms to rebuild -4.3, the body drifts off the surface meanwhile, the
reach check drops the contact, and the body falls for about 100 ms until it
meets the slope again. Long enough for the fight tree's fall branch: the
"trip".

**Who writes the 0.00.** The console's `who` on the physics velocity
(+108) over the whole slope: three writers, gravity (`sub_82182A00`), an
add-velocity helper (`sub_821829A8`, from the character's movement code) and
the setter `sub_821829E0`. Only the setter wrote 0, and every zero came from
the collision response `sub_8217F068` (at 0x8217F0CC). That response is a
slide: `sub_822EB850(out, v, n, e)` returns `v` unchanged when it moves away
from the surface (`n·v >= 0`), else `v - (1 + e)(n·v) n`. Exactly 0.00
vertical speed after a slide means a contact normal of exactly (0, 1, 0):
at those moments the body touches something FLAT, on a slope.

**The numbers of the reach check** (`sub_8217D668`): Crash's collision
shape is a `CReactiveCollisionEllipsoid` with half-sizes 0.5 / 0.8 / 0.5
(x / y / z, at shape +32); the contact stays while the body is within
0.8 x 0.25 = 0.2 units of the contact object (constant 0.25 at 0x8201F558;
a second probe for the ground uses 0.5 x 0.3 at 0x8201F9C8).

Open: where the flat contacts on the slope come from (the collision mesh
under the slope, or an edge contact between its triangles); the contact
normal at each response (contact record +68, restitution +84) answers it.
![Vertical speed on the slope at 30 and 180 fps](../images/slope-skip-30-vs-180.png)


## 9. Moving floors that stop above 30 fps (a soft-lock)

2026-10-16. A different bug in the same physics, found in playtesting at
180 fps with the Native Only picture. In the space station level, a round
arena's floor is a set of rings that **sink** at 0.5 units per second while
enemies attack; reaching the bottom is the way on. At 180 fps the rings
moved a few centimetres and stopped for good. At 30 and 60 fps they sink
normally. With the emulated picture, 180 fps didn't show it, only because
the emulated GPU can't actually reach 180 there, so frames were longer.

### What moves the floor

The rings follow a path: `CPathFollowingBehaviour` (vtable 0x8202FA1C,
update = slot 4, `sub_82158830`, f1 = frame time). Each frame its step
(`sub_82159428`) counts the path's remaining distance down by speed x frame
time and sends the step to the ring's physics as a "move by" message. The
physics adds it to its position; the physics update then moves the world
matrix and tells whatever rides the ring.

### Three minimum steps, all tuned for 30 fps

| Where | Check | Minimum per frame |
|---|---|---|
| path follower's sender `sub_82159618` (0x82159670) | step² > (game speed)² x 1.6667e-05 | 0.0041 units |
| physics "move by" handler `sub_8217E6B0` (0x8217E72C) | the same | 0.0041 units |
| physics transform handler `sub_8217E850` (0x8217E984) | moved² > 1e-05 | 0.0032 units |

At 30 fps the floor steps 0.5 / 30 = 0.0167 units per frame and passes all
three. At 180 fps it steps 0.0028 and fails the first two. The step is
**dropped**, but the path's remaining distance was already counted down, so
that movement is lost. The floor only moved on frames longer than about
8 ms (enemies on screen), rarer and rarer as the fight emptied out and the
frame rate steadied, until it stopped. The third check doesn't lose
movement (the gap grows until it passes) but makes moving objects hop every
other frame above ~160 fps.

### The fix

Three midasm hooks (`src/ground_physics.cpp`, manifest entries next to each
address) scale each minimum by (frame time x 30)² when a frame is shorter
than 1/30 s. The minimum then stands for the same **speed** the original
had at 30 fps, at any frame rate; at 30 fps and slower nothing changes. The
frame time comes from the path follower's update (wrapped) or from the
physics object (+0xA4, written by its update). `--platform_move_fix=false`
turns all three off.

Measured by replaying a playtest's recorded inputs into the arena, Native
Only picture, god mode on, ring height 36 s after the start:

| Run | Ring height |
|---|---|
| 180 fps, fix off | −0.21 (stuck) |
| 180 fps, fix on | −10.0 (the bottom) |
| 60 fps, fix on | −5.2 (on its way, like the original) |

### How it was found

The input recording (`input_record.h`) of the playtest that got stuck,
replayed at 30 and 180 fps. The debug console's `snap` + `diff` (a diff can
now go to a file: `diff <name> > <file>`) found the objects whose height
fell while x and z stayed at the arena's centre. Temporary probes on the
physics position writers gave the call stack into the path follower, and
Ghidra's pseudo-C plus `xexdis` showed the three minima.

## 10. Where the flat contacts come from: the game's "don't slide" rule

Section 8 left open why a body walking down a slope at 180 fps meets a
contact with a normal of exactly (0, 1, 0). The ground trace now has an `R`
line per collision response (`sub_8217F068`): the normal, the restitution and
the velocity before and after, plus the caller. On the same downhill walk
(Ratcicle Kingdom courtyard, (262.3, 31, -126.7), stick left, on foot, ground
grace off) every flat response came from one place, the collision report
`sub_821809C8` (+0x858), and none of them came from a flat triangle.

What that function does with a contact (Ghidra's pseudo-C, checked against
`xexdis`):

1. It scales the collision's normal (+0x48..+0x50 of the collision record)
   and normalises it.
2. It sorts the contact by `normal · up` into ground / steep / wall, using two
   thresholds at 0x825A54BC..C4.
3. **For a ground contact**, when the behaviour's flag `+0xF0` bit 0 is on
   (Crash's is) and the body's horizontal physics speed is under 4 units/s
   (`vx² + vz² < 16`), it **replaces the normal with straight up** (the up
   vector at 0x82507994). A collision flag (`+0xBC` bit 1) changes the test
   to "normal y > 0.707".
4. It hands the normal to the response, which slides the velocity along it:
   with straight up, the vertical speed becomes exactly 0.

It's a deliberate rule: a character standing still on a slope shouldn't
slide down it. But while Crash RUNS, his physics velocity stays near zero
horizontally. His run moves him through the "move by" path (section 9),
not through the physics velocity, so the rule fires while he runs too. Every
time it does, his falling speed resets to 0. At 30 fps one frame of gravity
(-2 units/s) follows the slope again at once. At 180 fps the small steps
leave him short of the slope for tens of milliseconds, the reach check drops
the contact, and the fight tree hears a fall.

Numbers from the exact-replay probes (same input, same start):

| downhill walk, 3 s | 30 fps | 180 fps |
|---|---|---|
| ground contact losses | 0 | 5 (22-150 ms each) |
| frames with the vertical speed snapped to 0 (1.2 s of the walk) | 1 of 35 | 3 of 215 |
| running speed going down | 8.25 -> 8.8 | steady 8.0 |

On flat ground the same probes (jump, high jump, double jump, run, run + jump,
light / heavy / air attacks) agree within one 30 Hz input frame: peaks within
0.02 units, attack lunges within 1-3 %. The engine's time steps are sound;
this rule (and the minimum steps of section 9) are the exceptions found so
far.

The rule itself was left alone (it is also what keeps a character standing
on a slope). What turned the stopped falling speed into a fall was the reach
check: section 11 has the fix.

How it was measured: fixed step from launch (`--fixed_step=30` / `180`,
`--fixed_step_fast`), the console's `goto` + game-frame `replay` per probe,
`track` CSVs, `--debug_ground_trace` for the `R` lines. The write watch
(`who`) was no use here: the contact record lives on the stack, and the
watch caught the stack being reused.

## 11. The fix: the ground contact moves on to the next triangle

Section 10 explains why the falling speed stops. What actually drops the
contact is the reach check: contact slot k of the `CPhysicsBehaviour`
(`this +0x34 + 12k`: `+0` object, `+8` triangle number) remembers ONE
collision triangle, and `sub_8217D668(this, k)` asks `sub_8224E380` whether
the body is still within reach (0.25 x its shape size) of that triangle. The
collision sweep moves the contact to another triangle only when the body
touches the surface.

At 30 fps the body touches the slope every frame (one frame of gravity is
2 units/s), so the contact always holds the triangle under Crash. At 180 fps
he hovers a hair above the slope for a few frames (frame by frame: no
collision response for 4-6 frames in a row), walks onto the next triangle
meanwhile, and the check fails. **Every ground loss measured was at a
triangle change**, typically where the slope gets steeper.

**The fix** (`ground_triangle_handover`, on by default; only for frames
shorter than 1/30 s, so 30 fps keeps the original rule): a wrapper on
`sub_8217D668`. When the ground check (k = 0) fails, it tries the triangles
that share a corner with the old one, i.e. the ones he can have walked onto.
A candidate must be ground by the game's own test: normal · up greater than
the float at `0x825A54C4`, the threshold the collision report sorts contacts
with. Each candidate's number is written into the contact and the game's own
reach check runs again; the first within reach keeps the contact. If none is
within reach, the original answer stands and the contact is dropped.

The collision mesh, read from a live game: the object's collision part =
`*(object +0x10)`, its mesh = `*(part +0x24)`: `+0x08` corners (3 floats),
`+0x10` triangles, `+0x18` u16 corner count, `+0x1A` u16 triangle count,
`+0x1C` byte = 16-byte triangle entries instead of 8. A triangle entry is u16
corner numbers at `+0/+2/+4` and flags at `+6`. The courtyard's ground mesh:
1,310 corners, 2,441 triangles.

Results (exact replays, ground grace off):

| | 180 fps before | 180 fps with the handover |
|---|---|---|
| downhill walk (section 10): ground losses | 5 | 0 |
| a steeper walk across the same slope: ground losses | 3 | 0 |
| walking off the 5-unit ledge next to it (2 of 5 directions reach it) | falls | falls (1 loss each, lands ~6 units lower) |
| flat-ground probes (jumps, run, attacks) | | jumps identical, the rest within 0.1 units |

A first version accepted only neighbours with a normal y of 0.7 or more. It
missed steep parts of the slope that the game still calls ground (old
triangle at 0.59-0.63), hence the game's own threshold.

The trace has an `H` line per handover (old triangle, the one kept or -1,
neighbours tried / skipped).

### The stair-like descent is the same slope

The ground traces from the first reports (section 5, the "stairs") put
every heard loss between (264, 30.6, -126.1) and (268, 25.4, -117.2): the
same courtyard descent as section 10's slope, seen from other directions.
So the handover is a fix for the original report too. Checked with exact
replays from the top of the descent, ground grace OFF, 16 walks (run and
walk, 8 stick directions, 3.5 s each):

| | 180 fps, no handover | 60 fps, handover | 180 fps, handover |
|---|---|---|---|
| walks with split-second ground losses on the slope | 3 of 16 (5 losses on each of the two downhill runs, 22-106 ms) | 0 | 0 |
| falls off the real ledge (6-8.6 units) | 3 | 4 | 3 |

At 180 fps one walk loses the ground for single frames (6 ms) three times
right at the ledge lip, a few frames before walking off it, with or
without the handover: too short to see.

Random play over the courtyard (`gen1.py`: 90 s each, 3 seeds, stick
wandering, jumps, attacks; ~230 units walked per run, the three frame
rates following nearly the same path), ground grace off. A "short" loss is
one under 150 ms that drops less than 0.6 units, the kind that showed as a
split-second fall:

| | 30 fps (original) | 60 fps | 180 fps |
|---|---|---|---|
| short ground losses, 3 runs | 2 (33 and 100 ms) | 0 | 0 |

With the handover, above 30 fps the move logic hears no more split-second
losses than the original does at 30 fps, without the ground grace. For the
slopes, the grace is no longer needed.

**But real steps still need it (findings/69 s.5):** the test course has
REAL stairs, which the courtyard doesn't. On them the handover changes
nothing, and high frame rates give more split-second losses than 30 fps
(walking down 0.25 steps at 180 fps: 21 one-frame losses, at 30: none). The
grace hides those, so it stays on (40 ms) until a step-down fix at the
source exists.

## 12. Step edges: the contact the sweep has just touched

**What happens on real stairs** (the test course's stair lanes, findings/69
s.4; ground trace + the console's `who` on the contact words). Walking down,
Crash's rounded body rides over each step's edge. The collision sweep keeps
touching the corner (a ground-type contact, normal about (0.75, 0.65, 0)),
and the next physics update copies it into contact slot 0; later in the same
update the reach check calls the upper step's triangle out of reach (the
body's middle is past its edge) and the contact is cleared. At 30 fps one
frame's gravity puts the body back onto the corner every frame and the last
frame lands it on the lower step at once: the move logic never hears a loss
(0 on the 0.25 stairs, walked). At 180 fps the body moves down only a hair
per update, so the sweep touches the corner every second or third update:
in between, the reach check clears the contact and the walk logic hears
"not on ground" (21 times on the same stairs).

**Where it is:** CPhysicsBehaviour::Update (sub_8217D0A0) at +0xE0 calls
sub_8217CF78(this, k) for k = 0 and 1. It copies slot k from the sweep's
result table (`*(this +168) + 56k`) only when that entry's byte +52 has bit
0x80 (the sweep found a contact of that kind this frame): the object
(sub_82182FE8 -> `this +0x34 + 12k`), the part (+0x38), the triangle
(entry +48 >> 3 -> +0x3C), and returns 1. At +0x3D8, sub_8217D008 runs the
reach check (sub_8217D668) and clears a slot out of reach (sub_8217C888).

**The fix** (`ground_touch_keeps_contact`, on by default; frames shorter
than 1/30 s only, like the handover): when the reach check calls the ground
contact out of reach and the handover finds no neighbour, keep it if a
refresh copied a ground contact from the sweep within the last 1/30 s of
the body's own physics time, no longer ago than one of the original's
frames. The contact holds the triangle the sweep last touched. A real ledge
still drops it once the sweep has touched nothing for 1/30 s (the original
also decides once per 1/30 s frame). A first version that only looked at
the same update's refresh kept 17 contacts in a whole run: the touches come
every second update. Trace line `K` = a contact kept this way.

**Results** (test course, exact replays, ground grace OFF; short losses /
real falls, as in findings/69 s.5):

| | 30 fps (original) | 60 before | 60 after | 180 before | 180 after |
|---|---|---|---|---|---|
| stairs, walking | 3 / 2 | 8 / 2 | **2** / 0 | 36 / 1 | **11** / 0 |
| stairs, running | 12 / 11 | 19 / 11 | **14** / 10 | 20 / 12 | 20 / 12 |
| ramps + bumpy slope | 2 / 11 | 0 / 5 | 0 / 9 | 0 / 6 | 0 / 6 |
| copy of the courtyard descent | 1 / 2 | 0 / 3 | 0 / 3 | 0 / 2 | 0 / 2 |

At 60 fps the stairs now match the original. At 180 fps what's left is
the first update at each edge: as the body tips over the corner, the gap
between the sweep's touches grows past 1/30 s (33, 39, 44, 50 ms: each touch
stops the small fall, the corner slopes away, and a 180 fps step of gravity
adds little). Running down the 0.25 stairs is a real 50 ms drop per step
(the original's is one 33 ms frame, heard once there too). The ground grace
(40 ms) hides what's left, so it stays on.

## 13. Wall climbing above ~250 fps: a fixed minimum step

A playtest: on a climbing wall, pushing forward barely moved Crash (jumping
up the wall still worked). It happened in single view, where the frame rate
runs into the hundreds; in split screen (~200 fps) it climbed normally.

**Measured** on the desert wall of a test save (Crash on foot, jump onto the
wall, hold forward, the debug console reading the physics position):
5.0 units/s at 30, 120 and 240 fps; 0.1-0.2 units/s at 500 fps and uncapped.
The climb behaviour asked for the same speed at every rate (its velocity
smoother `+0x1C` at 5 units/s), and the physics' transform handler
`sub_8217E850` got the SAME requested position frame after frame; only the
odd slower frame (dt 0.0025-0.003 s instead of 0.002) moved him, by ~0.012.

**Cause.** `CControllerWallClimbBehaviour` (vtable 0x8202A684), Update slot 4
`sub_821160C8` (f1 = frame time): the step is the smoothed speed times the
frame time, plus (while touching the wall) a pull of 0.3 x the wall offset
(`+0x58..+0x60`); a VERTICAL step under 0.01 units is dropped
(`0x82116438`: `fcmpu f4, f13`, f4 = |step y|, f13 = 0.01 from 0x8202833C).
At 30 fps that's a dead zone of 0.3 units/s; at 500 fps a full-speed climb
is exactly 0.01 a frame.

**Fix** (`ground_physics.cpp`, setting `climb_speed_fix`, on): the Update is
wrapped to note its frame time; a mid-function hook at `0x82116438` scales
the 0.01 by (frame time x 30) below 1/30 s, the same 0.3 units/s dead zone at
any frame rate. f13 is read only by that compare (overwritten at
`0x82116454`).

## 14. A body just put somewhere new: one 1/30 s step

**Seen:** above 30 fps, a ridden Ratcicle arriving in a new area plays the
area's intro cutscene in its **falling pose**, legs dangling above the floor
and the rider out of sight; at 30 fps it stands. Spot: the jungle area exit
near (-182.4, 11.2, -238.7), arriving at (-256, -0.105, -73).

**Not the game's design.** The titan fight tree (Strong.bfig) has one cutscene
state, `NIS`, whose Ratcicle branch plays `PTRN_strong_idle` (leaves by
`ExitNIS` once the script reports `NISFinished`). The falling pose comes from
the tree's air check (root `EnterAir`) answering "not on the ground" all
through the cutscene: `--debug_ground_trace` shows the titan's IsOnGround
asked from 0x821F09C8 every frame, answer 0.

**Why only above 30.** The area change places the body about 0.0036 units
*inside* the floor, with no ground contact. Its physics then runs once or
twice before the cutscene stops updating it (console `who` on the velocity:
4 writes in 3 s, all zero). At 30 fps that update is 1/30 s long: gravity
moves the body far enough for the collision sweep to meet the floor (contact
found, body lifted to its resting height -0.1027). Uncapped it is ~4 ms: the
body moves ~0.001, the sweep meets nothing, and the contact never comes until
the cutscene ends. Switching to 30 fps live just before the exit was enough;
switching back 1 s later (before the cutscene took over) was not.

**Fix** (`placed_body_settles`, default on, `src/ground_physics.cpp`): the
physics Update wrapper remembers each body's position after its update; when
the next update finds it more than 5 units away (a placement: no physics move
covers that in one update under the game's 0.1 s step clamp) and the step is
shorter than 1/30 s, that one update runs with 1/30 s. Our console `goto`
counts as a placement too.

![Same frame of the intro cutscene uncapped, without and with the fix](../images/titan-intro-cutscene-settle.jpg)

**Found along the way:** the console's physics lookup (`PhysicsOf`, used by
`track` and `goto`) only looked at actor +308; a Ratcicle's physics is at
+900 (another Ratcicle instance had none in its first 4 KB), so the lookup
now searches the actor's first 1 KB. And No AI froze the ridden titan:
the freeze rule worked out the actor as controller - 0x40, which holds for
Crash (controller inside the actor) but not for titans (controller is its own
object at actor +0x1C); it now takes the actor the update passes in r4.

## 15. Walking that sticks to the floor above ~600 fps

**Seen:** with the frame rate uncapped in a small place (Crash's house, 600 to
1,100 fps), a tap or a short press of a key sometimes doesn't move Crash, or
moves him a fraction of the usual distance.

**Measured:** the same 0.45 s press walks 1.7 to 2.1 units at 30 to 500 fps and
0.2 to 1.5 uncapped. At an exact 700 fps (`clock fixed 700`) he never starts.

**Why.** Four fixed minimums per frame, harmless at 30 fps. A walk starts slowly,
so at a very short frame its first steps are all below them:

| Where | Rule |
| --- | --- |
| solver `sub_822543E0`, 0x822544E8 | a step under 0.005 units isn't made (2.5e-05, squared) |
| the same, 0x8225452C / 0x822545C4 / 0x82254720 | nor is its flat or upright part under 0.0032 (1e-05, squared) |
| the same, 0x822547BC / 0x822547F0, and 0x82254EB0 | a body that wants to move under 1e-05 on x and z is "settled": its speed becomes 0 |
| `sub_8217EAC0`, 0x8217EAEC | speed added in one frame is ignored under 0.032 units/s (0.001, squared) |

A dropped step doesn't add up: the speed falls back to what really happened.

**Fix** (`walk_step_fix`, default on, `src/ground_physics.cpp`): below 1/30 s the
minimums shrink with the frame time. The step ones shrink with its *square*,
because what must get through is one frame's speeding-up from rest, acceleration x
time^2. At 30 fps nothing changes.

**After:** 2.2 to 2.4 units in the first 0.45 s at exact 60, 600, 700 and 1,000
fps, and 1.9 to 2.5 per press uncapped. Standing still on uneven ground he
doesn't creep.

## 16. The edge of a climbing wall

**Seen:** pushing sideways at the edge of a climbing wall, Crash flips back and forth and
sinks, worse at high frame rates.

**Why.** The climbing state's decision (`sub_8219E228`) lets go the moment the wall sensor
(`sub_821165A8`) misses. Letting go pushes him 0.3 x the wall offset away (`sub_821164A8`),
then the air state (`sub_8219E488`) grabs again at the next touch. Measured at an exact frame
rate on one wall: about 7 rounds a second at 30 fps, 14 at 180.

**Fix** (`src/world/wall_climb.*`, `climb_edge_hold`): he stays at the last spot that had a wall,
and the stick's part that leads off it is left out; up, down, back, jumping and letting go work as
before. He is first moved as far as a 30 fps frame would have gone, so a gap that the original steps
over is stepped over at any rate. A wall is only noticed by moving into it, so while he is held his
body is given that speed.

| Direction changes in 8 s at the edge | 30 fps | 60 fps | 180 fps |
|---|---|---|---|
| pushing sideways, before | 21 | 42 | 36 |
| pushing sideways, now | 1 | 1 | 0 |
| pushing up and sideways, before | 19 | 59 | 81 |
| pushing up and sideways, now | 1 | 1 | 0 |

**A climb that never ends** (reported after getting off a titan and grabbing a wall in the air)
could not be reproduced. `climb_runaway_guard` stops a rise that goes on for 0.3 s with the stick
at rest and logs what carried him ("Wall climb: rising without the stick"). Not seen working.
