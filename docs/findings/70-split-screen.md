# 70. Split screen: the world drawn once per player (prototype)

**Question:** can local co-op give every player their own view of the world
(halves for 2 players, quarters for 3-4) instead of one shared camera, with
the HUD and the menus drawn once over the whole screen?

**Answer so far: yes.** The game draws its world in one method, and calling
that method once per player, with a camera per player, works. The native
renderer saves each finished view and puts them side by side before the HUD
is drawn. Prototype state: flag `split_screen` (off by default, native
renderer only); each player has the game's own one-player camera (s.6).

Code: `src/players/split_screen.*` (game side), `native/frame.h`
`ViewCommand`, `native/recorder.cpp` `MarkView`, `native/render_targets.cpp`
`SaveView` / `ComposeViews`.

## 1. Where the world is drawn

A PDDI frame trace (findings/08 tracer, an old hub frame) shows, after
`xnContext::BeginFrame` (called from `0x8238AAB4`), the camera's set-up from
`0x822B3A58` / `0x822B3F18` and then the whole scene. The function around
those calls is **`sub_822B37D0` = `CRenderManager` vtable `0x8204195C`
slot 10** (`tools/rtti_vtables.py`). Read with Ghidra:

* `r3` = the render manager, `f1` = the frame's time step. `+0x230 += f1`;
  nothing is drawn until it reaches 0.5 (a warm-up after a level starts).
* The camera is `*(this + 0x1BC)`, a Pure3D `VectorCamera` (vtable
  `0x8200BE84`; position / direction / up at +216 / +228 / +240, matrices
  rebuilt when byte +208 is 0, see findings/27). Near 0.5, far 1000;
  `sub_822B3ED8` sets it up.
* Then the scene: reflection pass, shadows, world, characters, water,
  particles, then `sub_82431600` = **the end of the scene**: resolve the
  depth, **end tiling** (D3D `sub_82319860`, flags `0x300`), switch to the
  post-effects surface (xnContext +0x4A4 colour / +0x4A8 depth, +0x4AD = 1),
  clear it. Then the post effects (depth of field...).
* `f1` also steps animated parts (`sub_822C2720(f1, ...)`,
  `sub_822B4568(f1, ...)` and others): a second call with the same step would
  animate them twice.
* The HUD and the menus are drawn after this method returns, into the same
  post surface; `EndFrame` resolves it to the frontbuffer.

## 2. Drawing it twice

`sub_822B37D0` is replaced by a wrapper that calls the original once per
player:

1. The camera's position is set for that player and byte +208 cleared (the
   camera's getters rebuild its matrices from the new position). The free
   camera's rebuild wrapper leaves extra views alone
   (`split_screen::DrawingExtraView`).
2. **Before every view but the first, the scene is started again.** The first
   try crashed in the second view's end of scene (`sub_82319860` read
   address 0x24: tiling ended twice, never started again). The scene start of
   `BeginFrame` (`sub_82431470`) is now repeated between views: the scene
   render target + depth (`sub_824334A8` on the display), the per-scene state
   reset (`sub_8243E0D8`), **begin tiling** (`sub_823193D0`, 3 strips,
   rectangles at xnContext +0x454), the viewport (+0x194), `sub_823131D0`
   and `sub_8230C010` on the device, and BeginFrame's four flag bytes (+0x4AC,
   +0x4AD, +0x4AE = 0, +0x4BC = 1). Left out: BeginFrame's swap / frame
   counter part and its `+300 ^= 1` (once per frame). These calls go through
   the `sub_X` symbols, so the PDDI intercepts and the recorder see them like
   BeginFrame's own.
3. Extra views get `f1 = 0` (nothing animates twice).
4. After each view the recorder adds a **view command** (`frame.h`
   `ViewCommand`): "save the bound colour surface" (the post surface with the
   finished picture), and after the last view "compose them all on it".
5. The game's camera is put back afterwards.

## 3. Composing the views (native renderer)

* `SaveView` copies the whole surface into an image of our own per view.
* `ComposeViews`, 2 views: each half of the screen gets the **middle half of
  its own 16:9 picture** (x from w/4 to 3w/4, full height): cropped, not
  squeezed, so each player sees a narrower view at the same height.
* 3-4 views: quarters, each whole picture shrunk to half size (a filtered
  blit; needs a 1x surface: the post surface is 1x). With 3 views the third
  sits CENTRED at the bottom (black on both sides) instead of leaving a
  whole empty quarter. The layout is one function shared by the renderer
  and the HUD (`split_screen::ViewArea`).
* The HUD is then drawn by the game over the composed picture, as usual.

## 3b. Each player's HUD in their own view

