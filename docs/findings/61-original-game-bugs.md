# 61. Bugs of the original game

Some bugs reported by players are in the Xbox 360 release itself: mistakes
in Radical's own data or code, not effects of the recompilation. The port
fixes them where the fix is small and leaves the game's look and feel
otherwise untouched. Each fix has its own setting (default on), so the
original behaviour can still be compared. Code: `src/game_bugs/`.

| Bug | Setting | Section |
|-----|---------|---------|
| Spike's jacking sound plays twice | `fix_spike_jack_sound` | 1 |
| A new hint line cuts off the one being spoken | `fix_speech_cut_off` | 2 |
| Coco's wrench swings out of her hand | `fix_held_props` | 3 |
| Buried mojo orbs blink when another one appears | `fix_buried_fade` | 4 |
| A Stinky's glass helmet breaks into triangle patches | `fix_glass_depth_pass` | 5 |
| "Super Crash": Crash on foot breaks titan-only objects | `fix_breakable_protection`, `fix_titan_only_strength` | 6 |

## 1. Spike's jacking sound plays twice

**The report:** jacking Spike, or Spike in the Hero levels, plays the
jacking sound twice; no other titan does that.

### Where a jack's sounds come from

A character's moves are a fight tree, `fighttrees/<type>.bfig` in
`default.rcf` (data/fight_tree.h has the file's node format). Spike is a
"Strong" titan, like the Battler, Phantom, Ratcicle, Shurtle and Sludge,
so its moves are in `fighttrees/Strong.bfig`. Each of these titans has a
node `Strong<Name>` for the moment Crash jumps on and jacks it. Its record
type, `0x602941B8`, is the hash (h × 31 + c, as everywhere in the engine)
of "MasterContentGrapple". The hashes of the other record and item names
were found by hashing every string in the executable:

| Hash | Name | What it is |
|------|------|------------|
| `0x04F3A980` | enterTracks | list run when the state starts |
| `0x27DE7629` | duringTracks | list run while it plays |
| `0x0A870F46` | exitTracks | list run when it ends |
| `0x73EE692F` | Grapple | item |
| `0x2B4155FA` | CharacterEffect | item: start and end frame, effect name, bone |
| `0x04C5D8EF` | Sound | item: a sound at a frame |

A list is a u32 kind, a u32 byte size (counted from the next word), an f32
item count, then the items one after another. A **Sound** item is:

- a u32 type;
- an f32 frame and an f32 end (-1);
- three strings, each a u32 length followed by the letters padded to
  4 bytes (for the jack sound: `ratcicle_jack_sfx`, `jacking_sfx`,
  `jacking_sfx`);
- four words: 0, a 0/1 flag, 20 (the default that the constructor
  sub_820FAED0 also writes) and 0.

At run time each item is a `CSoundTrack` (vtable `0x820286FC`). When the
state plays, a track makes a `CSoundAction` (vtable `0x82024DDC`), and that
action's slot 4, sub_820E24B0, starts the sound. The tracks of one list
sit 48 bytes apart in memory. +8 holds the frame × 16 as a u16, and
+16/+20/+24 hold name hashes (+24 = the item's second string).

### What is in Spike's list

These are the sound and effect items of each Strong titan's normal jack
(frames). The slow-motion "first time" jack is a child state with one
jack sound of its own (at 60 for Spike).

| Titan | Sounds | Effects start |
|-------|--------|---------------|
| Battler | whoosh 22, jack sound 38 | 54 |
| Phantom | whooshes 3 and 8, jack sound 15 | 36 |
| Ratcicle | whoosh 10, teleport 24, jack sound 43 | 43 |
| Shurtle | jack sound 30 | 44 |
| Sludge | whoosh 40, punch 42, jack sound 50 | 50 |
| **Spike** | whooshes 3 and 8, jack sound **10 and 30** | 54 |

Spike's list looks like a copy of the Phantom's: the same two whooshes at
frames 3 and 8, and a jack sound right after them. The effects were then
moved to frame 54 for Spike's longer animation, as in the Battler's, and a
second jack sound was added at 30 to match. The first one was never
removed. Spike in the Hero levels uses the same node, so it has the same
double.

### Seen in a running game

A new setting, `--debug_sound_track_trace`, logs every sound track start
with the frame and name hashes. To test it: spawn a knocked-out Spike with
the cheat menu, hit it once, then jack it. With the original data, four
tracks of the jack list start, 3.00, 8.00, 10.00 and 30.00, and the last
two are both `0x6C1651E9` (`jacking_sfx`). The starts are 0.67 s apart,
which is 20 frames at 30 fps.

### The fix

A data patch of `Strong.bfig` (data/data_patcher.h: the player's own file,
changed at run time) removes the frame-10 item from that list. The list's
byte size goes down by the item's 84 bytes and its count by one. Fight
tree records aren't size-prefixed, and nothing points at a record's
offset, so the rest of the file just moves up. The patch only acts on the
exact shape it expects: two jack sounds at frames 10 and 30, side by side,
in the list whose animation is `PTRN_spike_jack`. Otherwise it leaves the
file alone and logs a warning.

After the fix, the trace shows the jack list's sounds at 3, 8 and 30 for
both Spike and Spike in the Hero levels. Riding and attacking work as
before, with no errors. `fix_spike_jack_sound = false` brings back the
original's double sound.

## 2. A new hint line cuts off the one being spoken

Aku Aku's hints (the "tutorial" voice: his advice and the moves he
explains) come from level-script events. When a second hint is asked for
while a line is still being spoken (two hint spots close together, a hint
right after another voice line), the first line stops mid-sentence and the
new one starts. With subtitles on, the first line's text also stayed on
screen next to the new one, as if both were spoken.

### Who stops it

A new developer trace, `--debug_sound_stop_trace`
(`src/debug/sound_stop_trace.cpp`), logs every sound instance the game
starts (`sub_822DDA10`, the instance gets its clip) and every one set to
"stop" (`sub_822DDAB8` with state 2), each with the game's call stack. The
tutorial voice is started by the front end's sound player `sub_82261698`
(the one the menus use), called from `CActionTutorialMessage`'s Update
`sub_8229E838` (vtable `0x82040618`, slot 1). That Update first calls
`sub_822D71A0(sound manager, &name)`, which:

* walks every sound instance (the global list at `0x825A75A4`: a node at
  instance +8, the next node = the word at the node; the playing voice at
  instance +0x2C);
* follows each playing voice's buses (voice +108, first bus
  `sub_82333EF0`, next `sub_82333EF8`);
