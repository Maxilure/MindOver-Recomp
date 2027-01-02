# 78. The free camera: a player turns their own view

The original camera follows by itself and can't be turned. Options ->
Gameplay -> Camera offers a second one: it circles the player, turned with
the right stick or the mouse. The right stick's click (C on a keyboard)
switches between the two while playing, for that player only, as long as the
option is on Free Camera; with Original it does nothing. Off by default.

Code: `src/players/free_look.*` (the camera), `src/native/seen_scenery.*`
(rays against what is drawn), `split_screen.cpp` "THE FREE CAMERA'S PLACE"
(where it goes in). Not the cheat menu's free camera
([27](27-cheat-menu.md) section 5), which leaves the player behind.

## 1. Who has it when

| Picture | Free camera |
|---|---|
| One player; online (each PC shows its own player); each split-screen view | the player's choice |
| Two or more players in one shared picture | never: the co-op camera ([28](28-coop-camera.md)). The choice is kept and works again when the picture is theirs |
| A mask in split screen | sees its carrier's view, free or not, and goes on from it when stepping out |
| A mask online | their own: they turn it round their carrier |
| Digging | the original (the free one would be in the ground) |
| Crash's house | theirs, turning only so far to the sides (section 4) |
| Cutscenes, scripted shots | theirs; the free camera starts anew after the cut |

The Options rows grey out in these cases, say why, and follow the situation
while the menu is open.

## 2. Where it goes in

The original volume camera keeps running untouched; its result goes through
`free_look::Drive` and back into the final matrix (+0x1C) and the lens, and is
taken out again before the next run, as for the shared co-op camera
([28](28-coop-camera.md) section 15). Everything that reads the game camera
(stick directions, wall climbing, aiming, what other PCs are told) follows.

A view is kept as numbers around the player: yaw, pitch, distance, shift, lens.
Switching on writes the original's view in these numbers, so not one pixel
moves; switching off glides along an arc around the player, not through them.

**A flick is not a cut.** `sub_822718E8` compares the camera's forward with the
frame before: turned more than 20 degrees (cosine 0.9397) it keeps the
stick's old meaning until the stick moves, so a scene cut doesn't turn the
player round. A fast mouse does that in one frame. While a player steers, the
hook at `0x8227192C` hands in the old forward.

**The right stick is a spin detector too** (`sub_8221E1C8`): while it turns
the camera, the game doesn't get it.

## 3. What makes it feel right

* It looks at the chest, built on the original camera's own point (+0xE4),
  which holds its height through a jump.
* Round dead zone, a curve, a short run-up. All springs are exact for any
  frame rate: the same input at 30 and 180 fps ends within two units.
* Scenery: five rays to a small frame round the eye; in at once, out slowly.
* Back to a wall: under 3 units it rises and looks over the player's head, and
  stays there. The first version kept the asked-for tilt underneath and swung
  back to it by itself once there was room, even to where the player had only
  pushed against the block. Now a push into a block does nothing.
* A wide lens from close by: 80 degrees at 9.5 units, where the original has 64
  at 12 to 20. From far through a narrow lens, near and far lie flat on top of each
  other. Options: Field of View, 64 to 110; split screen's wider lens comes on top.
* While running and not steering (controllers), it turns along by how
  sideways the run is; running at the camera never swings it round.
* With the mouse the pointer is locked and the Wii cursor (and its mojo pull)
  is off; every menu has both as before. A mask's or titan's reticle keeps
  the mouse.

**Scenery without collision.** The level's collision covers what a player can
reach. Pipes, rocks and cliffs behind that have none, since the original camera
never goes there: at one spot in the junkyard area (name TBD) the player was
hidden in 4 of 8 directions. `seen_scenery` keeps the triangles of every opaque
level mesh the recorder sees and answers rays from a tree of boxes. A hit counts when it
hides the middle and two corners, so poles don't pull the camera in.
Trap: the "world" matrix in the vertex constants is worked out anew every
frame and differs in its last digits; compared exactly, every rock "moved".
Cost: about 3 % of the main thread for the whole camera.

**Props don't push the camera and don't hide the player.** Only the level's own
drawn surface stops it. The collision ray also meets props' shapes and
invisible walls: a hit where nothing of the level is drawn is passed through,
if the ground there has been drawn at all.

| Drawn thing | How it is told apart | In the way |
|---|---|---|
| The level | its matrix is the identity (some levels are shifted in height) | stops the camera |
| Prop: crates, totems, doors | placed by a matrix of its own; or a piece of the level under 8 units | a soft round hole about the player, dithered; the rest stays solid; its glow dimmed |
| Bending prop: the big plants | drawn like a character, simple material | the same |
| Leaves | cut-out or blended sheets of the level, many bushes in one | the same |
| Floors: dig spots, mounds, patches of ground | over half of the surface lies level (a crate: a third) | never open; stop the camera like the ground |
| Platforms: lifts, rafts, balancing slabs, icebergs, rolling wheels | a floor that has moved or tilted since it was last drawn, or hangs with nothing of the level within 1.5 units below it (up to 9 units half across) | as a prop: a hole, never pushes the camera, also seen from below |
| Pickups, painted-on circles | under 0.9 units half across; blended | left alone |
| The sky | a 250-unit prop at the camera | left alone (over 40 units) |