The HUD Size setting (findings/53) already draws each player's corner pieces
(portrait, health, mojo count, combo meter, counter prompt, their texts)
through one extra matrix: shrunk toward that player's screen corner. In split
screen `hud_scale::CornerMove` adds the view: shrink by HUD Size x the view's
share (`split_screen::HudScaleFor`: 90 % in a side-by-side half, which is
still full height; 70 % in a quarter or a top / bottom band; at first 70 % /
50 %, which with the default HUD Size of 80 % left a quarter's portrait about
30 pixels tall at 720p; the four-player "at most 80 %" ceiling of HUD Size is
not applied in split screen, since each player has a view of their own), then move the screen corner onto the same corner
of the player's view (`x' = S (x - a) + b`, a = screen corner, b = view
corner, in the 2D stack's output space). Player 3's corner (bottom left)
lands at the bottom left of the centred bottom view. The views of this frame
are set by the world draw (`split_screen::ViewOfPlayer`), which comes before
the HUD in every frame. The collectable counter shares player 2's corner and
moves with player 2's view; the message bar, hints and menus stay full
screen.

## 4. First results (Wumpa Island, fake controllers)

* 2 players, co-op camera off (the game's camera follows player 1): left
  half = player 1, right half = player 2, both followed while 28 units
  apart; player 2's half shows the enemies near them. Characters far from
  the game's real camera are still drawn: the draw lists are built inside the
  render method, per view.
* 3 players: quarters, player 3 bottom left with their HUD in that corner.
* With the co-op camera ON the shifted cameras missed the players once they
  spread (the co-op camera zooms out and the shift then aims past them): a
  camera per player has to be the game's own camera logic, not a shift.
* Cost: about 3-4 ms of the main thread per extra view (game time per frame
  ~4 ms with one view, 12-13 ms with three), so 60 fps stays in reach.

## 6. A real camera per player

The gameplay camera is the volume camera, `CCameraVolumeBehaviour` (vtable
`0x8202998C`, Update = slot 4 `sub_82106C38`), driven by
`CCameraBehaviourController` (slot 4 `sub_82104B70`). A live dump (Wumpa
Island, flag `debug_split_camera_probe` of the time) showed:

* the object is 0x1FC bytes (heap chunk word `0x201` before it);
* its matrix at +0x1C (rows right, up, forward, position) is EXACTLY the
  render camera's up / direction / position (checked every 2 s for 6 s);
* its only pointers are two lists, +0xC4..+0xCC (the interest records, 36
  bytes each, in an allocation right after the object) and +0xD4..+0xDC, and
  the focus list from +0x1EC. The rest is numbers: the target +0xE4, the
  volume +0x108, the zoom +0x128, the camera and look-at points +0x5C /
  +0x68, their smoothing, the volume blend at +0x17C, the shake at +0x1B4.

So a player's camera = bytes +0x1C..+0xC4 and +0xE0..+0x1EC plus the
contents of the interest records. The volume camera's Update is wrapped: in
split screen it runs once per player per frame, each time with that player's
saved state swapped in (a new camera starts from the shared one) and saved
again after; the matrix gives the player's view. The first view's player
runs LAST, so the live object, which the rest of the game reads (aiming,
markers, what the stick's directions mean, the zones near the camera), is
that player's camera, as in one-player play.

During player P's run every PLAYER interest answers P's own point
(`sub_82105538`, `coop_camera.cpp`): P's record keeps the original's answer
(its jump hold), the other players' answer P's last point. The game then
sees one player: target = P, spread 0 = the one-player zoom, the volume
picked around P. The co-op camera's own work (centre, fit, field of view)
stands aside while split screen is on (`split_screen::Active`).

Checked with `debug_split_camera_trace` (every camera, every frame):
player 1 standing, player 2 walking off and jumping, 435 frames each: no
back-and-forth (0 reversals above 0.01 units), the largest steps = player
2's camera following them down from the mask to the ground after joining.
Photos: each half follows its player with the game's angle for that spot;
save 10 (player 1 on a Ratcicle) with 3 players: the titan's farther camera
for player 1, players 2 and 3 their own.

## 7. Masks

The first version kept everybody on foot (each player has a view of their
own, so nobody has to ride a partner): B on foot was refused and a player who
became a mask any other way was taken out of it after 0.4 s. Playtesting
asked for the original's masks back, so split screen now leaves them alone: a
join arrives as a mask, B on foot rides a partner, B on the mask comes out.
The co-op state per player, for reference: `0x8259B11C` 0 not joined, 1 a
mask, 2 on foot, 3 turning into a mask; sub-state `0x824F3C38` 9 nothing
pending, 4 forced out of the mask.

What stays different is **"off screen"** (s.10).

## 8. Cutscenes, partner arrows, the Options row

* **Cutscenes and camera shots are full screen**: split screen is off while
  the front end is in one of its cinematic states (Frontend.bfig node 517
  and everything under it, 518-729: the per-level nis_* / cam_* states).
  Tested with N. Gin's lab cutscene (save 5, player 2 joined): split while
  walking up, the cutscene's own shots full screen, split again after.
* **Off when the port's renderer isn't recording** the frame
  (`native::recorder::Recording`): the views are put together there.
* **The partner tags and arrows** (`CPlayerIdentifierArrow`, draw
  `sub_8226D358`) are not drawn while views are split: they are placed for
  one full-screen view.
* **Options -> Gameplay -> Co-op -> Split Screen** (Off / On), flag
  `split_screen` (now on/off), greyed out unless the port's renderer draws the
  picture.

## 9. Far players died: the zone streaming

**Seen:** a player who walked far enough from player 1 died on the spot (no
fall, no hit, no hitpoints lost), a little past some distance.

**Cause** (debug console `who` on the game object's alive bytes +36..+39 ->
the death message came from `CPhysicsBehaviour`'s Update `sub_8217D0A0`
+0x3B4; read with Ghidra): every physics step looks up the zone at the
body's new position (`sub_822E6AA0`). No zone, or a zone that is not loaded
(zone +0x254 != 2): the body is put back and stopped, and, **unless it is the
camera's focus player** (game +0x28), it gets a death message (kind 1, the
same one kill volumes send, `CDeathTriggerVolumeBehaviour` slot 19). The
focus player just waits for the zone (zone manager +0x34 = 1).

The zone manager (`*(0x8259B190) + 100`) streams the level around ONE zone,
+0x28 = the focus player's: `sub_822E7298` (r3 manager, r4 that zone) builds
the wanted set +0x6C = that zone + its neighbours (zone +0x198, sorted;
`sub_822E57D0` = sorted union), then common = old (+0x68) AND wanted -> +0x58
(`sub_822E5750`), unload = old - common -> +0x48, load = wanted - common ->
+0x38 (`sub_822E5688`, a - b). The idle state runs it every frame and starts
loading when the load list is not empty; the writer of zone +0x254 is
`sub_822F3078`, from the unload step `sub_822E7460` and the load step
`sub_822EFB80` (`who` on a zone's +0x254 while player 1 walked away).

With one shared camera a partner never gets past the focus player's
neighbours. With a view each they do: player 1 walked into the next zone
(Ratcicle Kingdom, from the save's start toward (323, 40, -201)), and one
zone next to the start was unloaded; a partner standing in it dies on their
next step.

**Fix** (`split_screen.cpp`, "FAR PLAYERS DIED"), while split screen is on in
a level (cutscenes included):

1. `sub_822E7298` wrapped: after the original, every player's zone and its
   neighbours (what the original keeps around the focus player, once per
   player) are merged into the wanted set with the game's own sorted union,
   and the three set operations run again. The five lists hold 10 zones;
   they first get bigger arrays (the level's zone count) from the game's
   `new`, in their own heap. That heap is the PERMANENT one, and `new`
   asserts there once a level is running (byMemory.cpp: "( allocator !=
   GAME_ALLOCATOR_PERMANENT ) || s_LevelHeapAllocated == false"; the assert
   is a DbgBreakPoint = the game ended), so the flag byte 0x8259B182 is
   lifted for those calls only (made once: the lists keep their size).
   Logged: "zones kept loaded around every player: 7 wanted, 1 to load".
2. Safety net, midasm `CrashMomSplitFarStep` at `0x8217D404` (the focus
   comparison): a player's body stepping into a zone that is not loaded yet
   is put back like the focus player, without the death message. A position
   in no zone at all still kills (that path skips the comparison).

**Tried and dropped: the whole level loaded.** Ratcicle Kingdom (16 zones)
fit; Wumpa Island (26 zones) crashed while the last 8 loaded, in the texture
loader (`sub_82305140` reading 0x20 after a failed allocation): the level is
streamed because it does not fit at once.

Checked (Ratcicle Kingdom, save 10): with player 1 walked into the next zone,
the zone next to player 2 that unloaded before stays loaded; Wumpa Island
with split screen, Quit -> Load Game into another level: 0 errors. Not yet
seen in real play: the far edge where the death happened.

**Not this:** the kill volume of the ice pit near the start of that save
(around (255, 16, -115)). Falling in kills in one-player play too.

## 10. One camera's questions, asked per player

Some game code asks THE game camera a question that is really about one
player. With a view per player the game camera is the first view's player's
camera, so every other player got player 1's answer.

**The stick.** Every "which way does the player push?" goes through the input
controller's `sub_82271E38`, which turns the stick by the game camera's
forward on the ground (the same three places the online branch found,
findings/68 s.6f): the forward stored at r1+88/+96 (`0x82271F58`), the copy
the "keep the stick steady through a camera cut" logic compares with
(`sub_822718E8`, `0x8227192C`), and the direction sector the fight trees use
for attacks (`sub_8221DD70`, `0x8221DE00`). Seen: with player 1's camera
looking from the side, player 2 pushing up walked sideways in their own view.
In split screen each of the three gets the forward of the camera of the
controller's player (root controller = the front end's controller number of
the player, `sub_82266130`, in the input manager's list; a child controller
walks up its parents at +36). A controller holding an old forward (+520 bit
0x80) keeps it. Checked: player 2's camera 13 degrees from player 1's, stick
right = a move within 2 degrees of player 2's camera's right.

**"Off screen".** `sub_82235978` (the co-op "is this player off screen") and
the fight-tree condition `sub_821BA090` test a position against the game
camera. In split screen both answer "on screen" for players' bodies. Besides
the catch-up (B released off screen = forced into a mask), Crash's compiled
death states ask it (`sub_821ABF28` -> `sub_821ABF70` / `sub_821ABFB8`:
branch 996 on screen, 997 off screen): a player who died off screen skipped
the "Please Wait" countdown and came straight back as a mask. In split screen
everybody is in their own view, so a far death now counts down like a near
one. These answers follow "split screen is on in this level"
(`split_screen::On`), not "two views this frame": at the moment of death the
dying player has no view any more, and the first try (tied to the view
count) still skipped the countdown. Checked: player 2 killed 19 and 145
units from player 1 = "Please Wait 5 ... 1", then "Join Game". Without split
screen the original's rule stays.

**Which zones are drawn.** Seen: player 1 at the courtyard gate, player 2
out on the frozen lake: player 2's view showed a flat water lake, a floating
piece of ice shelf and a big dark box where the castle stands; with player 1
nearby the SAME camera (identical to the last digit in the trace) showed the
real snow path and castle. The world draw (`sub_822B37D0` -> `sub_822B2B60`
-> `sub_822B2E00`) clears bit 0x40 of zone byte +0x2A8 on every zone, then
keeps the loaded zones (+0x254 == 2) visible from ONE zone, `sub_822B1EA0`
(that zone itself or one in its visible list +0x1B8..+0x1BC), draws them with
the view's frustum (`sub_822F2498`) and sets the bit (`sub_822F2A68`). That
one zone is `sub_822E7A70` = the zone of the game's focus player's body
(game object +40, players 1-2; else the zone manager's +0x28). From the
courtyard, player 2's lake zone is not in the list, so player 2 saw only the
level's simple stand-ins of that area. Found with the debug console: `snap`
of player 2's zone, the zone manager and the render manager, then player 1
died far away (the focus moved to player 2 and the picture turned right),
`diff` (player 2's zone +0x2A8 gained the bit; render manager +0x204 and zone
+4 changed too, but swapping those around the draw changed nothing), `who` on
the byte (the two writers above, both inside the draw), then Ghidra. In
split screen `sub_822E7A70` answers the view's player's zone while that view
is drawn.

**The distance fades.** Once a frame, inside the world draw,
`sub_822B4B08` walks the zones with one point, the render manager's camera
position, and per zone fades objects in and out by their distance to it:
`sub_822F4268` (zone +184 objects, pairs at zone +200; findings/60 s.15),
`sub_822F4CE0` (lists +0x4C / +0x5C / +0x6C, pair at object +0x170; list
+0x7C, pair at +0x178) and `sub_822F4698` (point remembered at zone +0xAC;
a move over 5 units snaps every fade to its end). Only the first view's
camera moved the fades (the other views run with a time step of 0). In split
screen the step runs once per view camera from the same starting pairs, with
each view's own remembered point (a snap only when that camera jumps), and
every pair keeps its most-shown result: an object near any player's camera is
shown. Log line "distance fades run per view".

**The lens.** Camera volumes carry their own field of view (volume record
+0x18C: 60 degrees in most, 50 or 55 in 7 of Ratcicle Kingdom's 115). The
world draw sets the camera's field of view (+16/+20, `sub_82381E78` via
`sub_82381B38`) from one settings object, `sub_822B3ED8(settings +4, +0xC)`
inside Render, settings = `sub_822C8358()` + 16. Every view drew with the
lens of the last camera run, so when one player walked into a volume with
another lens, the other player's view zoomed in or out at once ("the camera
changes when they cross areas"). Found with `who` on the VectorCamera's +16
and +20 (rewritten every frame inside Render), then Ghidra of Render. The two
words are now saved after each player's camera run and put in for that
player's view. Checked: player 1 at the courtyard start (volume 8, 50
degrees) and player 2 at the gate (volume 27, 55 degrees) draw with their own.
Camera POSITIONS were never the cause: per-frame traces across zone
crossings at 30 and 180 fps show no jumps and the fallback camera never used.

## 11. Floating buttons and sounds per player

**Floating buttons.** The coin over something usable (`CIconBehaviour`,
vtable `0x8203248C`) is rebuilt every frame by its update (`sub_82178ED8`,
f1 = time step): its matrix at icon +0x20 (the drawable +0x74 is tied to it,
`sub_822B6AF0(drawable, icon + 0x20)`) FACES THE GAME CAMERA'S DIRECTION
(`*(*(*(0x8259B190)+76)+444)+228`, read at 0x82178FF0..0x8217900C) with a
wobble (+0x6C += 3 x step). So in other players' views it showed edge-on,
both faces offset, and moved whenever player 1's camera moved. Which coins it
shows is decided at each draw by the port (`input/prompt_icons.cpp`
WorldButtonSwap: every player who may use it, side by side, findings/37 s.6),
so every view also showed every player's coin. In split screen:
* before each view is drawn, every shown icon's update runs again with a
  time step of 0 while the game camera holds that view's camera (the coin
  faces that viewer, no extra wobble);
* where that view's player alone would not see the button
  (`prompt_icons::IconShownFor`: not in the thing's interactable list, out of
  the range it appeared at), the matrix's 3x3 is zeroed: the coin and its
  green glow (drawn with the same matrix) vanish from that view;
* the coins drawn in a view are only its player's.
A stunned titan's "can be jacked" symbol stays in every view, as for a
player alone. Checked: player 2 at a usable thing, player 1 turning their
camera: player 2's coin stays facing them, player 1's view shows no coin or
glow there.

**A mask sees its host's view.** A player riding as a mask (co-op state 1)
gets their host's camera, lens and zone for their view
(`more_players::HostPlayerOf`); their own camera was a near copy that
lagged beside the host's.

**Interest records matched by interest.** The per-player camera swap copied
the interest records back only when the list had as many as when saved; a
change in the list left that frame's run with the previous player's records.
They are now matched by interest (+4). Measured on Ratcicle Kingdom: the
records are the players only (1-2) and changed only at joins, and camera
positions cross zone borders without a jolt (30 and 180 fps); a jitter seen
in play at area crossings is not explained yet.

**Sounds.** The game has one sound listener, the object at `*0x82526324`
(made by `sub_8232C870`: +0 position, +24 forward, +36 up), and works out
every positional sound's mix against it in `sub_8232CFC0` (r3 the listener,
r4 the sound): its cone (`sub_8232CA28`) x `sub_8232CB18` x distance
(`sub_8232C970`: full within the sound's +0x3C, default 20 units, silent past
+0x40, default 120, a curve between), the pan from the listener's facing
(`sub_8232CD88`), results at the sound's +0x58..+0x64. The listener follows
the game camera, so a sound beside a far player was silent. In split screen
the function runs once per view, with the listener placed relative to that
view's camera as the real one sits relative to the game camera, each run
from the same starting results; the loudest run is kept (with its pan), and
the listener is put back. Log line "sounds mixed per view".

That alone did not make a far player audible: their sounds were never
STARTED. The listener (`sub_822D6798`, every frame in play) sits near the
focus player, and four places measure against it:
* `sub_8218D028`, an actor's sound behaviour playing a sound: skipped when
  the squared distance from the behaviour's position (r9) to the listener
  (f2) is beyond the sound's maximum (f0, sound +76), at `0x8218D0D4`;
* `sub_8218D6D8`: the same distance kept at +0xB4;
* `sub_8222A9A0` lists up to 30 sound sources with their squared distance
  (+0x6C) and sorts them nearest first (`sub_8222B0D0`);
* `sub_8222BB88` (a sound component: +0x24 and its voice +0x10) and
  `sub_822CC978` (a dialogue's speaker).
In split screen all of them use the distance to the NEAREST view's listener
(the real listener's place relative to the game camera, carried to each
view's camera). Measured with `--debug_audio_dump`: player 2's swings at the
same far spot, player 1 far away: RMS 19 before (the background alone is
~38), 455 after; with player 1 next to player 2: 414 / 530.

**Cutscenes.** A cutscene is one full-screen view, drawn as seen from the
focus player's zone (`sub_822E7A70`), so one started by a far player showed
that player's area as stand-ins. With split screen on, a cutscene is drawn
from the loaded zone holding its camera (`sub_822E6AA0`). Seen working on N.
Gin's lab cutscene started by player 2 (player 1 ~45 units away).
(This rule was wrong at zone edges and was replaced: section 31.)

## 12. Round 6: the solo camera for every player, the second sound gate, the stars

**Each run is that player's solo camera.** The volume camera follows its
FOCUS: the first entry of its focus list (+492, end pointer +500) and the
game object's +40 (`0x825B0008`). Both stayed player 1 in player 2's run. Now
each player's run has the list holding only their body (their titan when
riding one) and +40 = them; both are put back after. Other players' interest
flags (+56, one shared byte per player) are put back after each run too: a
run must not change another player's.

**The jump hold.** Alone, the camera's height doesn't move through a jump
(findings/28 s.1). Measured in split screen: player 1's camera target held
at 31.0 through a 3-unit jump, player 2's rose 2.7 units. The hold starts
from the interest's flag 0x80 ("in the air", set by Crash's script through
`sub_821052F8`), handled per record by `sub_82105628` -> `sub_82105758`.
For player 2 the script set the flag at take-off, but the hold the game
started was reset inside the same run (trace: before the run flag set, blend
1.00, held height = body height; after it flag clear, blend 1), by its
focus-related record steps (`sub_82105910` copies another record's height).
So for players who are not the game's focus (on foot), the height of their
own interest's answer gets the documented behaviour from the port
(`split_screen::HoldJumpHeight`, applied in `coop_camera.cpp`): take-off
(IsOnGround `sub_82182B18` on their physics, actor +308, yes -> no) holds the
height, dropping below it follows at once, landing higher eases up in 0.25 s
(squared), landing lower follows at once. Measured: player 2 jumped 3 units,
camera target 48.17 throughout. Events the game applies to the live interest
records between camera updates are also copied into every player's saved
records now (matched by interest).

**The second sound gate.** Footsteps, breaking props and enemy sounds go
through the sound manager's queue walk `sub_822DCEE8`, which starts a queued
sound only when its squared distance (f2, from its position r30) to the
listener is within its maximum (f5): `0x822DD044`, same hook as the first
gate. Measured (audio dump): player 2 walking far from player 1 RMS 81,
next to player 1 80 (background 42).

**The jacking meters.** `sub_8214DEA0` builds AND DRAWS every jacking meter
(the stars over a stunned mutant; list at `0x82506410`, quads facing the
render camera +0x1BC: +0xD8 position, +0xE4 direction, +0xF0 up), called by
the frame function right AFTER the world draw (`sub_8227C5D8`: Render at
0x8227C72C, `sub_822B3D60` -> `sub_822B29B8` -> it at 0x8227C75C). In split
screen that drew one set of stars over the side-by-side picture with the
last view's camera: turned and away from the mutants in both halves. Each
view now draws them right after its own world draw (its camera in place,
before its picture is saved), and the frame function's call is skipped while
views are split. Found among the functions that read the game camera
(`lwz rX,444(..)`), it sits in `CJackingBehaviour`'s code.

## 13. Round 7: one record per camera, the mask's reticle, frozen zones

**One primary record per run.** The volume camera's per-record step
`sub_82107000` counts the primary interest records it walks (+0x1E4); when
the count isn't 1 it takes its multi-player path (+0x1C0 = 1, +0x1C4 = 1.85,
flag +0x1F8 0x80 cleared, the players' spread +0x1E8). Every run walked every
player's record (and the hidden players 3-4's), so no camera was ever the
one-player camera. During a player's run the list (+0xC4 / +0xC8) now holds
only their record; afterwards the list comes back with their record as the
run left it.

**Jump hold, round 3.** For players who are not the game's focus the game's
own hold still doesn't hold: Crash's script sets "in the air" only for the
focus player, and when the port sets it the same run's "landed lower" step
(`sub_82105538` from `sub_82107290`) clears it again (`who` on player 2's
interest flags; the record's blend went 0 then back to 1 in one run). The
port's hold (s.12) stays for them; player 1 has the game's.

**The mask's reticle.** It is a whole-screen 2D drawing: `sub_822AD4D0`
(`this` = the aim object + 28; reached directly from `sub_822ACB88` and
through a function table, the way taken in play), drawing `sub_822AD518` (22
vertices) and `sub_822AE410` (4); found with a one-frame renderer trace
(draws at the reticle's spot called from `0x822ADA84` / `0x822AE578`). In
split screen the draw runs inside a 2D transform that puts the whole screen
into the player's view like the world (`hud_scale::kWholeView`: halves shift
by a quarter screen, the middle half of their picture; quarters halve), the
reticle is kept inside the canvas x range a half shows (107 .. 533,
`mouse_reticle.cpp`), and the aim update (`sub_822AC668`) runs with the game
camera holding the player's view camera (their host's for a mask). The
player: the aim object's controller (reticle_idle.cpp's lookup).

**Zones near any view's camera run.** A loaded zone updates its contents only
while active: holding a player, or near THE game camera (`sub_822F4AA0`).
Zones player 2 looked at without standing in froze (mojo stuck mid-air). In
split screen a zone the original calls "not near" is asked again with the
camera's position set to each view's camera. Correction (2026-11-26): this was not in the code; it is now, in `CoopCameraZoneActive` (section 16).

**The spawn cheat** places "in front of the player" by that player's own
view camera (`split_screen::CameraDirectionOf`).

## 14. Round 8: the mojo flight, a wider lens in halves

**Collected mojo flies in its collector's view.** A collected mojo (the
collectable's update `sub_82198738`, state 5) is placed every frame 4 units
in front of THE game camera, toward its collector's portrait corner (r27 =
the camera, read for +16 field of view, +216 position, +228 forward, +240 up
between `0x82198E50` and `0x82198F9C`; not read again afterwards). In split
screen that camera is one player's, so another player's mojo flew to that
player's portrait and seemed to hang in the air in the collector's view. A
mid-function hook at `0x82198E04` (kind r23, collector r25 known) points r27
at a copy of the game camera carrying the collector's own view camera (their
host's for a mask); the portrait aim (`0x82198ED8` / `0x82198F6C`,
more_players_hud.cpp) takes the portrait's whole-screen spot back through the
view's placement (`hud_scale::kWholeView`) so it aims at the portrait inside
that view. Every other view's draw sees the flying mojo shrunk to nothing
(its matrix, actor +44, 3x3 zeroed around that view's `Render` and put back,
like the floating buttons). Kinds placed from a point on the stack (3, 4, 7,
8) keep the game's camera. Log line "player N's mojo flies in their own view".

**A wider lens in halves.** A half shows the middle half of a 16:9 picture:
the same height, half the width, which feels close. Each half's draw widens
its lens (camera settings +4 = the field of view in radians, the one
`sub_822B3ED8` converts with tan/atan): tan(fov/2) x `split_screen_wider_view`
(default 1.15; 1 = the game's lens). Quarters show the whole picture and keep
the game's lens.

Checked (save 10, player 2 on a fake controller, lake spot 296.2 31 -170.2):
with `--debug_split_camera_trace` each flying mojo is projected into its
collector's view every frame ("player N's mojo ... in their view at x y");
player 2's small mojo now rises from Coco to x 0.32 right, y 0.85 up of
their half (the half shows x -0.5 .. 0.5), the top right where their
portrait is; slow-motion photos (`cheat speed 0.3`) show it there and
nothing in player 1's half. A first build aimed nowhere: the copy of the
camera lives in the system heap (0x300DC000) and the portrait aim ignored
cameras below 0x40000000. The copy also carries the halves' wider lens, so
the aim matches the drawn picture. The large mojo (c_mojoXL) takes another
path (floats back into its collector, kinds 3/4/7/8 or none): unchanged.
Lens photos at 1.0 and 1.15: a little more of the scene on each side.

**Zones seen but not loaded: not found yet.** Player 1 at the gate (323, 40,
-201), player 2 on the lake: every zone in each player's visible list
(zone +0x1B8..+0x1BC) is loaded (+0x254 == 2) and is also a neighbour
(+0x198). A playtest showed flat stand-in shapes in player 2's view
elsewhere; its spot is still unknown.

## 15. Round 9: zones stuck "unloading", each view's own sky

**Seen:** a player walked far from player 1; player 1's sky turned black,
areas stopped loading, particles were missing, and the other player was
held back at an area border.

**Zones stuck in state 4.** The debug console showed one zone of the wanted
set with state 4 (+0x254, "being unloaded") and empty load and unload lists.
The streamer (`sub_822E64E8`, state +0x2C) runs the planner `sub_822E7358`
when idle (state 1): it builds the lists (`sub_822E7298`), and only when
the load list is not empty (or the focus zone changed) does it swap the
wanted set into the old one and go to state 3 (unload, `sub_822E7460`)
then 2 (load). In both cases it marks every zone of the unload list with
state 4 (`sub_822EF9C8`). Around one zone, "something to unload, nothing to
load" never happens. The merged sets of section 9 make it happen: a player
walks off, their old neighbours drop out with nothing new to load, they are
marked 4 and no unload step ever runs. The next frame they are back in the
common part and stay at 4 for good. A state-4 zone is not drawn and not
loaded for the physics, and it is never loaded again.

Fix (`NoUnloadWithoutLoad`, after every planner run): same zone and nothing
to load -> the unload list is emptied (the zones stay loaded until the next
real load, whose swap and unload step take them out the game's way); a
wanted zone still at 4 there is set back to 2 (the planner never runs during
a real unload, and the mark is a plain write of 4: the zone's objects were
checked still in place).

**The sky.** The render manager keeps a current zone at +0x204, switched by
`sub_822B4568` (it asks `sub_822E7A70`). Render (`sub_822B37D0`) reads that
zone early (its +0x2A8 bit 0x02 picks the zone's fog object +468 or the
default +464) and calls `sub_822B4568` only near its end. Alone that is a
one-frame lag. With a view per player, every view was drawn with the previous
view's zone: player 1's with player 2's, which had no sky drawable yet
(zone +0x204, made by `sub_822F1C00` when the world manager's update
`sub_822F9620` sees the focus zone change). Found with `who` on the render
manager's +0x204 (71 writes in 0.4 s, all from Render).

Fix (`SwitchRenderZone`): before each view, the zone gets its sky drawable if
it has none (`sub_822F1C00`) and the render manager is switched to it by
`sub_822B4568`, with its listener list (+0xC..+0x10, steps Render runs once
itself) emptied for the call. After the views the focus zone is put back.

Checked by console (Ratcicle Kingdom, player 1 at the courtyard, player 2 on
the lake path, then back and forth): every wanted zone at state 2, a sky in
both halves, player 2's half showing the castle, no errors.

## 16. Research: zones, the titan special, mojo left in the air

Read from the code and data; **not reproduced in a running game yet**.

**Loaded and active are two different things.** A zone is *loaded* when the
streamer keeps it (s.9, s.15: every player's zone + neighbours in split
screen). A loaded zone only *updates* its contents while it holds a player or
while the camera is near it: `sub_822F4AA0` takes the largest signed distance
from the camera to the zone's planes (list at `*(zone +0x178)`, 16-byte
planes) and calls it near when that is under 50 units. It caches a safe sphere
(centre +0x1E8, radius² +0x1F4, valid bit +0x2A9 0x40), written for one camera
at a time; s.13 asks again per view camera.

**The titan special (Ratcicle freeze).** Button = input event (6, 10),
`EInputMapEvent_ATTACK_SPECIAL`. The compiled tree takes the special branch
only if the event fired AND `IsChargedUp` (`sub_821303D0`) says the bar is
full (e.g. `sub_82199D08`, exit 0x51). Otherwise the press does nothing at
all: no animation, no sound. `CChargeUpBehaviour` (vtable `0x8202C6E4`,
Update `sub_82130100`): +0x28 charge, starts at **0**; +0x2C usable threshold,
default 1.0; +0x30 rate, default 0.0357/s (**28 s** to fill unless the
template's `charge_up_time_number` changes it); +0x38 drain rate (negative =
not draining). Message 0x3B: 0 start draining, 1 stop, 2 fill, 3 add points
(x 0.01), 4 report. The charge advances in the behaviour's Update, so only
while the titan's zone is active. Nothing in this path reads player 1 or the
camera. Not read yet: `CCarryOverChargeBehaviour`, and how the attack's hits
pick targets.

**What a freezable spot accepts.** Water pools, geysers and blast vents are
state props whose freezing states list `attackType_to_hit` =
`RatcicleSpecialAttack` and `RatcicleSneezeAttack` only. The hit record's ids
(+0x24 / +0x28) are these names' hashes (h*31+c): `0x34F2F1D0` and
`0x39A1333F`, so `--debug_damage_trace` shows directly whether a freeze
reached anything. The same trace shows `RatcicleLightAttackA` as `380589B4`.

**The sneeze (guard + attack), tested.** With a fake controller (RT held, X
350 ms later) player 2's Ratcicle froze a spawned `sp_icePool` both 19-23 and
192 units from player 1 (hit id `39A1333F`, pool state 0 -> 1 -> 2). Distance
from player 1 does not stop it. Some presses came out as other moves or missed
(two came out as `RatcicleHeavyAttack`, which the pool refuses), near and far.

A geyser (`sp_Ice_geyser`) has the states idle 0, activating 1, active 2,
deactivating 3, freezing 4, frozen 5, breaking 6. Only activating and active
list the freeze attacks; idle waits for the level script's ENABLE message
(`L2_R2_Geyzers1`). The four geysers around (138, -12, 90) can load already
in state 5, frozen, and then have nothing left to freeze.

**A titan "dying suddenly" far away: most likely deep water.** A test titan
walked to y = -5.7 went from full health to 0 in one script call
(`sub_823268D8`), with no hit, and its rider became a mask; a playtest death
had the same call at y = -6.6. Not yet confirmed to be the water's kill rule.

**Frozen pool with collision but no picture: stale bounds (one player too).**
Ratcicle Kingdom's pool at (98.8, -7.3, 89.7), frozen from the floe at
(109.6, -6.4, 88.1) with its centre off camera. The prop's bounds (StateProp
+0x14: box, +0x2C: sphere) stay those of the small idle pool, sphere radius
1.86, after the state reaches frozen. The ice is about 18 units wide, so with
the small box out of view the whole sheet is culled while its collision works:
the titan stands at y = -6.708 on visibly open water (unfrozen, the same spot
sinks it). Once the centre comes into view the bounds become the real ones
(radius 13.02) and the ice stays drawn. Measured in order: 1.86 off camera,
1.86 at (105.3, 88) with no ice drawn, 13.02 on the centre, 13.02 back at
(105.3, 88) with the ice drawn. It is a culling dead end, not loading and not
the renderer:

* the frozen sheet is a skinned mesh (`PolySkin@pure3d`, the second piece of
  the prop's `CompositeDrawable` +0x54); its box comes only from its CPU
  skinning, which runs only when it is drawn. The game's own bounds function
  (StateProp slot 12 `sub_8237FC78`), called off screen, gives 1.86 again,
  also after putting the animation on the skeleton the way the draw does;
* the zone draw's per-object test (`sub_822F2AF8`: frustum `sub_822ED0C8` on
  the box from `sub_822B7A08`; a failed object gets +0x194 bit 0x40) reads the
  `CRenderObject3D`'s cached world box (+0xA8 min, +0xB4 max), rebuilt by
  `sub_822B7658` when the prop's "bounds changed" byte (+0x3D) is set, after
  it lets the game work the bounds out again (+0x194 bit 0x20). Numbers
  written into the prop itself are therefore lost.

Fix (`game_bugs/state_prop_bounds.cpp`, flag `fix_state_prop_bounds`, on):
after a prop's state changes, its update (`sub_8218C820`, wrapped) counts it as
waiting until it has been drawn (cull bit +0x194 0x40 clear) on two updates
with the same bounds (a drawn prop's bounds are worked out by the game itself),
and the zone draw's cull test sees a box at least
48 units across for it (midasm hook `CrashMomStatePropCullBox` at 0x822F2B98
widens the copy `sub_822F2AF8` just put on its stack). The cull test then lets
it be drawn once, the skinning runs, the bounds move and the game's own stay.
Never drawn within 60 s = back to the game's own. Checked: one player and
split screen (player 2, 291 units from player 1), the frozen sheet drawn at
(105.3, 88) at once; a minute of Wumpa Island split play, 0 errors, 60 fps.
Log: "Game bugs: prop X (state N) drawn in its new shape".

**First version: springs faded out after an attack.** It widened the cached
world box itself (+0xA8, in a wrapper of `sub_822B7658`). That box is not only
the cull's: Wumpa Island's springs carry a `CFadeWhenCloseToCameraBehaviour`
(vtable 0x820333B4, Update `sub_82186F90`), which reads it through an actor
variable (0x82186FC8) and fades the object out while the camera is within its
distance of the box (`sub_82186D80`, point-to-box distance). Within 48 units of
a waiting prop, the camera always was. Any attack puts a spring in state 1 (hit)
and then back in 0; that step back was never seen drawn (a faded prop is not
drawn), so the spring stayed waiting, and invisible, for the full 60 s while
still bouncing Crash. A bounce (1, 2, then 0) changes the shape on screen and
ended the wait at once, which is why jumping on springs never showed it.
Reproduced on save 2 (`goto 1 -615.8 -79 320.8`, `lsright 500`, `x`): spring
gone 3 s later; with only the cull's copy widened it stays, and the frozen pool
above is still drawn at once (radius 1.86 -> 13.02 from the off-centre spot).

**First version: the ice popped in about 2 s late.** It ended the wait at the
first change of the bounds that slot 12 (`sub_8237FC78`, called off the draw)
gave. The freeze has a growing step first (state 1, ~1-2 s), then the frozen
one (state 2). In state 1 those numbers moved a hair without any draw (radius
still 1.86), the wait ended, and the growing sheet was culled on its old small
box until state 2 started a new wait and the sheet popped in. Seen from the
floe the sneeze comes from: no ice for ~2 s, then the ice. Now the wait ends
only on what was really drawn, and a shape that keeps growing while drawn keeps
the wide cull box for its whole step. Same spot, pictures every 0.5 s: the ice
is there 0.5 s after the sneeze (state 1 drawn at radius 13.02), the original
shows none; Wumpa Island's springs stay after attacks.

![Player 2's half, titan standing on the frozen pool off its centre: before, open water; after, the ice](../images/frozen-pool-stale-bounds.jpg)

**That pool did not appear for a far player 2: zones near a view camera.**
The pool is spawned by the level script's objective `L2_R2_IcePoolSpawn`
(`DO_SpawnProp`, `CActionSpawnActor` `sub_8229AC08`) once the trigger
`L2_CombatVolume2` sees a player. Traced: the trigger and its requirement
answer yes for player 2 too, and the pool IS spawned (same template
`0xFB3BF741`), but into the zone next to player 2's (`0x428DAE00`). That zone
updates its contents only while it holds a player or is within 50 units of
THE camera (`sub_822EFFD8` / `sub_822F4AA0`). Section 13 describes a split
screen version that asks every view's camera, but the code was not there. So
the pool never switched on: no damageable, no collision, nothing to freeze.
Player 1 at the same spot: switched on, frozen.

Fix (`players/coop_camera.cpp`, `CoopCameraZoneActive`, the hook in
`sub_822EFFD8` that already counts zones holding any player): in split screen a
loaded zone is also active when any view's camera
(`split_screen::CameraPositions`) is within 50 units of all its planes
(`*(*(zone +0x178))`, 16-byte a b c d), the game's own rule without its
one-camera cache. Checked: player 2 alone at the ledge, pool created; a
sneeze from the floe freezes it.

**One pocket slot.** The pocketed titan's display and charge live once per
game: game +0x20 (the actor), front end +0x6F8..+0x710 (`sub_8216D1D0`,
`sub_8216D6B0`). Whether two players' pockets collide is untested.

**Mojo in the air.** The collectable's update `sub_82198738` is a state
machine (+200, timer +0xC4): 1 spawned, 2 falling, 3 resting, 4 pulled in,
5 flying to the HUD, 6 blinking out. Leaving state 2:
* on the ground (`sub_8217FFD8`): rests when speed < 5 or after 2 s;
* **not on the ground: rests anyway after 3 s.**

Entering state 3 (`sub_821991B0`) calls `sub_8217FE60(body, 0)`, the same
switch state 1 turns on with 1, so a mojo still airborne at 3 s stays at that
height. That is the original's rule. Two things could make it more visible
here, neither measured: a zone that stops updating (no player, no camera
within 50 units) freezes a falling mojo where it is, and short ground contacts
at high frame rates (findings/22) could let a bounce reach the 3 s limit. The
far-step hook (s.9) is not involved: it only applies to player bodies. In split screen the first cause is the missing zone rule below (fixed 2026-11-26); a mojo seen hanging since then would point at the 3 s rule.

## 17. Two players top and bottom; digging alone

**Top and bottom.** Setting `split_screen_layout` (Options -> Gameplay "Two
Players View": Side by Side / Top and Bottom). Top and bottom is the side by
side crop turned a quarter: each half shows the **middle half of its picture's
height** at full width (a 32:9 band, y from h/4 to 3h/4), so the game's lens,
the halves' wider lens (s.14) and the whole-view HUD maths stay the same. One
layout function (`split_screen::ViewArea`, now with `stacked`) serves the
composing (`RenderTargets::ComposeViews`, the view command carries `stacked`),
the HUD corners (`HudScaleFor`: 50 % in a band, like a quarter, since it is
half height) and the mask reticle's limits (`ReticleRange` now gives a y range
too: canvas y 120-360 of 480). Read once per frame by the world draw, so the
picture, HUD and reticle agree within a frame. Seen in photos: player 1's
portrait top left of the top band, player 2's top right of the bottom band.

**What a dig spot does to the other player.** Two things, in the same moment
a Crash digs in or out (his tree enters node 827 / 832; findings/26 s.63):

* the dig spot's objective runs DO_TeleportPlayer (`sub_8229E3C8`, s.39 of
  findings/26): the focus player to the first spot, "the other one" to the
  second (here both spots are the same locator). A partner parked 100 units
  away appeared under the ground beside the digger, and took his dig attack's
  hit (health 90 -> 88);
* `CActionForceEnterBackpack` (`sub_82295B08`) forces the partner into a mask.

**Digging alone in split screen.** With split screen on, the teleport moves
only the digger (to the first spot, the original's steps for one body;
`more_players::RecentDigPlayer` = the player whose tree entered 827 / 832 in
the last 100 ms, the teleport runs within 2 ms of it) and the backpack event
forces no one. The focus player isn't necessarily the digger (the focus is
the camera's player), so the original would have pulled player 1 into a hole
player 2 dug.

**Split screen switched off mid-dig.** Every frame (`DigWhenSplitEnds`, from
the HUD update) the switch from on to off of the SETTING (not a cutscene's
moment off) while a player is underground applies the original's rule then:
every other player in game who isn't underground becomes a mask (sub-state 5,
the dig event's own write); the tree takes `CoOpBecomeMask` and the Crash
rides the digger. Players underground stay (two can be in the original: a
mask that let go of a digging host). Underground = the player's tree last
entered a node in 827-831 (Crash.bfig: `Success`, `Digging` 829 where a
releasing mask also lands, its exits); read from Crash.bfig with the
fig_tree tool (its numbers are the game's minus one).

Tested with fake controllers at the Wumpa Island dig spot (373.7, 3.1,
-379.4; player 1 digs with the Spin key, player 2 with LB and simple spinning):
each player digging in and out alone with the other 100 units away (neither
moved); player 2 at the spot while player 1 is under (refused, walks away);
then player 2 digs once it is free; split screen off with player 1 under
(player 2 a mask on him the same frame, then both up at his dig out); both
"underground" and split screen off (nobody forced; at the dig out the one
left becomes a mask); walking over the hole while someone is under (stays on
the surface). No errors.

**What a dig spot is (read from the running game).** The spot and its exits
are **interactables** of type `DIG` / `DIG_EXIT`. Crash's dig decisions
(`sub_821A6120` dig in -> exit 825, `sub_821A6200` dig out -> 831) ask his
interaction part (behaviour controller +332: the interactable at +36, its
type key at +72; `sub_8214AC08`) and then "may I use it?" (`sub_8214A9A8`:
message 2 to the interactable, the answer byte). Everything after that is
the level's **objectives** (`CObjective`, vtable `0x8203EC98`: a chain of
steps from +20, next at +4, run by `sub_82281CC8`; step slot 1 = "done?",
slot 2 = "run"). Every dig locator has two, one per player (1 or 2), with
the same six steps:

| step | class (vtable) | what it does |
|---|---|---|
| 0 | `0x820413DC` | waits for the player's interaction with the spot (`CRequirementInteraction`, `0x82040E2C`) AND a level flag (`0x82040BF0`, slot 1 `sub_822A0AD8`: the flag object's byte +4 bit `0x80` against its own +16 bit `0x40`) |
| 1 | `0x82040068` | sets the flag (run `sub_82299A90`): `0x80` going in, 0 coming out |
| 2 | `0x820405C0` | DO_TeleportPlayer to the locator |
| 3 | `0x8203F8E8` | CActionForceEnterBackpack: the partner into a mask |
| 4 | `0x8203FFDC` | message 3 with a byte (0 in / 1 out) to players 1-2 (run `sub_82299540`, a "p < 2" loop over the game object `0x825B0008` +16 / +20) |
| 5 | `0x8203FD18` | restarts the objective by name (`sub_82281F80`) |

The flag (key `0x30B83B5C` on Wumpa Island) is **one for the whole level**:
"someone is underground" (read live: 0 idle, 0x80 with a player under, 0
after the dig out). Dig-in objectives wait for 0, dig-out ones for 0x80 (a
different locator: e.g. ...D7 in, ...D8 out). That is the one-digger limit:
a second dig in was blocked (the flag already 0x80: stuck in the ground in
the dig pose), and the one still under after the other came up was never
brought up (the flag back to 0: the dig out ran its animation at underground
height, "under the map"). A stand-in teleport by the port was not enough
(step 4's message was missing).

**Dig spots for any number of diggers** (split screen; `more_players.cpp`,
"DIG SPOTS FOR ANY NUMBER OF DIGGERS"). The dig objectives are recognised by
their chain (a teleport and a backpack step) once per level; their flag
requirement answers for **the player who just dug** (their tree entered 827
= in, or 832 = out, this frame: dig-in objectives pass on an in, dig-out ones
on an out), and step 4's message goes to that player alone (players 3-4
included: the original never sent it to them). The flag is still written.
Underground at these spots nobody moves (checked solo with only the original:
the stick does nothing there), so a mask that lets go of a digging host
(landing 2 units off, in `Digging`) is put on the host's spot the next frame,
where the exit is. Tested with fake controllers: players 1 and 2 under the
same spot at once, out in either order (both on the surface, y 3.1); player 1
in while player 2 is under; player 2 a mask on underground player 1, lets go,
digs out alone; split screen off with both under (nobody forced: nobody is on
foot), back on, both out; player 3 alone and with player 1 under.

**Masks underground: as in the original.** Checked with only the original's
rules (one screen, two local players, "mask from anywhere" off): a digger's B
made him a mask on the other digger, and a mask letting go of a digging host
lands in `Digging`. Both allowed in the port too.

**The see-through circle only in its digger's view.** The underground
renderer (findings/26 s.64) draws every slot it holds into whatever view is
drawn: a player on the surface saw the digger's circle and the flat
underground mojo in it. Each slot's player = the Crash of the viewer whose
update wrote the slot (`sub_8218E938`, r4 = the Crash; by position alone two
diggers at the same spot both matched the first one). Around each view's
world draw the renderer is made to look like a one-digger renderer: the
view player's slot (if any) moved to slot 0, the three arrays' end pointers
(+4, +16, +44) set to one slot, or none for a player on the surface; all put
back after the draw. Marking the other slot unused was not enough: with two
slots held the renderer drew no circle at all (trace + photos at the Ratcicle
Kingdom spot, save 10), while the original with two players under one spot on
one screen draws one. Photos: player 2 under with player 1 on the surface =
a circle only in player 2's view; both under = a circle in each view, both
Crashes in it. The diggers' MODELS are drawn in every view (a first version
skipped them in other views: diggers couldn't see each other and a player on
the surface lost the digger's silhouette, which the game shows). Hits between
a player underground and one on the surface are left as the original makes
them (a surface spin reaches a digger right below).

**Diggers see each other; the buried orbs per view** (2026-12-04, a
playtest). Three things changed after the per-view circle above:

* *A digger's view keeps every digger.* The circle draw (`sub_822BD028`,
  read with Ghidra) makes one circle per slot when the two diggers are
  8 units or more apart (x and z only: squared distance against 64.0192), and
  ONE joined hole around both when closer (a 6-corner shape built along the
  line between them, material parameter `DIS2`; photo: two diggers 5 units
  apart, one long hole in both views). Only when both sit on the very same
  spot (both just dug in at one locator) does that shape lose its width: all
  six corners on one pixel (draw list), nothing drawn, split screen on or off.
  The original never meets that case (the partner becomes a mask). So: a view
  whose player is underground keeps the renderer as it is, unless the other
  digger is within 0.5 units (then its own slot only); a view whose player is
  on the surface gets no slot (`HideOtherUndergroundViewers`).
* *The buried objects' fade per player.* The underground list (+0x7C, fade
  pair at +0x178) fades in near the renderer's diggers, and one pair per
  object was drawn in every view: what a digger uncovered showed in a surface
  player's half too. Now each player keeps their own pair per object (host
  side): in the frame's first walk each camera's run sees the renderer as
  that camera's player would (`UndergroundViewersForFadeRun`) and starts from
  that player's pairs; every walk then leaves the drawn view's player's pairs.
  `--debug_split_buried_trace` logs every fade pair that jumps 0.15 or more,
  per view.
* *The orbs that blink* (the revealed orbs near a digger turn pale in one
  frame and ease back over about a third of a second, around a pickup) are
  the original's, with split screen off too. SOLVED 2026-12-05: the buried
  orbs share one material, and the game skips its set-up (where the fade is
  applied) for a repeat; the orb that starts fading in is drawn first and
  the others inherit its fade. Fixed by `fix_buried_fade` (findings/61 s.4).

The earlier "orbs missing from the digger's view" item was the game's design:
buried orbs only show once a digger comes near them.

**A wider lens for the halves.** `split_screen_wider_view` default 1.15 ->
1.5 (range up to 2), Options -> Gameplay "Two Players Lens" (Original 1 /
Wide 1.25 / Wider 1.5 / Widest 1.75); photos of both layouts at each value:
1.5 shows much more around the player without the player getting small.

**The camera per view vs the solo camera.** The same walk at 30 fps (save 2,
14 s: up, right, a jump, down, left), once with one player (the game's
camera, console `watch` of the VectorCamera +216 / +228 each frame) and once
in split screen with player 2 standing still (player 1's view camera from
`--debug_split_camera_trace`): the same path length (75.4 units), the same
smoothness (mean frame-to-frame change of the step 0.0183 vs 0.0185, the
largest at the jump in both), never more than 0.3 units apart (real-time
input timing differs a little between runs). The one-player camera with the
co-op camera setting off differs from on by as much (0.43 at most). So in an
open area each view's camera is the solo camera; the "messy" cases are
elsewhere (not found yet).

## 5. What is left

* World code that reads THE camera (findings/68 s.6f list: an enemy task
  circling the player, the off-screen catch-up, a Collectable method, the
  sound listener) sees the first view's player's camera only.
* Each view's projection: halves are a crop today (narrower view); a
  half-width field of view or the camera's aspect per view is cleaner.
* The pocketed mutant's portrait (`CStoredActorDisplay`, top centre) sits on
  the seam between the halves: it should go into its player's view.
* Zones and streaming when players are far apart (zones near every player
  already run: findings/28 s.6).
* The emulated renderer (split screen is off there).

## 18. Four views: every frame dropped

With four players the picture turned to one flat colour a second or two after
the fourth view came on. The log said why: "frame N has too much immediate
geometry (8.8 MB)". The native renderer uploads the whole frame's immediate
vertices (skinned characters, particles, 2D) as ONE request into an upload
pool whose pages were 8 MiB; each view draws every character again, so four
views on Wumpa Island with four Crashes passed the page size and the frame was
skipped. Pages are 32 MiB now (`native_renderer.cpp`, the vertex pool). Four
views checked again: no warnings, each player's HUD in the screen's outer
corner of their own quarter.

## 19. Three players: the lone view's row

With three players, players 1-2 share one row (two quarters) and player 3 has
the other row alone. At first player 3 was a quarter in the middle of the
bottom row with black on both sides: half of that row showed nothing. Two
settings now (Options -> Gameplay):

* `split_screen_three_view` "Three Players View": **Wide** (default: player
  3's view covers the whole row as a 32:9 band, the same crop as the
  two-player top / bottom halves, with the halves' wider lens), **Blurred
  Sides** (the quarter in the middle; beside it the same view zoomed to the
  row's width, blurred and darkened, the cutscene sides' look) or **Black
  Sides** (the first layout).
* `split_screen_three_alone` "Third Player's Row": **Bottom** (default) or
  **Top** (players 1-2 at the bottom).

One description serves everything: `split_screen::Layout` (read once per
frame by the world draw) + `ViewArea` (where a view sits) + `ViewShape` (what
part of its picture it shows: a side-by-side half, a band, or the whole
picture at half size). The composing (`RenderTargets::ComposeViews`, now one
loop over the views' shapes), the HUD corners (`HudScaleFor(shape)`), a mask's
reticle limits (`ReticleRange`), the lens (crops widened, quarters not) and
the mojo flight's camera all ask it. The blurred sides are drawn INTO THE FRAME
right after the views are put together (`RenderTargets::DrawBlurredSides`,
`shaders/split_sides.frag`: the saved 3rd view sampled, a colour-only 1x
pass, one scissor per side), so the game's HUD and menus drawn afterwards sit
on top. A first version drew them in the present pass, after everything:
they covered the pause menu and Options where those reached the sides.
Brightness 0.7 (0.5 at the view's edge): the cutscenes' 0.45 / 0.35 read as
near black beside a busy game view.

With the lone view on top, player 3's HUD keeps its bottom-left corner, so it
sits at the bottom left of the top row; players 1-2's corners are at the top
of the bottom row.

## 20. A mask's dig, and other players' collected mojo

**A mask sees its host's dig.** The underground renderer is set up per view
"as if only this view's player dug" (section 17). A player riding as a mask
is not a digger, so their view showed no dig circle while their host dug.
The view now asks as the player whose camera it shows (`CameraSourceOf`:
the host, for a mask), for the draw and for the buried orbs' fade run.

**Another player's collected mojo is not shown.** A collected mojo flies to
its collector's portrait in the collector's view (section 15). Other views
shrank its matrix to nothing, but a pink glow still flew across them. With a
mask on the collector both views share one camera, so the glow sat exactly
where the mojo was in the collector's view. Two things are hidden now:

* The mojo's whole drawn object. A mojo actor's behaviours are
  `CCollectableBehaviour`, `CPhysicsBehaviour`, `CIntersectionBehaviour` and
  `CStatePropBehaviour` (vtable `0x82033BAC`); the last one's +0x50 is its
  `CRenderObject3D`. For another player's view, the zone draw's cull test
  (the hook at `0x822F2B98`, `game_bugs/state_prop_bounds.cpp`) sees an empty
  box far below the world for it, so the object is skipped.
* Its glow: a ribbon of additive quads drawn with the simple material and a
  palettized texture, one batch for every flying mojo, vertices in camera
  space (z = distance ahead). The recorder blanks (zero vertex colour) each
  quad of such a batch, and each particle quad, within 1.5 units of a mojo
  hidden in the view being drawn. The ribbon's nearest quad sat 0.15-0.2
  units from the mojo; at 0.75 a faint trailing streak was left.

How the glow was found, after the obvious suspects failed one by one
(moving the mojo's matrix away, point lights, particles, the ice's
refraction copy, depth of field, leftover pixels of the first view checked
by filling every colour surface with magenta between views, the shadow
pass): player 2's draws were left out in ranges until the glow went, then
the one batch left out alone. Draw lists of the two views were identical
apart from the mojo's own meshes.

Tested on Ratcicle Kingdom's dig spot (player 2 a mask, player 1 dug in,
buried orbs picked up at 0.3x speed, photo series): dig circle in both views,
the flight with its glow in player 1's view only, nothing in player 2's,
0 errors. Not tested: player 2 on foot with a camera of their own, 3-4
players.

**The multiplier's "2x" label (2026-12-18).** A playtest: player 1 picks up a
mojo multiplier (`c_mojoMultiplier`, flight kind 5); in player 2's view the
gem was gone but its "2x" label flew about the screen. The label is a quad
of its own: simple material, 6 vertices, alpha-tested (0.4), textured, in
camera space like the glow, 0.2-1.5 units from the gem (a 16-photo series
at 0.25x speed; the recorder's centre of each such quad against the hidden
gem: the flying label within 1.5, the level's other multiplier labels 20+
away). The recorder now zeroes its colour too (alpha 0 = dropped by the
alpha test) in views where the gem is hidden. Checked: in player 2's view
nothing flies; the "2x" that then shows by player 2's portrait is the HUD's
own (the multiplier is shared, like the mojo count: without split screen
both portraits show it after one pickup).

## 21. The freeze at a level change: the permanent heap was full (2026-12-15)

A playtest: split screen, player 2 far from player 1, a level exit taken;
after the loading screen both views stayed black and the game froze. The log
ends with the game's own assert: it tried to write `D:\AssertLog-....txt`,
called `DbgBreakPoint` (from `sub_8227E290`) and then "heap 3 refused 104
bytes" right after four lines "zone list ... grown from 17 to 26 entries".

**Why.** Section 9's zone merge grows the zone manager's five lists to the
level's zone count. The manager is made at boot in the PERMANENT heap (heap
3), and the lists were grown there, with the "no permanent allocations after
the level heap" flag lifted for the call. That heap is not a dlmalloc heap
but a plain STACK allocator: `sub_8227E290` moves a "next free" pointer (the
object's +12) towards its end (+8) and never gives anything back; when the
request doesn't fit it asserts and returns 0. Once a level's heap has been
carved out there is almost no room left in it. The first level grew the
lists 10 -> 17 (fine), entering Wumpa Island (26 zones) grew them 17 -> 26:
four fitted, the fifth's 104 bytes didn't. The assert = `DbgBreakPoint` =
the main thread stopped under the loading screen. The memory survey's "heap
3: 1.4 MB used of 92 MB" was misleading: it reads a dlmalloc heap's numbers,
which this allocator doesn't keep.

**The fix** (`split_screen.cpp` `EnsureRoom`): the arrays now come from the
port's own pool (`system/guest_pool.h`) whenever the pool answers for the
game's heaps (the default, no emulated GPU; the game's `delete` frees pool
blocks too, so the manager may even free them itself). Only with the
emulated GPU the game's `new` is still asked, after checking the stack
allocator's room first (no room = the lists stay, far players follow the
original's zones, no assert). The lists grow to at least 64 entries at once,
more than any level's zone count seen (Wumpa Island 26): a session grows them
once, at the first level, never at a level change.

**Tested** (debug console, a copy of the saves): split screen with a fake
second controller, the level exit next to the spawn of a test save: the lists
grew once, "10 to 64 entries (port's pool)", the level change loaded with both
players in it, no assert, no further growth.

## 22. Climbing: the camera follows players 2-4 again (2026-12-15)

A playtest: while player 2 climbed (a wall or a vine, not a ledge hang),
player 1's view followed them but player 2's own camera stayed still until
they were on foot. The port's jump hold for non-focus players (section on
THE JUMP HOLD: the height held from take-off while IsOnGround says no)
treated a climb as one long jump. The game's own hold (player 1) starts only on
a real jump. Now a hold lets go (eases up in 0.25 s) once the camera point has
risen 4.5 units above the take-off height or the player has been off the ground
for 1.6 s, more than any jump (`HoldJumpHeight`). Not yet seen in play.

## 23. The pocketed titan's display at the views' HUD size (2026-12-15)

A playtest: in split screen the pocketed titan's portrait (CStoredActorDisplay,
top centre) stayed at the full-screen HUD size while each view's corners were
shrunk (`HudScaleFor`: 0.9 side by side, 0.7 bands and quarters), so it
looked oversized and hung down into the top view. It now gets the same size
(`hud_scale` kTopCentre in split screen: HUD Size x the top view's share),
still toward the screen's top centre (one pocket for everyone). Checked by
console: top and bottom, a Ratcicle pocketed = the portrait at 0.56 of its
size, in line with player 1's corner.

## 24. Every player's camera measured against the one-player camera (2026-12-16)

The other players' cameras were still reported as different from the
original's: following, jumping, climbing, letting go of a climb and big
areas. Until now each fix came from a description. This round started
from a measurement instead: **the same input, played once by player 1 and
once by player 2, compared frame by frame**, and both compared with a plain
one-player run of the same input.

**The test.** A synthetic input recording (the format of
[findings/29](29-debug-console.md) s.8) is replayed in game frames
(`--fixed_step=60`) for one player while the other waits far away; the two
players then swap places and roles and the same moves are replayed for the
other. Every camera run logs one line (`debug_split_camera_trace`, line
"Cam split|solo rf <replay frame> p <player> body .. cam .. dir .. target ..
vol .. zoom .."), also outside split screen. A script lines the runs up by
replay frame and counts the frames where the camera's offset from its player
differs by more than 1 unit or its direction by more than 3 degrees. Courses:
Wumpa Island's open ground (walk, run, single and double jumps, turns), a
48-second run across many camera volumes, and the desert climbing wall
(jump onto it, climb, hang, climb down, jump off, grab again, climb sideways,
jump off backwards, climb to the top).

| Course | before this round | after |
|---|---|---|
| Wumpa Island course, player 1 vs player 2 | 126 of 1,929 frames differ | 0 |
| climbing wall, player 1 vs player 2 | every frame (1,819) | 0 of 1,741 |
| climbing wall, player 2 (split screen) vs one-player game | - | 0 of 1,741 |

What made them differ, in the order found:

### 24.1 The size class came from every player's record

The zoom of a volume with combat data grows with the biggest **size class**
(CRASH, STRONG, BEAR, CAPTAIN, BOSS, PROJECTILE; `sub_82105518`) among the
camera's interests: `sub_821076B0` reads the current class at +0x1CC
(primary records) and +0x1D8 (secondary); the wanted class +0x1D0 / +0x1DC
becomes current after the 2-frame timers +0x1D4 / +0x1E0 in the Update. The
wanted class is worked out by `sub_82109EE0` over the whole record list, and
only when an interest is added, removed or re-prioritised
(`sub_82109850` / `sub_82109C30` / `sub_82109D88`, the camera's message
handler `sub_82108548` subtypes 0-2): outside the per-player runs, over
every player's record. Player 1 riding a titan gave player 2's camera the
titan's class for good: on the climbing wall player 2 sat 15.8 units back
where player 1 sat 14. Each run now works the class out again with its one
record in the list (`sub_82109EE0` called before the run).

### 24.2 The jump hold: the game's own works for every player

Section 12/13 replaced the jump hold of the non-focus players with the
port's own (`HoldJumpHeight`), because the game's hold seemed to be undone
in the same run. Watched again with `who` on player 2's interest flags: the
level script DOES set "in the air" for player 2 now (the solo record list
of section 13 made each run a true one-player run). What undid the hold was
a step in the per-record update, `sub_82107000` -> `sub_82105830` (called for
a record that has just started holding): it projects the player through
**the game's View** (render manager +0x1B8, `View@pure3d`, whose +24 is the
VectorCamera of +0x1BC) and, if they are leaving the top of the picture,
raises the held height by a little (0.066 units here). The same run's
"landed lower" step (`sub_82105538`, from the target `sub_82107290`) then
saw the player below the raised height, cleared "in the air" and ended the
hold. With one player that view is the player's own camera of the frame
before; in split screen it was player 1's for every run. Each player's
camera run now has the game camera holding **that player's view of the
frame before** (position, forward, up, their lens; not the halves' wider
lens: the original's tests assume its full-screen picture), put back after.
The port's own hold is off (`debug_split_port_jump_hold`, kept for A/B).
Trace of the hold's steps: `debug_split_hold_trace`.

### 24.3 Each player's own camera for their own update

With the cameras equal, player 2 still climbed sideways at half player 1's
speed. The wall climb's direction (`sub_821168A0`,
`CControllerWallClimbBehaviour`) takes the camera's right from the game
camera's forward (VectorCamera +228, read at 0x82116988); in split screen
that was player 1's view for everyone. Like the stick (section 10), but in
code that doesn't go through the stick function. Rather than chase every
such reader, every **behaviour-controller update** (`sub_82103680`: r3 the
controller, r4 the actor, f1 the step; reached from the actor update
`sub_820B0A70` through its table) now runs with the game camera holding:

* for a player's own actor (their Crash, their titan; a mask's host): that
  player's view of the frame before;
* the first view's camera is the live one: nothing swapped then.

Tried and left off (setting `split_screen_actor_cameras`, off): every other
actor (enemies, villagers, props) with the view camera nearest to it. Cost:
none visible (144-152 fps uncapped either way). But measured, it changed
player 1's own climb slightly (bodies 0.1-0.9 units apart from the
one-player run from the jump onto the wall on, 16 frames over the limits);
the actors it swapped included the climbing wall's own pieces (`80A744C4..`
named actors). Off, all three runs agree exactly.

**Two bugs found in the camera swap on the way.** Restoring the VectorCamera
after a swap also restored its "matrices current" flag (+208) while the
cached matrices had been rebuilt for the swapped view: later readers in the
frame used the other view's matrices. The flag is now cleared after a
restore (also in the older aim helper, section 13). And the new helper
wrote the field of view (+16) back in host byte order; with both fixed the
two players and the one-player run agree exactly.

### 24.4 After a cutscene: a cut, not a flight across the level

Split screen is off during cutscenes, and the other players' cameras start
again from the shared one afterwards. Measured on N. Gin's lab cutscene
(save 5) with player 2 waiting 25 units away: player 2's view started at
player 1's camera and **flew 45 units across the level in half a second**
(up to 4.9 units a frame). The original cuts to the player after a cutscene:
the transition kind +0xA8 = 0 makes every smoother of the run jump to its
target (`sub_82108780`: camera point +0x194, lead +0x1A4; `sub_821076B0`:
zoom +296; `sub_821078A8`: lens). A camera made from the shared one now gets
its first run with kind 0 (+0xA4..+0xC0 are the shared camera's again
after). Same test: largest step 0.13 units a frame, and the zoom settles
from 20 to the volume's 14 exactly like player 1's own camera after the
same cutscene.

### 24.5 Out of a mask: from the host's view, eased

A replay of a real two-player session (9.5 minutes of recorded input, camera
"jumps" counted: the camera moving over 1 unit more than its player in one
frame, or turning over 6 degrees) showed player 1's camera without a single
one and player 2's with one real case: stepping out of the mask, the view
flew about 3 units a frame for a quarter of a second. A mask is shown its
host's view (`CameraSourceOf`), but its own camera kept running on the mask,
out of sight, and was minutes stale when they stepped out. Two changes:

* while a player is a mask, their own saved camera is their host's after
  every frame (not the first view's player: that one is the live object), so
  stepping out continues from exactly what they were seeing;
* the mask sits about 2 units off its host and the camera follows its target
  rigidly, so the first frame out still snapped 2.5 units: for 0.35 s the
  player's camera point eases from the host's camera target to their own
  (`HandOffPoint`). Armed at the start of the player's run when their mask
  has no host any more: the game detaches the mask a frame before the
  player's co-op state leaves 1.

Measured (Wumpa Island, player 2 out of the mask after a walk on player 1's
shoulders): largest step 0.25 units a frame, easing to 0.03; no jumps.

### 24.6 What reaches the camera from outside the runs

`debug_camera_message_trace` logs every message the volume camera handles
(slot 5 `sub_82108548`, type 7): 0 add interest, 1 priority, 2 remove, 3
records changed, 6 / 7 / 8 a hold of the camera (+0x1C0..+0x1C8, flag
+0x1F8 0x80; sent by three fight-tree functions, `sub_8221F398` /
`sub_8221F3F0` / `sub_8221F450`, table 0x820899E0), 9 the stick's "is the
camera in a transition" query (`sub_822719C8`), 0xF set the transition,
0x10 weight, 0x11 swap a focus. `debug_camera_outside_trace` logs every word
of the camera that changed between two frames' runs. In jumps, climbs,
titan jacks, deaths and respawns only the add / remove / priority / swap
messages came, and the only outside changes were the size class (24.1).
Holds (6-8) and transitions (0xF) were never seen; routing them to their
player's camera is left until a scene that uses them turns up.

## 25. A crash: a collected mojo's matrix written after it was gone

Found by the climbing test: `CompositeDrawable`'s destructor
(`sub_82389588`) read a vtable of 0 while the effect queue
(`EffectQueue@prop@pure3d`, slot 5 `sub_82390300`: advance, end, let go)
released a finished effect. `who` on the address: a mojo's matrix written by
its collectable update (`sub_82198738`), then zeroed by the port, then the
crash. Other players' collected mojo flights are hidden per view by zeroing
the mojo's 3x3 (section 20); flights are noted during the frame's logic and
hidden at its draw. A mojo whose flight ended later in that same logic frame
was deleted before the draw, its memory went to a new effect, and the hiding
zeroed the new effect's first words. Now a flight counts only while its
Collectable controller (noted from r31 at the flight hook 0x82198E04,
vtable 0x82034DF4) is still flying (state +200 = 5) and its actor still has
the noted matrix (`FlightStillThere`). The same run no longer crashes.

## 26. The statue that faded out and in: another player's area clean-up

**Seen:** player 1 in Ratcicle Kingdom's courtyard; while player 2 travelled
to other areas, the statue in the middle of the courtyard (and, measured, the
sign beside it and the villagers) vanished from player 1's view for about
0.2 s and faded back in.

**Measured** (player 1's half captured every frame, the statue's region's
brightness per frame; `debug_split_zone_trace`): never in one-player play,
never with player 2 standing still; each time a zone player 2 needed
**finished loading**, 7 of the 42 objects listed in player 1's zone left the
list and came back with a fade of 0. `who` on that zone's flags pointed at
the actor DESTROY (`sub_820B0C58`), called by the objective scripts.

**Why** (`debug_objective_trace`; class names from the game's RTTI): each
area of the level has a housekeeping objective:

| event | class |
|---|---|
| a player is in this area's trigger volume | `CRequirementTriggerVolume` |
| clear 8 spawn groups (the other areas' villagers and props) | `CActionClearSpawnGroup` x 8 |
| until no player is in it, then again | `CBooleanNot`, `CObjectiveIfThenElseEnd` |

Clearing a group (slot 2 `sub_82293FF0` -> `sub_8229B110`, the group table
0x825A5DF0: 16 groups of 0x48 bytes, up to 16 spawn actions each, +0x40
their end, +0x44 the name hash) resets every objective that spawned into it
(`sub_82281F80`; `CActionSpawnActor` slot 8 `sub_8229AE28` destroys the
actor). The courtyard's own objective (`CActionSpawnCollectable`,
`CActionSpawnVillager` x 5, `CActionSpawnActor` x 2, then
`CRequirementNumActorsInGroup`: "the group has N or fewer actors") then
finds its group empty, finishes, restarts and spawns everything again: new
actors that fade in from 0. Alone this is invisible: you have just left the
area being cleared. The trigger volumes ask for the camera's focus player;
"any player starts the story" (findings/26 s.69, `coop_any_player_triggers`)
lets every player fire them, so player 2 entering an area cleared the area
player 1 stood in.

**Fix** (`split_screen.cpp`, setting `coop_keep_used_spawn_groups`, on):
with two or more players in game a group is cleared only when none of its
spawned actors is in a zone some player is in or next to (each player's zone
and its neighbours, zone +0x198: the zones the streaming keeps for them).
`CActionClearAllSpawnGroups` (slot 2 `sub_82293E68` -> `sub_8229B198`)
follows the same rule. One player: the original's clean-up, unchanged.
Checked: the same travel, the statue never leaves player 1's view; the log
names the group kept ("Co-op: spawn group 0508F698 kept").

![Player 1's half while player 2's new area loads: before, the statue, sign and villagers cleared; after, kept](../images/split-screen-area-kept.jpg)

**Not this:** a full-screen fade over both halves when player 2 is put
straight into an area that isn't loaded yet (a debug teleport to the far ice
pool). Real play reaches unloaded areas only through respawns and scripted
teleports, which fade anyway; left as is.

## 26b. Springs destroyed by another player's position: objective restarts

**Seen:** with the players far apart, a spring vanished completely (no
picture, no bounce). Desert level: player 1 on the ledge above a spring at
about (2, 20, 125), player 2 walking away; the spring went the moment
player 2 reached about (85.8, 3.2, 0.1), and came back when player 2
returned. Near that second spot, springs in player 2's own view were missing
too.

**Measured** (`debug_objective_trace`, the area flags of
`debug_split_zone_trace`, an actor list per zone read through the debug
console): the zones all stayed loaded and active; two actors of player 1's
zone (the spring and a piece above it) were **destroyed** by a spawn
action's reset (`CActionSpawnActor` slot 8 `sub_8229AE28`) inside an
objective restart (`sub_82281F80`), called by `CActionRestartObjective`'s
execute step (`sub_82297D40`). Near the second spot two other objectives
restarted **every frame**, spawning and destroying their props each time.

**Why:** the level streams props with objectives of this shape (class names
from the game's RTTI):

| event | class |
|---|---|
| clear the area's group | `CActionClearSpawnGroup` |
| a player is in area A | `CBooleanAnd` (trigger volumes) |
| spawn the props | `CActionSpawnActor` x N |
| a player is in area B | `CBooleanOr` (trigger volumes) |
| start over | `CActionRestartObjective` |

The restart resets every event (spawned actors destroyed), clears the
objective's "keep going" bit (+0x1C 0x10) and sets its current event
(+0x14) back to the first. Alone, area B is out of sight of area A. In
co-op every player fires the trigger volumes (findings/26 s.69), so one
player in area A and another in area B either destroy the first player's
props (the spring) or satisfy both conditions at once (the per-frame loop).

**Fix** (`split_screen.cpp`, "AN AREA'S PROPS ARE NOT RESET UNDER A
PLAYER", same setting `coop_keep_used_spawn_groups`): with two or more
players in game, a restart from the objective runner (`sub_82281CC8`, an
event answering 3) or from a `CActionRestartObjective` waits while one of
the objective's spawned props (spawn actions `CActionSpawnActor`,
`...Collectable`, `...Dropper`, `...Launcher`, `...Villager`; enemies and
players not counted, so fight waves keep the original's logic) stands in a
zone a player is in or next to (the rule of section 26). A held-back
`CActionRestartObjective` parks its objective on itself (bit 0x10 cleared,
+0x14 = that event): it asks again next frame; letting it pass would end
the objective for good. Logged once per objective and actor ("Co-op:
objective ... not restarted").

Checked: the same route, player 1's spring stays, player 2's springs appear,
4 actor destroys in the whole run instead of thousands.

![Player 1's spring (top) and player 2's springs (bottom) with player 2 at the far spot: before, destroyed; after, kept](../images/split-screen-springs-kept.jpg)

## 26c. A camera stopped following its player: blank records filled the list

**Seen:** after a long run with many titan jacks (three players, desert),
player 3's view stopped following player 3; pocketing or taking out a titan
moved the camera a little, but it never followed again.

**Measured** (debug console on the running game): player 3's camera had no
interest record for player 3's body and aimed at a point 16 units away. The
volume camera's record list (+0xC4 begin, +0xC8 end, +0xCC room; 36-byte
records, +0 the body, +4 its interest) was FULL: 20 records, 19 of them
blank (body and interest 0) at the spots of earlier jacks and get-offs, plus
player 1's titan.

**Why:** a body leaving the camera (`sub_82109D88`) does not take its record
out; it blanks it (`sub_82105420(record, 0, 0)`) and the camera's update
fades it and removes it later. In split screen each player's camera run
sees only that player's record (section 12), so no update ever reached the
blanks. The add (`sub_82109850`) appends only while the list has room: once
full, player 3's Crash, back on foot after a titan, was dropped.

**Fix** (`split_screen.cpp`, `DropBlankRecords`): every split camera frame
starts with the blank records taken out (a blank holds no reference). Also,
the list written back after a player's run keeps every other player's record
even when the run removed or added one (before, any change lost them).
Logged: "blank interest record(s) taken out of the camera's list".

Checked: split screen, player 2 jacking a knocked-out TK and getting off
three times: the list stays at 2 records (player 1's titan, player 2), player
2's camera follows player 2.

## 28. Sounds when the players are far apart (2026-12-18)

**Seen:** with the players far apart in split screen, very little could be
heard, and what could be heard sat on one side of the headphones.

**Measured.** The game's sound output was recorded (`--debug_audio_dump`) in
three runs: one player alone at spot A (the start of Wumpa Island), one
player alone at spot B (about 1,100 units away, reached with the level's
teleporters in play), and split screen with player 1 at A and player 2 at B.
A new trace, `debug_split_sound_trace`, logs every placed sound's mix per view
(distance, volume, left / right, front / back) and every view's listener
once a second.

* Only a few sounds go through the placed-sound mix of section 11
  (`sub_8232CFC0`): the level's ambience emitters (a river, a waterfall).
  Characters, props and enemies play unplaced, faded by distance through the
  gates of sections 11-12.
* The listener the game places every frame (`sub_822D6798`) sits on the line
  from the camera to the FOCUS player: camera + t x (player - camera),
  t = the float at `*(0x825A74F4) + 0x28` (0.8), facing the camera's way.
* The per-view listeners were the live listener's OFFSET from the first
  view's camera, copied onto each view's camera. With player 1 riding as a
  mask on a far player 2 and player 3 on foot, the game's listener (and the
  mask's own camera record, which never moves while it rides) stayed where
  player 1 turned into a mask: the copies put player 2's ears 28 units from
  player 2 and player 3's 26 units from player 3 (`Split ears` trace). A
  sound's full volume reaches 20 units by default (+0x3C), so the players'
  own sounds came out quiet, and from the side where the copied ears hung.
* Smaller cases: a camera farther from its player than player 1's (a titan,
  a large area) put the copies 1-2 units off.

**Fix** (`split_screen.cpp`):

* `ViewCameras` reads the camera each view SHOWS (`CameraSourceOf`: a mask's
  view is its host's), like the world draw.
* `ViewEars` places every view's listener the game's way, on its own
  camera-to-player line with the game's t, facing that camera. The mixing
  (`sub_8232CFC0`) and every distance gate (`ViewListeners`) use it; the
  first view no longer borrows the live listener either.
* A placed sound's left / right (+0x5C) is blended over the views by volume
  squared (no jumps when two views hear it about equally), narrowed to half
  of the game's width, and in side-by-side views leaned 0.35 toward its view's
  side. Front / back (+0x60) is blended only: the game's mixer plays a sound
  with front / back 0 at full on the front AND back speakers, so narrowing it
  made every placed sound louder (measured, +3 dB).

**Checked** (recorded output, stereo fold):

| | idle | punches |
|---|---|---|
| alone at B | 763 / 774 | 970 / 991 |
| split, player 2 at B, before | 690 / 728 | 851 / 898 |
| split, player 2 at B, after | 777 / 794 | 972 / 990 |

Player 1 as a mask on a far player 2, player 3 at the start: every view's
listener 2.4-2.7 units from its player; player 2's punches far away and player
3's at the start both clearly heard, left and right within 0.1 dB. Split
screen turned off and on again while far apart, and a level change in split
screen: sound goes on, nothing logged as an error. With split screen OFF the
original's rule is back: a player far from the focus player is not heard.

**Titans** (same day, `titan.sh` / `titan2.sh`): a player jacking a knocked-out
Ratcicle, punching with it next to the other player and 1,100 units away,
pocketing it, punching on foot, taking it out, jumping and pocketing in the
air, taking it out, walking, getting off, turning into a mask and back; and
player 1 on a titan (save 10) pocketing, taking out, jump-pocketing. Every
view's listener stayed 2.2-3.0 units from its player (the titan's body while
riding, the Crash's on foot, the host's as a mask), left and right within
0.5 dB in every step, no error. One thing found: right after a jump far away
the player's camera was still 135 units behind (flying over) and their ears
27 units off for that moment; the level's teleporters and respawns do the
same. The ears are now held within 4 units of their player along the same
line (`kMaxEarsFromPlayer`; checked: 107 and 20.6-unit camera gaps -> 4).

## 29. The reticle over the whole view (2026-12-18)

**Seen:** the reticle stopped short of some edges, in split screen too.

**Why:** two limits from the 16:9 screen's middle 4:3. `ReticleRange` also
held the reticle within the canvas' own 0..640, so a view showing the full
width (Top and Bottom, the three-player wide view, the quarters) lost 107
canvas units on each side. And the game's own clamp (`sub_82255360`, findings
47) keeps x within the 16:9 screen, so on a wider picture (Hor+) the reticle
never reached the sides. The views' areas are shares of the WHOLE picture
while the mouse is read on the 16:9 screen, so on a wide picture the mouse
area of a view was off too.

**Fix:** `widescreen::PictureCanvasX` / `GameXOfPictureX`; `ReticleRange` over
the view's whole crop of the picture; `PointerInView` and the Wii cursor in the
mouse's units (`split_screen::ViewOnGameScreen`); `sub_82255360` replaced
(`mouse_reticle.cpp`): x over the whole picture (the original's numbers on a
16:9 or 4:3 picture).

**Checked** (console: mouse to each edge, reticle spot read, photos; player 1
a mask): Top and Bottom 16:9, quarter view x -94..734 (was 12..628); 21:9
picture split x -237..877, alone -249..889; the game's 4:3 mode 12..628. The
photos show the reticle in the view's corner. Taller windows are letterboxed
to 16:9 (nothing changes there).

## 30. The message bar's cards smaller in half-height views (2026-12-18)

With Top and Bottom, three or four players, the bottom views are half the
picture's height and the card (584..688 of a 720-high picture) covered a third
of one. `hud_scale` `kMessageBarLift` now shrinks the bar's page to 75 % around
the middle of its bottom edge in those layouts (side by side: unchanged). The
voodoo doll and the scrolling texts follow the page's matrices (photos).

## 31. A cutscene shot with no ground: the zone at the camera (2026-12-23)

**Seen:** at the end of a jungle cutscene (a titan's button) the world
vanished: sky everywhere, enemies and mojo floating in it. With one player
too, as long as the split-screen setting was on.

![Drawn from the camera's zone, and from the player's](../images/split-screen-cutscene-zone.jpg)

**Cause: the port's own rule for cutscenes** (section 11): draw from the
zone holding the camera. In the last shot the camera backs about half a unit
out of the player's zone, still looking into it. The zone it enters does not
list the player's zone as visible (+0x1B8), so that neighbour was drawn alone.
The original always draws from the focus player's zone. (The rule's
"which zone holds this point" starts with the first zone that fits, so the
overlap of the two zones still gave the right one: the ground went exactly
when the camera left the player's zone.)

**How it was found.** Every zone's bytes logged per frame through the cutscene:
the "drawn last frame" bit (+0x2A8, 0x40) moved from the player's zone to the
neighbour in the first bad frame, while the game's own focus zone never
changed. Only the port's rule can make those two differ. Misleading before
that: runs "without split screen" that still had it on from the settings file.

**Fix** (`CutsceneZone`, split_screen.cpp): always a PLAYER's zone.

* One player in the game: the original's answer.
* The camera in the focus player's zone, or in one drawn from it: that zone.
* Else the player whose zone holds the camera or draws the zone that does,
  else the nearest player.
* Picked at the start and at each camera cut (over 8 units in a frame), held
  while the camera moves.

Checked at 30 fps, 4 s of captures around that shot, sky-only frames: 41 of
121 before; 0 with split screen off; 0 with the fix alone, with player 1
starting it and a second player along, and with player 4 (a simulated
controller) starting it while player 1 stood one zone back (log: "drawn from
zone ... (player 4's)"). Not repeated: N. Gin's lab cutscene.

## 26d. Two of the same character in a cutscene

**Seen:** a cutscene with one of the level's titans showed it twice: the
scene's own, and the one that stands in the world. In split screen and online,
and only with the players apart.

**Why:** the rule of section 26. The step that clears an area's group is also
how a story script takes the world's actors away right before a cutscene brings
its own copies (`CActionClearSpawnGroup`, then `CRequirementPlayCinematic`).
With a partner still near those actors the clean-up was refused.

**Fix:** a script that plays a cutscene further on clears its groups like the
original. The areas' housekeeping scripts keep the rule. Checked in split
screen and online with the partner left behind: one titan in the picture.

## 32. The world missing for a moment after a level load (2026-12-25)

Seen right after "Loading", in split screen and online: the new area not there,
then there. Recorded frame by frame at 60 fps (a door between two levels), two
causes:

**Split screen: everything faded in from nothing, half a second.** The distance
fades have a rule for camera cuts: when the camera's point moved more than 5
units since the last frame, every fade jumps to its end (section 10). A new
level's zones have never seen a camera, so in the original its first frame is
such a jump and the player only sees the picture rise from dark. The walk per
view keeps that point per view, and for a zone it didn't know yet it wrote the
camera's present place: no jump, so all objects began at 0, over a bare sky. A
view's first look at a zone counts as a cut now.

**One full-screen view (online, and alone): no sky in the first frame.** The
render manager takes the zone whose sky it draws at the END of a frame, so the
first frame of a level is drawn without one. The views of split screen already
take theirs before the draw (section 15); the single view does the same now.

## 27. Test kit (private)

`notes/scratch-tools/split-screen/parity/`: `course.py` / `climb.py` /
`big.py` write the courses for a player number; `wumpatest.sh`,
`climbtest.sh` run player 1's then player 2's course in one game;
`parity.py <log>:<replay> <log>:<replay> <p> <p>` compares two runs;
`cuttest.sh` (the cutscene), `statue.sh` (player 2's travel, player 1's half
captured every frame; `KEEP=1` keeps the frames), `flicker.py` (a region's
brightness per frame).
`notes/scratch-tools/split-screen/sound/` (2026-12-18): `amb.sh <name> soloA|soloB|split`
(idle, punches, walk at two spots), `mask.sh` (player 1 a mask on a far player 2),
`trans.sh` (split off / on far apart, a level change; `SAVE=2 NOLEVEL=1 FAR=...`),
`phase.py <name>` (loudness per phase of the recorded output), `ret.sh` (mouse to
the edges, reticle spot), `card.sh` (test cards + photos), `rep.sh` + `ana.py`
(replay a session recording with the output recorded).

## 33. One camera run, two users

The per-player camera run (`RunPlayerCamera`) is now shared with the co-op
camera's single picture ([findings/28](28-coop-camera.md) section 15). While
moving it, a slip came out: the saved lens is the camera settings' 4:3 field of
view, but it was written into the render camera's 16:9 one during a player's
camera run and for the mouse / mask aim inside a view (a third too narrow).
Both convert it now (`FovOfLens`). Parity after the change: 0 differing frames
of 1,929 on the Wumpa Island course, 12 of 1,819 on the desert climb (51
before).

## 34. Player 1's side (2027-01-01)

`split_screen_player_one = 1` swaps the PLACES of views 0 and 1 in
`ViewArea`, the one description of the layout, so picture, HUD, reticle,
mouse and sound follow. The order the views are drawn in stays.