* fades out (`sub_822DD8F0`, 200 ms) every instance on the bus whose name
  hash (bus +16) equals the word at `0x825A7598`: the speech bus.

Then it plays its own line. The same stop runs before a villager's dialogue
(`CActionPlayVillagerDialog`, `sub_82297260`) and at a level change
(`sub_822D6188`, state 5). Aku Aku's in-game lines (`akuaku\ingameNN`)
are on the same bus: with a probe that tested the bus every sound update,
the bus was busy for 5.5 s around a 5.26 s tutorial line and 1.7 s around
a 1.40 s Aku Aku line, then free again.

### The fix

`CActionTutorialMessage`'s Update is called every frame until it answers
1 ("done"); 0 means "ask again next frame" (the original's own retry while
its sound can't be had). `src/game_bugs/speech_waits.cpp` wraps it: while
a voice still plays on the speech bus (the same walk and bus test as
`sub_822D71A0`, without the stop), it answers 0 without running the
original. The hint, and the script's events after it, wait; the line
starts when the bus is free, in full. A wait never lasts more than 12 s (a
looping sound on that bus would hold hints back forever); after that the
original runs as before. The villagers' dialogue is left alone: it answers
the player's own button press, and a delay there would feel like a missed
press.

Tested with the bus held "busy" for 3 s by a temporary switch: the hint
waited 3.0 s, then its line played whole (log "Speech: a hint line waits
for the voice still speaking" / "the hint line waited 3.0 s"), no errors.
A real overlap of two hints in play is still to be seen.
`fix_speech_cut_off = false` brings back the original cut.

## 3. Coco's wrench swings out of her hand

Coco on Wumpa Island (the villager by the big blue pipe) holds a wrench.
When Crash walks up and the talk prompt shows, she turns to him, and the
wrench leaves her hand: it turns about 100 degrees and ends up behind her
shoulder. Talking to her or walking away brings it back. The emulated
picture shows the same, at 30 fps too, and with every native replacement
of game code off: it is in the game.

![Coco near Crash, original vs fixed](../images/held-prop-coco-wrench.jpg)

### How the wrench is carried

The wrench is an actor of its own (model `npc_pr_cocoWrenchShape`, a
one-joint skeleton). Coco's actor lists a `CAccessoryBehaviour` (vtable
`0x8202B88C`, derived from `CAttacherBehaviour`). Its message handler
`sub_82126510` answers Coco's transform message (type 39): it takes the
world matrix of one joint of Coco's pose (joint index at accessory +44,
pose = `*(*(accessory +48))`), multiplies it by Coco's own matrix (z row
negated) and sends the result to the wrench (type 4, sub-type 2, placed by
`sub_82125610` -> `sub_82125960`, which writes the wrench's matrix).

The joint is 40, `Prop_Root`, a child of 31 `Wrist_R` in the skeleton
`cocovillager` (57 joints). A pose (`Pose@pure3d`): +0xC bits 21-31 =
joint count n, +0x1C = its data: n local rotations (16 bytes), n local
translations (12 bytes), then local and world matrices; the accessory reads
the world matrices at data + 92 n + 64 j.

### What changes near Crash

Read with the debug console, the wrench sits on `Prop_Root` in both states
(within a frame), and `Prop_Root` stays on the wrist. What changes is
`Prop_Root`'s local rotation:

| State | `Prop_Root` local rotation (x, y, z, w) |
|-------|------------------------------------------|
| idle (away) | (0.981, -0.017, 0.192, 0.034) |
| near Crash | (0.685, 0.230, 0.304, -0.621) |

The near value is the skeleton's rest pose for that joint (its matrix
matches the rest matrix in the skeleton's joint record). The wrist moves
only a little. The animation writer `sub_823A24F8` (r3 = the animation
driver, pose at +0x104; r7 = a channel table, 24 bytes per joint: +0
rotation channel, +4 translation channel, then scale) blends every joint
toward its channel's value, and a joint without a channel toward the rest
pose. Coco's "noticed you" animation has no `Prop_Root` channel (made
without the prop), so the wrench's joint is pulled back to rest.