The first version made the whole prop see-through when any part of the player
was covered, and looked odd near every crate. Now four points on the player
(head, chest, hips, knees) are tested exactly; the hole opens when things in
the way hide two of them together, after 0.1 s, over 0.35 s, and closes over
0.45 s. It belongs to the free camera: it closes while the picture glides back
to the original one, and cutscenes have none.

Dithering (`shaders/see_through.glsl`, a fixed 4 x 4 pattern) instead of
blending keeps the drawing order and the depth buffer right. In split screen
each view has its own: a crate is solid for the partner it isn't in front of.

### 3.1 Second round: arriving, held sticks, small moves

**Arriving.** The camera used to copy the original's direction on the first
frame of a new place. After a level change the original starts at yaw -132 and
settles at 179 a few frames later: the free camera kept the first one. Now the
original's whole view is shown, untouched, after every level change, loading
picture, teleport, respawn and cutscene, until the player walks 1.5 units or
turns the camera. The free camera takes over from exactly that picture.

**The stick that stayed in the old direction.** After a teleport the game walks
the player the way the door faces and remembers the camera's forward of that
moment (`sub_822718E8`, controller +520 bit 0x80 and +464), until the stick
moves by a tenth. A key held down never does. Forward held through a teleport,
then the camera turned: the player ran 60 to 100 degrees off the view; now 0.
The hold ends when the player turns the camera (message 39 kind 1, the game's own
way to take the "just moved" mark off). Ledges ask the same function.

**Climbing walls** take the camera's right as "sideways" and let only the part
along the wall through: 2.6 units in 1.2 s from an angle, 5.7 from the front. The
push is now laid along the wall at full size (`AlongTheWall`, wall_climb.cpp).

**Small moves softly, big ones at once.** The spring's time depends on how far it
is behind: a few tenths of a unit take the slow time of the Camera Smoothing
setting, a unit or more the quick one. Shot up faster than any jump, the held
jump height gives way at once.

**Flicker.** Two causes, both measured frame by frame: a rock's edge crossing the
line of sight for 4 frames pulled the camera from 9.4 to 4.2 units (a sudden
blockage must now last 0.14 s, 0.03 s while the player steers); and landing on
a ledge put the ledge between body and point, which hopped the picture by 2
units in one frame (now eased).

**Settings per player:** mouse and controller sensitivity (1 to 10 each) and Camera
Smoothing (Off, Low, Normal, High). Smoothing spreads a mouse movement over some
hundredths of a second and loses none of it: Off and High end at the same angle.

## 4. Rooms built like a stage

Crash's house has no fourth wall: turned round, the camera shows the sky behind the
room. Its only camera volume has the same nearest and farthest distance, 6
units. "The same" alone is not the test: 9 to 17 % of the volumes in four
outdoor levels have that too, at 12 units and more. The rule is "the same and under 9".

At first the original camera stayed in such a room. Now the free camera works there, with
rules of its own (`free_look.cpp` A STAGE ROOM): it turns 50 degrees to either side of the
original's direction, slowing down over the last 22; tilts from -6 to 42 degrees; never rises
by itself (let loose, it climbed to the ceiling and showed the room's edges); has the
original's lens and distance. Furniture more than 2.6 units away stops it (the stove), what
stands right beside the player is looked through (the chest), and a turn that leaves less
than 2.4 units of room isn't taken. At the ends of the turn a strip of sky shows where the
room has no wall.

## 4b. Aiming

The game aims with the LEFT stick, so on a controller aiming and turning the camera never
meet. The mouse did both: while a reticle was on it moved that and the camera stood still, so
TK holding guard could only aim at what was in the picture already. Now the mouse goes on
turning the camera and the reticle stands still in the picture, in the middle and a little over
the player (0.5 / 0.35): he aims where he looks (`AimsByLooking`). Measured: the game's own aim line
keeps the camera's direction to a tenth of a degree, 8 degrees over its middle, all the way round.

A mask in split screen is shown its carrier's view and can't turn it: their mouse or stick
moves the reticle over that view, and the aim line starts at the carrier's camera. Online a mask
has a camera of its own and aims like TK (not run again since this change).

## 5. Tested

Split screen with four players (free, free, original, free): each turns their own view only;
switched off in play, the picture glides into the shared co-op camera and the sticks turn nothing;
switched on again, each starts from the original's view and has their own again; one stick click
changes one player; a partner unplugged and dropped out; a mask through both switches.

Before that:

Solo on foot and on a titan, a climbing wall, falls, a death, a cutscene, a level
change, digging; a partner joining, unplugged and dropping out; split screen
with different choices, masks and a death; a crate, a save totem, a plant and a
bush in the way; two copies online (before the props and the lens) with the guest
as a mask and one copy killed. Not tested: a real mouse and controller (the
movement was fed in), boss fights, three and four views, a real springboard
(the launch speed was written into the body), moving while hanging from a ledge.
