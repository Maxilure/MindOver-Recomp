# 47. The aiming reticle on the mouse, and the Wii version's gameplay cursor

(Sections 4 and 5 describe the first version, a round bubble; section 10 is
the current cursor.)

A player riding as a mask (Aku Aku) can aim: a reticle on screen, where the
mask's projectiles fly. The Xbox 360 version moves it with the left stick,
so a keyboard player moves it with WASD. The Wii version has a pointer
cursor instead: it follows the remote, leaves a trail when it moves fast and
grows over things that can be broken. This page covers what the 360 build
still holds of that cursor, and how the reticle now follows the mouse.

## 1. The reticle

Each player's reticle is a `CReticleController` (vtable `0x820396D4`, one
slot) inside the front end, at `+8420 + 52 x player` (players 3-4's are the
port's own objects, findings/26 s.19).

| Offset | What |
|---|---|
| `+4` | the shown position: a two-axis smoother, `0x14` bytes per axis, current value at `+0x10` of each (x at `+0x14`, y at `+0x28` of the reticle) |
| `+44` | its player, 0-3 |
| `+48` bit `0x80` | on: a masked player aims (set by `sub_8213FF18`, cleared by `sub_8213FFA8`) |

The constructor (`sub_822550D0`) starts it at (320, 240), the middle of the
640 x 480 menu canvas (y up), drawn 4:3 in the middle of the 16:9 picture.

Its Update (`sub_82255160`, f1 = frame time), while the reticle is on and
the game isn't paused (game object `+168` bit `0x20`):

1. reads the player's stick (`sub_82271D20`: a direction and its strength);
2. above a dead zone, adds direction x strength x time x a speed constant
   (`0x820471CC`) to the target; y is flipped when the player's Invert Axis is
   on (front end `+8588 + player`);
3. clamps the target to the picture (`sub_82255360`: x from
   `-(width - 640) / 2` to `640 + (width - 640) / 2`, the canvas width at 16:9
   being 853.3, so -106.7 to 746.7; y 0 to 480);
4. eases the shown position toward it (`sub_822EAA48`).

Without a controller for its player it snaps back to its start
(`sub_822EAA18`, which sets both the target and the shown value of each axis).

## 2. Following the mouse

`input/mouse_reticle.cpp` wraps that Update. The game's Update runs first,
unchanged; then, for the player the keyboard plays as, with the reticle on
the game not paused and none of the game's menus on screen, the pointer's spot on the picture (0..1) becomes a
canvas position by the same mapping the menu mouse uses
(x = (1280 px - 160) / 1.5, y = 480 (1 - py)), goes through the game's own
clamp (`sub_82255360`), and is set with `sub_822EAA18`: the reticle sits on
the pointer, without easing. Pads and the other players are untouched.

Setting `mouse_reticle`: 0 = WASD as in the original, 1 = the mouse
(default), 2 = the mouse plus the gameplay cursor (section 4).

Checked through the debug console with the reticle switched on by hand
(`write ... +48 u8 0x80`, then `mouse x y`): pointer (0.25, 0.25) -> reticle
(106.7, 360); (0.9, 0.8) -> (661.3, 96); the bottom-left corner -> (-106.5, 0),
the game's clamp.

## 3. The Wii cursor in the 360 build

The class is still there: `CGameplayCursorBehaviour` (vtable `0x8202DCEC`,
18 slots, script constructor `sub_821404B0`, one script method taking a
float).

- Set-up (slot 2, `sub_8213FEA0` -> `sub_82140178`): builds a scene object
  (`sub_82251A60`) named by the key of `"MOJO_VAC"` (64-bit name key,
  `sub_8236ACB8`: h = h x 65599 xor c), scale from `+48`, and registers it.
- Update (slot 4, `0x82140038`): for its player (the game's player actors at
  game object `+16` / `+20`), when that player's reticle is NOT on
  (`sub_822552A8`), casts a ray through the reticle's screen spot
  (`sub_822EAA98` + `sub_8224C6C0`), places the object there and turns the
  reticle's `+48` bit on. On the Wii the pointer spot is the reticle spot.
- Slots 15 / 16 (`sub_8213FF18` / `sub_8213FFA8`) turn the player's reticle
  on and off.

The scripts create it only on the Wii: every `m_CursorBehaviour` in the
level scripts sits behind a `RAD_WII` check. On the 360 nothing creates one.

Its LOOK is not in the 360 data: neither `MOJO_VAC` nor its name key
(`0xFA39FF699F5565B2`) appears in any of the 360 archives. The reticle
textures that are there (`HUD_Reticule_Bullet`, `_Cross`, `_Tattoo`) are
pieces of the 360's own aiming reticle. A round bubble texture,
`bubble01.bmp` (32 x 32, PNG, no alpha: drawn additively), is in
`default.rcf` and is a candidate for the port's version of the cursor.

## 4. The port's gameplay cursor

`ui/wii_cursor.cpp`: while a keyboard plays, the pointer is a bubble in every
menu (the front end, and in a level any of the game's menus on screen),
whatever the setting, and in play too with `mouse_reticle = 2`.
`bubble01.bmp` (read from the player's disc at run time,
alpha = its brightness, tinted cyan) sits on the pointer in place of the
system pointer, 28 pixels across at 720p, drawn in layers: a soft cyan halo
(`glow01.bmp`, same package, 2.6x), a dark blue outline (the bubble at 1.22x,
twice: without it the light bubble vanished over the menus' light glass),
the bubble in cyan, and again in near-white for its rim. In motion it STRETCHES along its
direction (length x (1 + speed / 2500 px/s), at most 1.8, width / sqrt of
that: about the same area), from a velocity smoothed over ~0.05 s, so it
relaxes back to round when the mouse stops. The stretch is a pure (symmetric) scale of the upright square: the picture never turns. Only very fast flicks (over 1600
pixels a second) leave a short, faint trail of smaller copies (0.1 s). It is drawn over the finished picture, like the
frame-rate counter, so it follows the pointer with no frame of delay.

When it shows is decided once per game frame: a socket the keyboard plays
on; in a menu always, in play only in crosshair mode; not while the
keyboard's player is a mask in a level (they aim: the reticle shows, the Wii
version also hid its cursor then), nor while one of the port's own ImGui
windows is open (F5, F6, F2, the SDK's F4 / console).

The SYSTEM pointer follows one rule, also decided per game frame
(`KeyboardMouseDriver::SetPointerRule`), in this order:

1. one of our interactive ImGui windows is open (hovered or not): **shown**.
   A window counts if it was drawn last frame or this one and takes mouse
   input; banners, toasts and the build stamp all carry `NoInputs`, and
   ImGui's fallback window is skipped;
2. the cursor or the reticle stands in for it, or a level is played with
   none of the game's menus on screen: **hidden** (whatever Mouse Aiming
   says);
3. otherwise (the game's menus while only pads play): the SDK's auto-hide.

The first version only forced it visible for F6 and only hid it while
standing in: over F5 the pointer stayed hidden by the bubble, and the SDK's
auto-hide (it hides right away and reveals on the next mouse move) brought it
back in play with Mouse Aiming Off at every move. The log line
`Mouse pointer: shown / hidden / auto-hidden` marks each change. Checked
(Mouse Aiming Off, keyboard player): play = hidden, F5 open = shown, closed =
hidden, pause menu = hidden (bubble), F5 over it = shown, crosshair = hidden.

## 5. The game's own cursor, switched on

Every Crash on the 360 is built with a `CGameplayCursorBehaviour`: players
1-4 alike, constructed and set up (slot 2, `sub_8213FEA0`: r3 the behaviour,
r4 its Crash) with each level. Crash's template lists `m_CursorBehaviour` with
a parameter `collector_volume_min_size_number`. Its Update never runs: the
scripts call `m_CursorBehaviour:SetDesiredActive` only under `RAD_WII`
(entering / leaving the mask, the ground state, blocking...).

Switching a behaviour on: byte `+24` holds bit `0x40` = active and `0x20` =
desired. `SetDesiredActive` (`sub_82102BB0`, registered at `0x82103050`) only
sets the wish; `sub_82102FA0` compares the two bits and calls
`sub_82102F28(behaviour, on)`, which runs slot 15 (on) or 16 (off) and sets
both bits. Setting the wish alone did nothing (checked: the Update never ran);
the port calls `sub_82102F28` itself, once per frame from the reticle's
Update wrapper, for the keyboard player's Crash on foot in crosshair mode, and
switches it back off otherwise (only ones it switched on).

Switched on, the cursor's slot 15 registers its collector object (`+56`) with
the game object's `+48` and turns the player's reticle on (`+48` bit `0x80`);
the reticle then follows the mouse (section 2). Its Update casts a ray through
the reticle's spot and places its `"MOJO_VAC"` collector where it lands: the
Wii pointer's mojo vacuum. (The object has no look on the 360 disc.)

The ray (`sub_8224C6C0`: r3 the game's `+48`, r4 the screen spot, r5 a query,
r6 the result; the test itself `sub_8224C7F8`): query `+0` a list of actors
to ignore, its end at `+0x10`, `+0x14` a target-type mask (`sub_8216EB88`:
types 0-6 as bits, 8 = all), `+0x1C` flags (`0x80` = the scenery, `0x20` =
TARGETABLES: the nearest in front of the scenery wins), `+0x20` the reach.
Result `+0x1C` = the targetable hit. The cursor asks `0x90` with mask 0:
scenery only, never an object. The aiming reticle asks `0xA0` with its mask.

Growing over targets (removed, section 10): a second ray from the cursor's
spot looked for targets (flags `| 0xA0`, mask all) and grew the bubble over
one. Wii footage shows no such thing: the cursor's size follows distance
instead.

## 6. Every mojo in the level collected at once (fixed)

Seen in crosshair mode, rarely, on leaving Crash's house: the keyboard player
collected EVERY mojo in the new level the moment it loaded.

The cursor's ray (`sub_8224C6C0`) unprojects the screen spot with the camera
(`sub_82265C80`) into a near and a far point, normalises far - near
(`sub_82424880`) and writes the hit spot to result `+0x10..+0x18` (on a miss:
start + direction x reach, reach 60). While a level loads the camera is not
set up yet (or the spot lands on a degenerate one): far - near = 0, and the
normalise gives NaN. The cursor's Update then places its `MOJO_VAC`
collector there (`sub_822515D8`: a sphere, centre `+0x3C`, radius `+0x48`,
box `+4..+0x18` = centre -/+ radius). A NaN centre makes a NaN box, and every
"outside the box?" comparison is false (NaN compares false with everything),
so each mojo counts as inside the vacuum. On the Wii the scripts switched the
cursor on only in play; the port switches it on as soon as the player is on
foot, which can be under the loading screen.

Fix (`ui/wii_cursor.cpp` `KeepSpotSane`): right after the cursor's ray, a hit
spot that isn't finite or lies beyond 1e6 units is replaced by a point far
below the world (0, -100000, 0), where the vacuum touches nothing; the next
good frame puts it back on the pointer. Logged as `Wii cursor: aim ray gave a
bad spot ...`.

## 7. No cursor in play for a player who isn't on the keyboard

In play, the bubble used to show while the keyboard's player was on foot
**or not in the game** (co-op state 0, meant for the pause menu's Join
Game). Player 1 always has the keyboard and may also have a controller, so
the bubble floated over play when player 1 played on a controller, or had
dropped out.

Now, in play, it shows only for the keyboard's player on foot **and playing
on the keyboard and mouse right now**: for player 1, the device used last
decides, the same rule as the button pictures (`prompt_icons::KeysShown`).
The game's own cursor behaviour (section 5: the ray and its mojo pull at the
pointer) follows the same rule, so a controller player doesn't pull mojo
toward a hidden pointer. A key press or mouse use brings both back at once.
Menus are unchanged: the bubble shows there whatever the device.

Tested with the debug console in crosshair mode: the game's cursor switched
on at the level start (keyboard), off at player 1's first controller press
(it stayed off while the stick moved), and on again at the next key press.

## 8. The bubble sleeps until the mouse moves

Menus and cutscenes showed the bubble for everyone, even a player who only
used a controller. Now the overlay follows the pointer's move counter
(`KeyboardMouseDriver::Pointer`) every draw, shown or not:

- **Wakes** on a mouse move. The first counter value seen is only
  remembered, so the bubble starts asleep: a controller player never sees it.
- **Sleeps at once** when the keyboard's socket reports controller input
  newer than the last move (`prompt_icons::PadActivity`, the same per-socket
  time the button pictures use; outside play every device is socket 0).
- **Fades out** (0.35 s) after `wii_cursor_fade` without a move: 0 never,
  1 = 1 s, 2 = 3 s (default), 3 = 5 s. Options -> Controls -> Cursor Fades.

The system pointer stays hidden while the bubble sleeps (the same rule as
before); the next mouse move brings the bubble back where the pointer is.

## 9. A controller on player 1 aims with its stick again (fixed)

Player 1 always plays on the keyboard and may hold a controller as well.
The reticle followed the mouse whenever the keyboard answered for its
player, so a player 1 who switched to a controller could not move the
reticle with the stick: the pointer's spot overwrote the stick's movement
every frame (seen with a jacked TK titan holding guard, and with any
masked aim).

Now the device used LAST aims (`mouse_reticle.cpp`, WHO AIMS):

- the mouse's turn starts when the pointer's move counter goes up. It is
  checked every frame from player 1's reticle Update (it runs whether or
  not anyone aims), so a move made just before aiming counts at its time;
- the stick's turn starts when a controller is used on the keyboard's
  socket (`prompt_icons::PadActivity`: buttons, triggers, sticks past the
  dead zone, minus what the keyboard itself pressed). Keyboard keys (WASD,
  the Shift guard) do not end the mouse's turn.

Checked by console on Wumpa Island with a TK titan, guard held on Shift:
mouse at 0.3 of the width = reticle x 149.3; controller stick right =
746.5 (the right edge) and it stays there while the mouse is still; one
mouse move to 0.2 = 64.0 at once.

## 10. The Wii cursor's own look and size

The bubble (section 4) was a stand-in. Wii gameplay footage, measured frame
by frame (the cursor found by its cyan colour, its size and place logged per
frame), shows the real one:

- **Shape**: a hollow "guitar pick": a rounded triangle, point down, its
  sides bowed outward, a near-white ring fading into a cyan glow, empty
  inside. It never turns or stretches.
- **Size**: about 10 pixels across (at 720p) pointed at a far wall, about 20
  near the player, about 30 on the ground in front of the camera; it jumps
  between those in one frame when the pointer crosses from near to far. It
  is not tied to targets: no growth over enemies or breakable things, no
  extra glow. This fits the cursor being an object in the world (the
  `MOJO_VAC` collector placed where the pointer's ray lands, section 5),
  drawn in perspective.
- **Motion**: a trail of separate copies behind it, one per game frame
  (30 a second in the footage), each staying where it was left: a plain
  cyan ring without the white core, starting at about 0.8 x the cursor's
  size and half its brightness, then shrinking and fading out over about 8
  frames. A still cursor leaves none.
- **Steady**: standing still it doesn't pulse or change.
- **Gone while the player can't play**: it vanishes at once (no fade) the
  moment Crash dies and comes back as he beams back in, and at a cut into
  a cutscene, back about two frames after play resumes. It also comes in
  from the picture's edge when the pointer enters it.

The port's version (`ui/wii_cursor.cpp`):

- **Picture**: the port's own drawing, computed at start-up (no file). A
  Reuleaux triangle (the intersection of three discs, each the size of its
  side and centred on a corner, one corner straight down), its outline
  pushed out a little to soften the corners and stretched 6 % taller; a
  ring along that line with a soft edge, and a Gaussian glow beyond it.
  Matched against footage crops at the same sizes, then (second round)
  drawn onto empty patches of the same footage frames next to the real
  cursor: the Wii's glow is wider and stronger and its white line thinner
  than the first version's (ring 0.11 -> 0.075 of the shape, glow reach
  0.19 -> 0.30, the line slightly cyan, 13 % smaller overall).
- **Size in play**: the game cursor's own ray already measures the pointed
  spot. `sub_8224C6C0` unprojects the screen spot into a near point and a
  unit direction; on a hit its test writes the distance along it (world
  units) to result `+0` and returns 1; on a miss the spot sits at the
  query's reach (`+0x20`, 60 for the cursor). Pixels across =
  440 / distance, kept within 10 to 32, eased over 0.05 s. Measured on
  Wumpa Island (save at the start of the area): pointer on Crash 22 units
  (20 px), the ground near the bottom of the picture 10 units (32 px), a
  miss (nothing within 60 units) 10 px.
- **Size in menus** (no world, or the game's cursor not measuring in the
  last 0.2 s): 22 pixels.
- **Trail**: every 1/30 s (by the clock, so the same at any frame rate) a
  copy is left where the cursor was, if it has moved 0.35 x its size since
  the last one; copies are the same picture tinted cyan, from 0.8 to 0.3 x
  the size and from half alpha to nothing over 0.27 s.
- **Hidden** in play while the keyboard's player has no hitpoints left
  (`CDamageableBehaviour` `+64`, read every frame for the F5 menu) or the
  front end is in a cutscene state (517 to 729). The game object's alive
  byte (`+36` + player) was tried first: it reads 0 only for about a second
  at the END of a death, too late. Tested with the cheat Kill: hitpoints 0
  from the blow until the respawn 4 s later, then full again.
- The second ray (growing over targets) and the stretch are gone.

Checked through the debug console (crosshair mode, keyboard player): the
pointer at the middle, bottom, top and left of the picture gave distances
22.2 / 10.3 / 21.5 / 16.0 and the sizes above; pause menu = 22, back in play
= by distance again; 0 errors. The overlay is not in F10 photos (drawn by
ImGui over the picture), so its look was checked by rendering the same
picture offline against footage crops.

**Round 3 (the look, re-measured).** The same footage measured again,
brightness across the ring at 25 pixels: the background two pixels off the
line is untouched, so there is NO halo. What looked like glow is the soft
cyan edge of one thick neon line (a 480p picture scaled up). Round 2's wide
Gaussian glow and thin white line read as a bloom effect and are gone: the
line is now white across 0.12 of the shape, its edges fading through cyan
over 0.20 on both sides; the shape as tall as wide (corner 0.29, rounding
0.25, 1.0 tall: round 2 was 0.31 / 0.22 / 1.06; a rounder 0.25 / 0.32 lost
the point at the bottom). Its size on screen is unchanged (the drawn square
scaled by the ratio of the two versions' outer edges, 50 / 60). Brightness across the
ring, footage vs the new picture on the same background: within about 10 %
at every pixel.

**No pickups while hidden.** Whenever the cursor isn't drawn (asleep until
the mouse moves, faded out, put away by a controller press, the player dead,
a cutscene), the spot the game cursor's Update puts its `MOJO_VAC` collector
on is parked far below the world (the same park as section 6), so a pointer
nobody sees picks nothing up. The log says `Wii cursor: mojo pull paused` /
`on` at each change. Checked by console (fade 1 s): paused at start-up, on
at the first mouse move, paused 1.4 s after it stopped, on again with the
next move, paused at the cheat Kill, on with the first move after the
respawn.

## 11. The mouse on the canvas in 4:3 and in split screen (2026-12-15)

A playtest: the reticle and the cursor's aim were off in the game's own 4:3
mode even alone, and in split screen the mask's / TK's reticle didn't follow
the mouse, the mojo pull missed, and aiming was "slightly off".

**4:3.** Every mouse user (reticle, menus, house screens) turned the mouse's
0..1 spot into canvas units with the 16:9 numbers, `(x * 1280 - 160) / 1.5`:
853 canvas units across the screen. In the game's 4:3 mode (xnDisplay +1656
bit 0x40 off) the canvas shows 640 across, so the spot drifted up to 107
units at the screen's edges. Now one helper, `widescreen::CanvasX` =
`320 + (x - 0.5) * GameCanvasWidth()` (the game's own answer, 853.3 or 640),
read on the game thread. Checked by console in 4:3: the canvas width reads 640
and a hover at a row's left end selects it.

**Split screen.** A side-by-side half shows the middle half of its picture's
width (a band the middle half of its height, a quarter all of it). The mouse
was read over the whole screen, so player 1's reticle sat a quarter-screen
off and stopped at the view's limit. `split_screen::PointerInView` maps the
mouse into the player's own view (held at its edges) and onto their picture;
the reticle follows that, the Wii cursor is drawn held inside player 1's view
in play (free in menus). The reticle's limit (`ReticleRange`) is in the same
canvas units now (it used the 16:9 numbers: in 4:3 a left half's reticle could
reach 54 units past its view) and keeps 12 units inside, so the reticle's
picture stays in its own view.

**The aim's lens.** The halves are drawn with a wider lens
(`split_screen_wider_view`, 1.5 x tan of half the field of view) and each
view's own volume field of view, but the mask's aim (`sub_822AC668`) and the
cursor's ray (`sub_8224C6C0`) unprojected the reticle's spot with the game's
lens. `split_screen::AimCamera` puts the player's view camera AND that lens
(camera +16) in for the call and restores both after.

**No sticky edges** (a later playtest: "at the edges of the other player's
screen the cursor gets stuck, I can't pull it back unless quick"). The
system pointer is free over the whole window, so holding its ABSOLUTE spot
at the view's edge let it run on unseen into the other view; on the way
back all of that overshoot had to be undone before the reticle moved.
`split_screen::HoldInView` now moves a held spot by the pointer's MOVEMENT
since the last call, clamped to the view; it starts at (and re-syncs to) the
pointer's own spot after 0.5 s without a call or when the view changes. The
reticle (`PointerInView`) and the Wii cursor's overlay share it. Checked by
console (top and bottom, player 1 a mask): the mouse pushed deep into player
2's view held the reticle at the view's edge (canvas y 132); moving it back
up by a tenth of the screen moved the reticle at once (168, then 216).

## 12. The reticle over the whole picture (2026-12-18)

The game's clamp of the reticle spot (`sub_82255360`: x within the 16:9
screen's width of the canvas, y 0..480) is replaced by the port's: x over the
WHOLE picture (`widescreen::PictureCanvasX(0..1)`), so on a picture wider than
16:9 the reticle reaches the sides (the aim ray extends past the old edge the
same way the picture does). Same numbers as the original on 16:9 and 4:3.
Split screen: findings/70 section 29.

## 13. The Wii cursor measured again, in 1080p footage (2026-12-19)

Sections 10's numbers came from a 480p recording scaled up. A 13-minute
recording of the Wii version rendered at 1080p (an emulator, 30 frames a
second) was measured again: the cursor tracked in every frame by template
matching (normalised cross-correlation of `min(G, B) - R` against a clean
cursor crop, nine sizes), then its size fitted finely at full resolution
(0.05 steps). Sizes below are the ring's WIDEST width, centre of the line to
centre of the line, in 720p pixels (the footage's 1080p x 2/3).

**Size in play: perspective, about 1.5 x the port's.**

| Pointed at | Wii | port (section 10 values) |
|---|---|---|
| far terrain (smallest seen) | 7 | 5.8 (floor, size 10) |
| the ground next to Crash | 16 to 18 | 11.6 (22 units) |
| near walls (largest in play) | about 22 | 18.6 (ceiling, size 32) |

The size jumps in ONE frame when the pointer crosses from a near wall to far
ground (24 -> 8 between two frames): no easing. Checked independently of the
camera's distance with Crash as the ruler: on the bridge planks next to him
the ring is 0.12 x his height (ear tips to soles); the port, with the
pointer on Crash at 22 units, gives 0.08 x (Crash 145 px tall at 720p, ring
11.6). The port's near / far range (3.2 x) already matches the Wii's (3.1 x);
only the scale is off. The cause: the port's "size" counts the picture's
square with the old glow's margin, so when round 3 removed the glow the ring
shrank with it (ring = 0.58 x size).

**Size in menus: fixed, about 25.** In-game menus (save list, the overwrite
question) 25 wherever it points (constant over 150 frames); the main menu
about 26 (measured by hand on a light background). The port draws 12.8.

**The look.** A white line about 5 px wide (1080p), a cyan glow on BOTH sides
(outside about 7 px, fading fast), the inside empty while it moves; the
shape as tall as wide (30 x 30 at 1080p for a 30-wide ring). Section 10
round 3's "no halo" holds only for the blurred 480p recording.

**Still = filled.** Held still, the inside fills with cyan, strongest near
the line, weakest in a small middle spot (the "dark dot"). Median cyan
excess over the background: still, inner band +132 / middle +83; moving
slowly, +81 / +28; a fast swipe shows the background inside. This matches
the TRAIL being emitted every frame even when still: shrinking copies stacked
on one spot fill the ring, and the middle is the part the smallest copies
barely reach.

**The trail** (a fast swipe over a plain wall, each copy followed by its
known spot):

- a copy every game frame, also for small moves (copies 10 px apart bunch up
  behind a 36 px cursor);
- each copy is the ring alone in cyan (no white core), starting at about
  0.9 x the cursor's size and shrinking steadily to about 0.35 x;
- its brightness holds for about 8 frames, then fades over 2 to 3 more:
  gone after 10 to 11 frames (0.35 s);
- drawn under the cursor; menus have it too.

The port: 0.8 -> 0.3 x, half alpha fading linearly, 0.27 s, no copy under
0.35 x its size of movement (so no fill when still).

**Menus draw it under some text**: a highlighted menu letter covers the
ring where they overlap (Wii front end). Not reproduced (the port draws it
over everything).

### 13.1 Built: the cursor in the game's picture (round 4)

![The in-game Wii cursor: next to Crash, a swipe's trail, the pause menu](../images/wii-cursor-in-game.jpg)

While the native renderer's picture is in the main window (not split
screen), the cursor is now drawn INTO the game's frame instead of over the
window:

- `native::recorder::SetBeforeFrontbuffer` calls back once per recorded
  frame, inside `xnContext::EndFrame` right before the finished picture is
  resolved into the frontbuffer (the HUD and menus already drawn), and
  `AddOwnDraw` appends draws to the frame like the game's own. The cursor is
  a quad per copy with the simple material (texture x vertex colour, alpha
  blended), so it shows in F10 photos.
- Its picture is an ordinary texture in guest memory (system heap, 4 KB
  aligned, `k_8_8_8_8` linear, no byte swap, rows padded to 256 bytes), at
  32 / 64 / 128 texels, each drawn analytically: the smallest one at least
  1.5 x the drawn size is used.
- In play it stands at the game cursor's ray spot (result `+0x10`),
  projected with the frame's camera (`camera_motion::CurrentCamera`, the
  view-projection most 3D draws shared), `kWorldAcross` = 0.20 world units
  across. Checked: the ground next to Crash is 11.7 units from the camera,
  87 px per unit at 720p there (Crash 145 px = 1.66 units tall), so the
  cursor is 17.4 px across = 0.12 x Crash, the Wii's ratio. The camera's
  focal length is about 1024 px at 720p (a vertical field of view of about
  39 degrees).
- The overlay (emulated picture, split screen, dual mode) uses the same
  picture, trail and menu size, its play size 205 / distance (that focal
  length x 0.20), within 6 to 30 px.
- The trail: a copy every 1/30 s by the clock, also when still; 0.9 -> 0.35
  x, strength 0.45 held for 70 % of 0.367 s, then fading; in play its copies
  stay at their spots in the world.

Checked by console (Wumpa Island, crosshair mode): the cursor lands on the
pointer (0.5 / 0.3 -> 640 / 216 px), a still cursor fills with cyan around a
darker middle, a swipe leaves shrinking copies, the pause menu and the main menu show it at
the menu size (hover follows it). Not yet checked: a moving camera, high
frame rates, render scales above 1.

## 14. Stuck in the lower left corner (fixed, 2026-12-25)

Playtest: talking to Coco with a partner in the game, the cursor suddenly stood in
the lower left corner and didn't follow the mouse any more. The talk had nothing
to do with it: the partner had been far away and turned into a mask.

Every Crash has a `CGameplayCursorBehaviour`, and the game switches a MASK's on by
itself. Then two of them cast a ray each frame through the same call
(`0x82140120`), and the port drew its cursor where the last one pointed: at the
mask's reticle, which starts at (0, 0) of the canvas = 160, 720 of the 1280 x 720
picture and stays there until that player aims. The mouse's own aim was right
all along, only the picture stood elsewhere.

Now the behaviour's Update (`sub_82140038`, r4 = its Crash) tells whose ray it is.
Only a player on foot (nobody but the port switches theirs on) moves the mouse
cursor. In split screen a mask's ray goes through its own player's view, and a
partner's hidden, unused reticle doesn't pick up mojo.

Checked with the same pointer spots in both builds
(`--debug_wii_cursor_trace`): before, (160, 720) for every one of them; after,
each spot to within 0.1 pixel.

## 15. A trail only from the mouse, a calmer size, square in 4:3

Three departures from section 13, from playtests:

- **The trail.** Its copies stayed at their spots in the world, so walking or a
  turning camera drew a long trail out of a mouse at rest. They now stay where they
  were left on the screen: only moving the pointer draws one.
- **The size.** The ray also hits walls the player can't see: the cursor jumped to a
  huge size for a moment, and a forced far view made it tiny. The size is kept between
  13 and 28 pixels (of 720) and follows with a critically damped spring on its
  logarithm (`SizeEase`): gentle at both ends, no overshoot, the same at any frame rate.
- **4:3.** The game's 4:3 mode shows its 1280 x 720 buffer 3/4 as wide. What the port
  adds to that frame was laid out in the buffer's pixels and came out squashed: this
  cursor, the subtitles and the Options descriptions. They now use
  `widescreen::SquareWidth`.

Not tested: split screen, where the overlay draws the cursor (same size and trail code).