`CHeadTrackingBehaviour` (vtable `0x8202E484`; two `JointPointingLayer`s
on joints 41 `Head_Tracking` and 13 `Spine_Tracking`) looked like the
cause at first, but both layers are off in this scene.

### The fix

`src/game_bugs/held_props.cpp`. The accessory handler is wrapped to note
which (pose, joint) carries a prop each time it runs (an entry not seen for
2 s is dropped). The animation writer is wrapped: for such a joint, an
animation with neither a rotation nor a translation channel leaves the
joint as it was (its local rotation and translation are saved before the
original runs and put back after). The prop keeps the last pose an
animation gave it, in the hand. Animations that key the joint (idle,
conversation) and joints without a prop behave as before.

Tested from the same spots with the fix on and off: near Crash,
`Prop_Root` keeps the idle value and the wrench stays upright in her hand,
from both sides; talking to her still starts the story scene; no errors.
`fix_held_props = false` brings back the original swing.

## 4. Buried mojo orbs blink when another one appears

At a dig spot (Ratcicle Kingdom, 257.55 30.2 -179.9; save on a Ratcicle,
off the titan, spin on the spot), the buried orbs show around the digger.
Right after a pickup, every orb in view turns pale in one frame and eases
back to full colour over about a third of a second. The Xbox 360 game does
it too: the emulated renderer shows the same, so does the 0.2.2 build with
every port fix off.

![A normal frame, the blink, and the same moment with the fix](../images/buried-orbs-blink-fixed.jpg)

### How buried objects are drawn

* Each zone keeps a list of buried objects at +0x7C. Each object has a fade
  at +0x178 and a fade speed at +0x17C (+3 or -3 per second). The step
  `sub_822F4908` fades an object in when a digger is within 5 units of it,
  and out otherwise.
* `sub_822F4D78` draws the list. For each object that is in view,
  `sub_822B7550` stores the object's fade in the context
  (`pddiBaseContext` v98 writes +364), draws the object (object +36, slot
  32), then puts the old fade back. An object with fade 0 is not drawn.
* The fade only reaches the GPU in the material's SET-UP (the pixel
  shader's fade constant; blending is switched on below 1).
  `xnContext::DrawPrimBuffer` skips that set-up when the same material is
  applied twice in a row (its key +12 against the global `0x824EE830`, in
  `0x8243C0D0` / `0x8243C198`). The floating buttons hit the same rule
  (findings/37 s.6).

### Why they blink

All the buried orbs share one material. A pickup dash brings the next orb
within the digger's reach: it starts fading in (0.05 a frame at 60 fps)
and is drawn before the others, so it sets the shared material up with its
own low fade. The orbs drawn after it skip the set-up and keep that fade.
All of them go pale at once and come back as the new orb fades in.

The draw list of a blink frame (the game slowed to a tenth with the
console's `cheat speed 0.1` right at the pickup) shows it: every orb draw
blended at a fade of 0.345, the fading-in one first. In a normal frame,
the same draws are unblended at a fade of 1. Freezing the game at the
pickup (`cheat freeze`) shows no blink, because the next orb never starts
to fade in.

### The fix

`src/game_bugs/mojo_glow.cpp` (setting `fix_buried_fade`, on by default).
`sub_822B7550` is wrapped. Before each buried object's draw (fade above 0),
the last-material key is set to -1, as the game's own reset does
(`0x8243C250`). Each orb then gets its own set-up and its own fade. This
costs a few dozen extra set-ups in a frame at most.

Tested with three pickups in a row at normal speed. A capture of every
frame counted the pink pixels: the blink (a dip below half, back within
about 13 frames) showed 3 times with the fix off and 0 times in two runs
with the fix on. The only short dips left are an orb passing behind Crash
during its pickup hop.

Still open: in about half of the runs, one orb near the bottom of the
picture vanishes completely for 5-6 frames and comes back, with the fix on
or off. It is not a faded buried draw (none is logged then). The culling at
the picture's edge is a suspect.

`--debug_mojo_glow_trace` logs what this hunt used: every faded buried
draw (object, fade, speed, position), the buried fade steps, the
underground slots, and the orbs' palette animation (ruled out: its time
only loops).

## 5. A Stinky's glass helmet breaks into triangle patches

The Stinky titans wear a big glass helmet. On enemy Stinkies and the
Stinkies in cutscenes, the glass shows uneven patches: lighter and darker
triangles, and the back of the dome smeared over the face inside. It is
most visible in cutscene close-ups. The Stinky a player rides has a clean
helmet. The emulated renderer shows the same, so it is in the original
game.

![The same frozen frame, without and with the fix](../images/stinky-helmet-depth-pass.jpg)

### How see-through character parts are drawn

* The helmet is a two-sided, alpha-blended mesh (972 indices, lit simple
  material) that also writes depth. Drawn in one pass, whether a pixel
  shows the dome's front, its back or both depends on the order of its
  triangles.
* See-through pieces wait in the `TranslucentTraversal` (vtable
  `0x8200D658`; entries added by slot 6 `sub_823AD538`). Each entry keeps
  the context's cull mode from the moment it was added (entry +92, top two
  bits, read through context slot 57) and a fade (+89, x 1/64).
* The traversal's draw (around `0x823AD370`) first draws an entry with
  colour writes off (context slot 58) when that cull mode is 3, or when its
  fade is between 0 and 1. That depth-only pass leaves the nearest surface
  in the depth buffer, and the real pass then shows only that surface: a
  clean dome.
* The character draw, `CCharacterObject` slot 6 (`sub_822AFE80`, vtable
  `0x82041734`), sets cull mode 3 around its pieces only when the
  character's float +5648 is not 0 (`0x822AFEB4`-`0x822AFF08`). The
  character render behaviour's Update (`sub_821858C0`, setter
  `sub_822AFC30`) writes that float from the behaviour's +228 / +236: the
  jacked look, 1 on a titan a player rides and 0 on enemies and cutscene
  actors.

So only a ridden titan's see-through parts get the depth-only pass.

### How it was found

A PDDI trace of one frame with two Stinkies: the ridden one's helmet was
drawn twice (colour writes off, then on), the enemy's once. The
translucent list's debug dump (`translucent_sort.cpp`, now also printing
+89 / +92 / +96) showed +92 = `C0000000` for the ridden helmet and 0 for
the enemy's. The only `SetCullMode(3)` calls came from `0x822AFF0C`.

### The fix

`src/game_bugs/glass_depth_pass.cpp` (setting `fix_glass_depth_pass`, on
by default): the midasm hook `CrashMomGlassDepthPass` at `0x822AFEE4`
clears r29 (the "blend is 0" flag) so every character's see-through pieces
get the depth-only pass, as a ridden titan's already do.

Tested with the game frozen and the free camera placed in front of an
enemy Stinky (`cheat freecam_face last <distance> <height> <look height>`,
new for close-ups): the setting switched live, the dome turns from patches
into one smooth surface (2,876 pixels differ at the closest angle). On
Wumpa Island (Crash, Coco, the island) the setting changes nothing: two
photos with the same setting differ in the same moving leaves.

## 6. "Super Crash": Crash on foot breaks titan-only objects

Some objects are meant to break only under a titan's attacks: the stone
slabs and ice formations on the way to and inside the Ratcicle Kingdom, the
big Wumpa plants once they are depleted. Now and then Crash on foot
cracked or broke one anyway. It looked random. There are two separate
ways in, both in the original game's code and data.

![Original vs fixed: a stone slab after a respawn](../images/super-crash-stone-slab.jpg)

### How breakables are protected

A breakable prop (script class `Breakable`, vtable `0x820348EC`) has a
STATE PROP (+184: idle, breaking stages, broken) and a damageable (+180)
with one hitpoint. Each state in the data lists its protection, which
`sub_82195AE0` copies into the damageable:

* strength needed to HIT (+0x78 / +0x7C by side): a weaker hit is refused,
* strengths above which the hit ranks as "destroy" and lesser levels
  (+200 / +204 / +208, ranked by `sub_82134758`),
* moves that always work (+0x80..), a category mask (+0xA0).

The hit handler `sub_82132FF8` asks the check `sub_821347B8` first and only
takes the hitpoint when it says "counts"; then the state moves on (a
crack, a stage, the rubble). Across every breakable seen in test logs the
thresholds are only 0, 4, 15, 50 and 100. **15 is the titan class**: the
lightest titan hit is 20, while Crash's own moves hit with 2 (punch), 4, 5
(heavy), 6 (head spin) and 10 (charged heavy).

`sub_82195AE0` has two callers: slot 21 `sub_821959F0`, the prop's update,
which applies when the current state differs from the last applied one
(+176), and slot 10 `sub_82195C98`, "switched on".

### Way 1: a respawn while the object's area sleeps

When Crash goes far enough away, the zone streamer (`sub_822E64E8` ->
`sub_822E7460` -> `sub_822EFAC8`) switches the area's props off and the
state prop lets go of its state (+184 -> +0x50 becomes 0; found with the
console's write watch). A player reset (a death, a fall, a respawn:
`sub_82297928`) switches on every breakable of the level through slot 10.
For a sleeping prop the apply finds no state ("Can't get state"), so every
key reads as missing: strength needed 0. Back in that area, the prop gets
its state again, but it is the same state as the one applied before
(+176), so slot 21 sees no change and never applies the real numbers.
Until something gets a hit through, anyone can break it.

Reproduced on the path to the Ratcicle Kingdom: a stone slab needing 15
(at x -330) was protected at load; Crash fell off far to the east and
respawned; the slab's protection read 0; one punch of strength 2 counted
and broke it (picture, left).

**Fix** (`fix_breakable_protection`, `game_bugs/breakable_protection.cpp`):
slot 10 is wrapped; a prop it leaves without a state is remembered, and
just before its next hit check, once its state is back, the real
protection is applied the way slot 21 would. Same sequence with the fix:
"got its protection back before a hit", every punch refused (picture,
right).

### Way 2: the counter attack is stronger than the titan class

Attacks are named by hashes (h x 31 + c) of strings in
`fighttrees/Crash.bfig`. The hit of strength 17 in play logs is
`Crash_CounterAttack`: the dodge plus heavy attack against a titan's
wind-up (the red-star Y prompt). Strength 10 is `Crash_ChargedHeavy`, 5
`Crash_NormalHeavy`, 6 `HeadSpinAttack`. 17 beats 15, and titans fight
right beside the ice formations: a counter that sweeps one cracks it a
stage (it also outranks a "destroy 15" Wumpa plant).

Reproduced in the Ratcicle Kingdom courtyard: a hostile Ratcicle beside an
intact ice formation, dodge and heavy attack until a counter reaches the
formation. To keep the titan's own blows off it, the formation's category
mask was held at the counter's category (3) during the test. Result:
"str 17.00 ... needs 15.00 COUNTS", the formation jumped to its next
stage. Twice out of two runs.

**Fix** (`fix_titan_only_strength`, same file): around each hit message on
a breakable prop, when the hitter is a player's own character (Crash or
Coco, not their titan; a projectile counts as its owner's), the hit
record's strengths (+0x38 and the alternative +0x5C) are held at 14.99 and
put back afterwards (the same record reaches other targets). Every
on-foot move still beats thresholds 0 and 4; only the titan class is out
of reach. Enemies are untouched, so the counter still breaks their guards.
Same runs with the fix: "str 14.99 ... refused", the formation stays, log
line "Game bugs: player 1's hit of strength 17.00 on breakable ... held at
14.99". Twice out of two runs.

### Tools

`--debug_damage_trace` logs every hit check (hitter, strength, threshold,
verdict), every hitpoint change and every protection apply (state, entity,
caller). The console `goto` now also hands the moved body to the game's
zone manager (`sub_822E6C90`), so a long jump no longer leaves Crash frozen
in the zone he left.

## 7. Buried mojo picked up through the floor

A pickup is taken by whoever's collector touches it (`CCollectableBehaviour` slot 5,
`sub_82131088`, message 9 kind 4). Nothing asks whether the ground is in between, so an orb just
under the grass is taken by a titan standing on it.

**First fix, too eager** (`src/game_bugs/buried_pickups.cpp`, `fix_buried_pickups`; replaced, see below): a pickup below the player's feet
with scenery straight above it, up to his chest, is not for him unless he is digging. Tested: an orb
0.44 units under the grass is refused, orbs on the grass and orbs found while digging are collected as
before. The area's list of things drawn for diggers (zone `+0x7C`) is no test for "buried": mojo on the
grass is in it too.

### 7.1 The shoes nobody could pick up

That rule ("a floor at least 0.2 above it") refused things in plain view. A playtest: the
shoes (`c_freeJack`) couldn't be taken by walking into them while the free camera was on, but could after
switching it off. The log had the refusal 6 seconds before the switch. The camera has no part
in it: with the original camera the mouse cursor's pull is on, which the rule doesn't ask. Walked into from
all sides: refused with either camera, taken at once with the rule off.

| Pickup | Under the floor | |
|---|---|---|
| the shoes on a slope | 0.24 | their point is at their soles |
| a row of mojo along a slide | 1.5 to 1.7 | it hangs on the outside of the slide's wall |
| an orb put under the grass | 0.54 | really buried |

**Now** a pickup is buried when the floor above it is deeper than it is tall (0.4 for an orb, 1.5 for a
thing that stands) and there is no open way to it from any of 8 sides. The first two are
collected, the third is refused. `--debug_pickup_trace` logs every pickup's states.
